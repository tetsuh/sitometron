#ifndef SITOMETRON_TEST_WORKER_V1_TEST_CLIENT_HPP_
#define SITOMETRON_TEST_WORKER_V1_TEST_CLIENT_HPP_

#include <atomic>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>
#include <boost/none.hpp>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace sitometron::test::worker_v1 {
namespace asio = boost::asio;
namespace http = boost::beast::http;
using Tcp = asio::ip::tcp;
using Json = nlohmann::json;

struct Endpoint {
  std::string authority;
  Tcp::endpoint socket;
};

inline Endpoint ParseEndpoint(std::string_view url) {
  if (!url.starts_with("http://")) throw std::runtime_error("missing Worker HTTP endpoint");
  url.remove_prefix(7);
  const auto colon = url.rfind(':');
  if (colon == std::string_view::npos || colon == 0)
    throw std::runtime_error("invalid Worker endpoint authority");
  auto host = url.substr(0, colon);
  if (host.starts_with('[') && host.ends_with(']')) host = host.substr(1, host.size() - 2);
  unsigned port = 0;
  const auto value = url.substr(colon + 1);
  const auto result = std::from_chars(value.data(), value.data() + value.size(), port);
  if (result.ec != std::errc{} || result.ptr != value.data() + value.size() || port == 0 ||
      port > 65535)
    throw std::runtime_error("invalid Worker endpoint port");
  const auto address = asio::ip::make_address(host);
  if (!address.is_loopback() || host.find('%') != std::string_view::npos)
    throw std::runtime_error("test Worker requires an unscoped loopback endpoint");
  return {std::string(url), {address, static_cast<std::uint16_t>(port)}};
}

struct Report {
  std::string job;
  std::string worker;
  // An empty outcome is a running report, not a terminal outcome with an empty field.
  std::string outcome;
  bool operator==(const Report&) const = default;
  std::string Request(std::string_view authority) const {
    Json body{{"worker_id", worker}};
    if (!outcome.empty()) body["outcome"] = outcome;
    const auto text = body.dump();
    return "POST /worker/v1/jobs/" + job + (outcome.empty() ? "/running" : "/outcome") +
           " HTTP/1.1\r\nHost: " + std::string(authority) +
           "\r\nConnection: close\r\nContent-Type: application/json\r\nContent-Length: " +
           std::to_string(text.size()) + "\r\n\r\n" + text;
  }
};

struct Reply {
  unsigned status = 0;  // No complete final response.
  std::string body;
};

// Beast checks the wire grammar and framing. Don't store response fields: its usual field
// container has a smaller per-field limit, and the Worker needs only status and the 200 body.
class ReplyParser final : public http::basic_parser<false> {
 public:
  ReplyParser() {
    // Beast can disable the body limit, but its header API needs a representable limit.
    header_limit(std::numeric_limits<std::uint32_t>::max());
    body_limit(boost::none);
  }
  unsigned Status() const { return reply_.status; }
  Reply Take() { return std::move(reply_); }

 private:
  using View = boost::beast::string_view;
  using Error = boost::system::error_code;

  void on_request_impl(http::verb, View, View, int, Error&) override {}
  void on_response_impl(int code, View, int, Error&) override {
    reply_.status = static_cast<unsigned>(code);
  }
  void on_field_impl(http::field, View, View, Error&) override {}
  void on_trailer_field_impl(http::field, View, View, Error&) override {}
  void on_header_impl(Error&) override {}
  void on_body_init_impl(const boost::optional<std::uint64_t>&, Error&) override {}
  std::size_t on_body_impl(View body, Error&) override {
    // Consume bodies on all statuses, but do not reserve memory from Content-Length or
    // retain bytes that the client will not inspect.
    if (reply_.status == 200) reply_.body.append(body.data(), body.size());
    return body.size();
  }
  void on_chunk_header_impl(std::uint64_t, View, Error&) override {}
  std::size_t on_chunk_body_impl(std::uint64_t, View body, Error& error) override {
    return on_body_impl(body, error);
  }
  void on_finish_impl(Error&) override {}

  Reply reply_;
};

enum class Wait { kFirstHeader, kHeaderAfterInterim, kBody };
// A controlled fixture expiry is the only protocol deadline for fixture-driven exchanges. The
// separate watchdog below only fails a stalled harness; it never closes a socket or retries.
using ExpireAt = std::function<bool(Wait)>;
enum class Upload { kKeepOpen, kHalfClose, kAwaitControlledExpiry, kExpectContinueThenClose };
enum class DeadlineMode { kReal, kControlled };
inline constexpr auto k_attempt_deadline = std::chrono::seconds(5);
inline constexpr auto k_fixture_watchdog = std::chrono::seconds(15);

class HarnessWatchdog final {
 public:
  explicit HarnessWatchdog(std::string_view label) : label_(label), thread_([this] { Run(); }) {}
  ~HarnessWatchdog() {
    {
      std::lock_guard lock(mutex_);
      stopped_ = true;
    }
    changed_.notify_one();
    thread_.join();
  }
  HarnessWatchdog(const HarnessWatchdog&) = delete;
  HarnessWatchdog& operator=(const HarnessWatchdog&) = delete;

 private:
  void Run() {
    std::unique_lock lock(mutex_);
    if (changed_.wait_for(lock, k_fixture_watchdog, [this] { return stopped_; })) return;
    lock.unlock();
    std::fprintf(stderr, "Worker fixture watchdog expired: %s\n", label_.c_str());
    std::fflush(stderr);
    std::_Exit(124);
  }

  std::string label_;
  std::mutex mutex_;
  std::condition_variable changed_;
  bool stopped_ = false;
  std::thread thread_;
};

inline void EndAttempt(Tcp::socket& socket) {
  // A composed read can be between native reads while it consumes buffered bytes. Closing
  // ends the attempt even in that gap; cancelling only the current native read would not.
  boost::system::error_code ignored;
  [[maybe_unused]] const auto closed = socket.close(ignored);
}

inline asio::awaitable<Reply> ExchangeOnce(Tcp::socket& socket, const Endpoint& endpoint,
                                           std::string_view request, const ExpireAt& expire,
                                           Upload upload) {
  boost::system::error_code ec;
  const auto token = asio::redirect_error(asio::use_awaitable, ec);
  co_await socket.async_connect(endpoint.socket, token);
  if (ec) co_return Reply{};

  std::string request_with_expect;
  std::string_view outgoing = request;
  if (upload == Upload::kExpectContinueThenClose) {
    const auto separator = request.find("\r\n\r\n");
    if (separator == std::string_view::npos) co_return Reply{};
    request_with_expect = std::string(request);
    request_with_expect.insert(separator, "\r\nExpect: 100-continue");
    const auto header_end = request_with_expect.find("\r\n\r\n") + 4;
    outgoing = std::string_view(request_with_expect).substr(0, header_end);
  }
  (void)co_await asio::async_write(socket, asio::buffer(outgoing.data(), outgoing.size()), token);
  if (ec) co_return Reply{};
  if (upload == Upload::kHalfClose || upload == Upload::kAwaitControlledExpiry) {
    // The scripted peer can distinguish a short request from a delayed packet at the upload
    // boundary, without a clock or closing the client's receive side.
    ec = socket.shutdown(Tcp::socket::shutdown_send, ec);
    if (ec) co_return Reply{};
  }
  if (upload == Upload::kAwaitControlledExpiry) {
    // Poll only the fixture's nonblocking decision. Each post yields the client's executor, so a
    // fixture-side signal cannot block the event loop that must deliver the controlled expiry.
    for (;;) {
      if (expire && expire(Wait::kFirstHeader)) {
        EndAttempt(socket);
        co_return Reply{};
      }
      co_await asio::post(socket.get_executor(), asio::use_awaitable);
    }
  }
  const auto maybe_expire = [&](Wait point) {
    if (expire && expire(point))
      asio::post(socket.get_executor(), [&socket] { EndAttempt(socket); });
  };
  boost::beast::flat_buffer buffer;
  bool interim = false;
  for (;;) {
    ReplyParser parser;
    maybe_expire(interim ? Wait::kHeaderAfterInterim : Wait::kFirstHeader);
    (void)co_await http::async_read_header(socket, buffer, parser, token);
    if (ec) co_return Reply{};
    if (parser.Status() < 200) {
      interim = true;
      if (upload == Upload::kExpectContinueThenClose && parser.Status() != 100)
        throw std::runtime_error("expected HTTP 100 Continue before the controlled close");
      if (upload == Upload::kExpectContinueThenClose && expire &&
          expire(Wait::kHeaderAfterInterim)) {
        EndAttempt(socket);
        co_return Reply{};
      }
      continue;
    }
    if (!parser.is_done()) {
      maybe_expire(Wait::kBody);
      (void)co_await http::async_read(socket, buffer, parser, token);
      if (ec) co_return Reply{};
    }
    co_return parser.Take();
  }
}

inline Reply ExchangeBytes(const Endpoint& endpoint, std::string_view request,
                           const ExpireAt& expire, Upload upload,
                           DeadlineMode deadline = DeadlineMode::kReal,
                           std::string_view watchdog_label = "Worker fixture attempt") {
  asio::io_context io;
  Tcp::socket socket(io);
  std::optional<asio::steady_timer> timer;
  std::optional<HarnessWatchdog> watchdog;
  if (deadline == DeadlineMode::kReal) {
    timer.emplace(io, k_attempt_deadline);
    timer->async_wait([&](const boost::system::error_code& ec) {
      if (!ec) EndAttempt(socket);
    });
  } else {
    watchdog.emplace(watchdog_label);
  }
  Reply answer;
  asio::co_spawn(io, ExchangeOnce(socket, endpoint, request, expire, upload),
                 [&](std::exception_ptr error, Reply reply) {
                   if (timer) (void)timer->cancel();
                   if (error) std::rethrow_exception(error);
                   answer = std::move(reply);
                 });
  io.run();
  return answer;
}

inline Reply Exchange(const Endpoint& endpoint, const Report& report, const ExpireAt& expire = {},
                      DeadlineMode deadline = DeadlineMode::kReal,
                      std::string_view watchdog_label = "Worker fixture attempt") {
  return ExchangeBytes(endpoint, report.Request(endpoint.authority), expire, Upload::kKeepOpen,
                       deadline, watchdog_label);
}

inline bool ConsumeAckDigits(std::string_view& text) {
  const auto end = text.find_first_not_of("0123456789");
  const auto count = end == std::string_view::npos ? text.size() : end;
  text.remove_prefix(count);
  return count != 0;
}

// Consume one RFC 8259 number lexically, without interpreting its magnitude.
inline bool ConsumeAckNumber(std::string_view& text) {
  if (text.starts_with('-')) text.remove_prefix(1);
  if (text.starts_with('0')) {
    text.remove_prefix(1);
  } else if (!ConsumeAckDigits(text)) {
    return false;
  }
  if (text.starts_with('.')) {
    text.remove_prefix(1);
    if (!ConsumeAckDigits(text)) return false;
  }
  if (text.starts_with('e') || text.starts_with('E')) {
    text.remove_prefix(1);
    if (text.starts_with('+') || text.starts_with('-')) text.remove_prefix(1);
    if (!ConsumeAckDigits(text)) return false;
  }
  return text.empty() ||
         std::string_view(" \t\r\n,]}").find(text.front()) != std::string_view::npos;
}

// ACK semantics only use a boolean. Replace number tokens (never string bytes) with 0 so
// the JSON decoder still checks structure, UTF-8 and decoded keys without a native range limit.
inline std::optional<std::string> NormalizeAckNumbers(std::string_view text) {
  std::string result;
  result.reserve(text.size());
  bool in_string = false;
  bool escaped = false;
  while (!text.empty()) {
    const char first = text.front();
    if (!in_string && (first == '-' || (first >= '0' && first <= '9'))) {
      if (!ConsumeAckNumber(text)) return std::nullopt;
      result.push_back('0');
      continue;
    }
    result.push_back(first);
    text.remove_prefix(1);
    if (escaped) {
      escaped = false;
    } else if (in_string && first == '\\') {
      escaped = true;
    } else if (first == '"') {
      in_string = !in_string;
    }
  }
  return result;
}

inline std::optional<std::string> NormalizeAckSurrogates(std::string_view text) {
  const auto hex = [](char value) -> std::optional<unsigned> {
    if (value >= '0' && value <= '9') return static_cast<unsigned>(value - '0');
    if (value >= 'a' && value <= 'f') return static_cast<unsigned>(value - 'a' + 10);
    if (value >= 'A' && value <= 'F') return static_cast<unsigned>(value - 'A' + 10);
    return std::nullopt;
  };
  std::string result;
  result.reserve(text.size());
  bool in_string = false;
  bool escaped = false;
  while (!text.empty()) {
    const char first = text.front();
    if (in_string && escaped && first == 'u' && text.size() >= 5) {
      const auto digit1 = hex(text[1]);
      const auto digit2 = hex(text[2]);
      const auto digit3 = hex(text[3]);
      const auto digit4 = hex(text[4]);
      if (!digit1 || !digit2 || !digit3 || !digit4) return std::nullopt;
      const auto value = (*digit1 << 12U) | (*digit2 << 8U) | (*digit3 << 4U) | *digit4;
      if (value >= 0xD800U && value <= 0xDFFFU) {
        result.append("uFFFD");
        text.remove_prefix(5);
        escaped = false;
        continue;
      }
    }
    result.push_back(first);
    text.remove_prefix(1);
    if (escaped) {
      escaped = false;
    } else if (in_string && first == '\\') {
      escaped = true;
    } else if (first == '"') {
      in_string = !in_string;
    }
  }
  return result;
}

inline bool Acknowledged(const Reply& reply) {
  if (reply.status != 200 || reply.body.starts_with("\xef\xbb\xbf") ||
      reply.body.find('\0') != std::string::npos)
    return false;
  const auto body = NormalizeAckNumbers(reply.body);
  if (!body) return false;
  const auto normalized = NormalizeAckSurrogates(*body);
  if (!normalized) return false;
  unsigned occurrences = 0;
  const auto value = Json::parse(
      *normalized,
      [&](int depth, Json::parse_event_t event, Json& leaf) {
        if (depth == 1 && event == Json::parse_event_t::key && leaf == "acknowledged")
          ++occurrences;
        return true;
      },
      false);
  return value.is_object() && occurrences == 1 && value.at("acknowledged").is_boolean() &&
         value.at("acknowledged") == true;
}

inline bool FinalRefusal(unsigned status) { return status >= 400 && status < 500 && status != 408; }

enum class Finished { kAcknowledged, kFinalRefusal, kCooperativeStop, kNoRunningAccepted };

template <typename Send, typename Stop, typename AbandonRunning>
Finished Run(Report terminal, bool start_with_running, Send send, Stop stop,
             AbandonRunning abandon_running) {
  if (terminal.outcome != "completed" && terminal.outcome != "failed")
    throw std::runtime_error("invalid test Worker terminal report");
  bool running_accepted = false;
  if (start_with_running) {
    const Report running{terminal.job, terminal.worker, {}};
    while (!stop()) {
      const auto reply = send(running);
      if (reply.status == 204) {
        running_accepted = true;
        break;
      }
      if (FinalRefusal(reply.status) || abandon_running()) break;
    }
  }
  if (stop()) return Finished::kCooperativeStop;
  if (terminal.outcome == "completed" && !running_accepted) return Finished::kNoRunningAccepted;
  while (!stop()) {
    const auto reply = send(terminal);
    if (Acknowledged(reply)) return Finished::kAcknowledged;
    if (FinalRefusal(reply.status)) return Finished::kFinalRefusal;
  }
  return Finished::kCooperativeStop;
}

}  // namespace sitometron::test::worker_v1

#endif
