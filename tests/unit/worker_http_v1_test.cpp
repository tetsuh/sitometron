#include <algorithm>
#include <array>
#include <atomic>
#include <boost/asio/read.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/hash2/sha2.hpp>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <initializer_list>
#include <iostream>
#include <latch>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "apps/sitometrond/composition.hpp"
#include "job_orchestrator.hpp"
#include "retirement_test_support.hpp"
#include "sitometron/journal/replay.hpp"
#include "sitometron/journal/segment_journal.hpp"
#include "tests/support/process_control_test_support.hpp"
#include "tests/support/worker_v1_test_client.hpp"

namespace {
namespace worker = sitometron::test::worker_v1;
namespace proc = sitometron::test::process;
namespace retired = sitometron::test::retirement;
namespace daemon = sitometron::daemon;
namespace journal = sitometron::journal;
namespace core = sitometron::core;
namespace internal = core::internal;
namespace http = sitometron::http;
using worker::Json;
using worker::Tcp;

void Require(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error(message);
}

std::string Text(const std::filesystem::path& path) {
  const auto utf8 = path.u8string();
  return {utf8.begin(), utf8.end()};
}
Json ReadJson(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  Require(static_cast<bool>(input), "cannot open " + Text(path));
  std::ostringstream text;
  text << input.rdbuf();
  return worker::ParseStrictJson(text.str());
}

Tcp::endpoint Local(std::uint16_t port) {
  return {worker::asio::ip::make_address("127.0.0.1"), port};
}

struct Response {
  int status = 0;
  std::string version;
  std::map<std::string, std::string, std::less<>> headers;
  std::string body;
  bool is_head = false;
  std::vector<std::pair<std::string, std::string>> header_fields;
};

std::size_t HeaderCount(const Response& response, std::string_view name) {
  if (!response.header_fields.empty())
    return static_cast<std::size_t>(std::ranges::count_if(
        response.header_fields, [name](const auto& field) { return field.first == name; }));
  return response.headers.contains(std::string(name)) ? 1U : 0U;
}

std::string HeaderValue(const Response& response, std::string_view name) {
  const auto it = response.headers.find(std::string(name));
  Require(it != response.headers.end(), "missing response header: " + std::string(name));
  return it->second;
}

struct ResponseFraming {
  bool framed = false;
  std::optional<std::size_t> content_length;
  bool chunked = false;
  bool is_head = false;
};

ResponseFraming ValidateResponseFraming(const Response& response) {
  for (const auto singleton : {"content-type", "content-length", "allow", "location"})
    Require(HeaderCount(response, singleton) <= 1,
            "response repeated singleton header: " + std::string(singleton));
  const auto content_length = response.headers.find("content-length");
  const auto transfer_encoding = response.headers.find("transfer-encoding");
  const bool has_length = HeaderCount(response, "content-length") != 0;
  const bool has_transfer = HeaderCount(response, "transfer-encoding") != 0;
  if (response.status == 204) {
    Require(!has_length && !has_transfer && response.body.empty(),
            "204 response has forbidden framing or a body");
    return {false, std::nullopt, false, response.is_head};
  }
  Require(!(has_length && has_transfer), "response has both Content-Length and Transfer-Encoding");
  if (has_transfer) {
    Require(transfer_encoding->second == "chunked", "response Transfer-Encoding is not chunked");
    return {true, std::nullopt, true, response.is_head};
  }
  if (has_length) {
    std::size_t length = 0;
    const auto value = std::string_view(content_length->second);
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), length);
    Require(parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size(),
            "response Content-Length is not a decimal length");
    if (response.is_head)
      Require(response.body.empty(), "HEAD response carried a body");
    else
      Require(length == response.body.size(), "response Content-Length does not match its body");
    return {true, length, false, response.is_head};
  }
  return {false, std::nullopt, false, response.is_head};
}

Response Decode(std::string_view bytes, bool is_head = false) {
  Response response;
  response.is_head = is_head;
  if (bytes.empty()) return response;
  worker::http::response_parser<worker::http::string_body> parser;
  parser.eager(true);
  parser.skip(is_head);
  parser.body_limit(boost::none);
  boost::system::error_code error;
  const auto consumed = parser.put(worker::asio::buffer(bytes.data(), bytes.size()), error);
  Require(!error, "invalid Worker response framing: " + error.message());
  Require(parser.is_done(), "Worker response is not complete");
  Require(consumed == bytes.size(), "bytes followed the complete Worker response");
  const auto message = parser.release();
  response.version = "HTTP/" + std::to_string(message.version() / 10) + "." +
                     std::to_string(message.version() % 10);
  response.status = static_cast<int>(message.result_int());
  for (const auto& field : message) {
    auto key = std::string(field.name_string());
    std::ranges::transform(key, key.begin(), [](char c) {
      return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
    });
    auto value = std::string(field.value());
    response.header_fields.emplace_back(key, value);
    response.headers.emplace(std::move(key), std::move(value));
  }
  response.body = message.body();
  (void)ValidateResponseFraming(response);
  return response;
}

void Write(Tcp::socket& socket, std::string_view bytes) {
  worker::asio::write(socket, worker::asio::buffer(bytes));
}

std::string ReadClose(Tcp::socket& socket) {
  std::string bytes;
  std::array<char, 4096> chunk{};
  boost::system::error_code ec;
  while (!ec) {
    const auto count = socket.read_some(worker::asio::buffer(chunk), ec);
    bytes.append(chunk.data(), count);
  }
  if (ec != worker::asio::error::eof && ec != worker::asio::error::connection_reset)
    throw boost::system::system_error(ec);
  return bytes;
}

Response Wire(const Tcp::endpoint& endpoint, std::string_view request) {
  worker::asio::io_context context;
  Tcp::socket socket(context);
  socket.connect(endpoint);
  Write(socket, request);
  const bool is_head = request.starts_with("HEAD ");
  return Decode(ReadClose(socket), is_head);
}

bool Connects(const Tcp::endpoint& endpoint) {
  worker::asio::io_context context;
  Tcp::socket socket(context);
  boost::system::error_code ec;
  return !socket.connect(endpoint, ec);
}

std::string Path(std::string_view route, const core::Uuid& job = retired::Job(1)) {
  return "/worker/v1/jobs/" + job.value + "/" + std::string(route);
}
std::string Body(std::string_view outcome = {}, unsigned worker_number = 1) {
  Json body{{"worker_id", retired::Worker(worker_number).value}};
  if (!outcome.empty()) body["outcome"] = outcome;
  return body.dump();
}
std::string Request(std::string_view method, std::string_view path,
                    std::optional<std::string> body = std::nullopt,
                    std::string_view media = "application/json", std::string_view extra = {}) {
  std::string req;
  req.append(method).append(" ").append(path).append(" HTTP/1.1\r\nHost: localhost\r\n");
  if (body) {
    if (!media.empty()) req.append("Content-Type: ").append(media).append("\r\n");
    req.append("Content-Length: ").append(std::to_string(body->size())).append("\r\n");
  }
  req.append(extra).append("Connection: close\r\n\r\n");
  if (body) req.append(*body);
  return req;
}

void Status(const Response& response, int expected, std::string_view what) {
  Require(response.status == expected, std::string(what) + ": expected HTTP " +
                                           std::to_string(expected) + ", got " +
                                           std::to_string(response.status));
  Require(response.version == "HTTP/1.1", "expected HTTP/1.1 response");
}
void Error(const Response& response, int expected, std::string_view domain_text,
           std::string_view code_text) {
  Status(response, expected, code_text);
  const auto framing = ValidateResponseFraming(response);
  Require(framing.framed && !framing.is_head,
          "body-bearing error response is not completely framed");
  // Compare JSON strings as JSON values so MSVC need not pick a mixed-type equality overload.
  const auto [domain, code] =
      std::pair{Json(std::string(domain_text)), Json(std::string(code_text))};
  const auto value = worker::ParseStrictJson(response.body);
  const auto& error = value.at("error");
  if (expected == 405)
    Require(HeaderCount(response, "allow") == 1 && HeaderValue(response, "allow") == "POST",
            "Worker 405 response must contain exactly one Allow: POST header");
  Require(HeaderCount(response, "content-type") == 1 &&
              HeaderValue(response, "content-type") == "application/json" && value.size() == 1 &&
              error.size() == 4 && error.at("domain") == domain && error.at("code") == code &&
              error.at("message").is_string() && error.at("details") == Json::object(),
          "wrong envelope for " + std::string(code_text) + ": " + response.body);
}
void Running(const Response& response) {
  Status(response, 204, "running report");
  (void)ValidateResponseFraming(response);
}
void Ack(const Response& response, bool authorized) {
  Status(response, authorized ? 200 : 202, "terminal report");
  const auto framing = ValidateResponseFraming(response);
  Require(framing.framed && !framing.is_head,
          "body-bearing acknowledgment response is not completely framed");
  Require(response.headers.at("content-type") == "application/json" &&
              worker::ParseStrictJson(response.body) == Json{{"acknowledged", authorized}},
          "terminal report acknowledgment body differed");
}
void HeadMatches(const Response& head, const Response& non_head) {
  Status(head, 405, "HEAD on Worker route");
  const auto head_framing = ValidateResponseFraming(head);
  const auto non_head_framing = ValidateResponseFraming(non_head);
  Require(non_head_framing.framed && !non_head_framing.chunked &&
              non_head_framing.content_length.has_value(),
          "non-HEAD 405 lacks a validated Content-Length");
  Require(head_framing.framed && !head_framing.chunked && head_framing.content_length.has_value() &&
              head_framing.content_length == non_head_framing.content_length,
          "HEAD Content-Length does not match the validated non-HEAD representation");
  Require(HeaderCount(head, "content-type") == 1 && HeaderCount(non_head, "content-type") == 1 &&
              HeaderValue(head, "content-type") == "application/json" &&
              HeaderValue(non_head, "content-type") == "application/json",
          "HEAD and non-HEAD responses must contain exactly one JSON Content-Type header");
  Require(HeaderCount(head, "allow") == 1 && HeaderCount(non_head, "allow") == 1 &&
              HeaderValue(head, "allow") == "POST" && HeaderValue(non_head, "allow") == "POST",
          "HEAD and non-HEAD responses must both contain exactly one Allow: POST header");
  Require(head.header_fields == non_head.header_fields && head.headers == non_head.headers,
          "HEAD headers do not match the non-HEAD representation");
  Require(head.body.empty(), "HEAD response carried a body");
}

// The adapter supplies test-only observation points, never a replacement route or backend. A
// false hook result is used only at injection points (snapshot read failure / timer expiry).
class Hooks final {
 public:
  using Function = bool (*)(void*, std::string_view);
  static bool Visit(void* ctx, std::string_view point) {
    return static_cast<Hooks*>(ctx)->OnPoint(point);
  }
  void AfterBind(std::function<void()> action) { after_bind_ = std::move(action); }
  void Arm(std::string_view point, bool result = true, bool repeat = false) {
    std::lock_guard lock(mutex_);
    slots_[std::string(point)] = Slot{false, false, result, repeat};
    finished_ = false;
  }
  bool Wait(std::string_view point) {
    std::unique_lock lock(mutex_);
    auto& slot = slots_.at(std::string(point));
    changed_.wait(lock, [&] { return slot.entered || finished_; });
    return slot.entered;
  }
  bool WaitForVisits(std::string_view point, std::size_t count) {
    std::unique_lock lock(mutex_);
    auto& slot = slots_.at(std::string(point));
    changed_.wait(lock, [&] { return slot.visits >= count || finished_; });
    return slot.visits >= count;
  }
  std::size_t Visits(std::string_view point) const {
    std::lock_guard lock(mutex_);
    return slots_.at(std::string(point)).visits;
  }
  void Release(std::string_view point) {
    std::lock_guard lock(mutex_);
    slots_.at(std::string(point)).release = true;
    changed_.notify_all();
  }
  void ReleaseAll() {
    std::lock_guard lock(mutex_);
    for (auto& [name, slot] : slots_) slot.release = true;
    changed_.notify_all();
  }
  void Disarm(std::string_view point) {
    std::unique_lock lock(mutex_);
    const auto it = slots_.find(std::string(point));
    if (it == slots_.end()) return;
    it->second.release = true;
    changed_.notify_all();
    changed_.wait(lock, [&] {
      const auto current = slots_.find(std::string(point));
      return current == slots_.end() || current->second.visitors == 0;
    });
    slots_.erase(std::string(point));
    changed_.notify_all();
  }
  bool Armed(std::string_view point) const {
    std::lock_guard lock(mutex_);
    return slots_.contains(std::string(point));
  }
  void Finished() {
    std::lock_guard lock(mutex_);
    finished_ = true;
    changed_.notify_all();
  }

 private:
  struct Slot {
    bool entered;
    bool release;
    bool result;
    bool repeat;
    std::size_t visits = 0;
    std::size_t visitors = 0;
  };
  bool OnPoint(std::string_view point) {
    if (point == "fixture_worker_bound" && after_bind_) std::exchange(after_bind_, {})();
    std::unique_lock lock(mutex_);
    const auto it = slots_.find(point);
    if (it == slots_.end()) return true;
    auto& slot = it->second;
    ++slot.visits;
    changed_.notify_all();
    ++slot.visitors;
    bool result = true;
    if (slot.entered) {
      result = slot.repeat ? slot.result : true;
    } else {
      slot.entered = true;
      changed_.notify_all();
      changed_.wait(lock, [&] { return slot.release; });
      result = slot.result;
    }
    --slot.visitors;
    changed_.notify_all();
    return result;
  }
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  std::function<void()> after_bind_;
  std::map<std::string, Slot, std::less<>> slots_;
  bool finished_ = false;
};

class Pending final {
 public:
  Pending(Hooks& hooks, std::function<Response()> call, std::function<void()> before_wait = {},
          std::function<void()> after_wait = {})
      : hooks_(hooks),
        before_wait_(std::move(before_wait)),
        after_wait_(std::move(after_wait)),
        future_(std::async(std::launch::async, [&, call = std::move(call)] {
          try {
            auto result = call();
            hooks.Finished();
            return result;
          } catch (...) {
            hooks.Finished();
            throw;
          }
        })) {}
  ~Pending() {
    const bool pending = future_.valid();
    if (pending) hooks_.ReleaseAll();
    if (before_wait_) before_wait_();
    if (pending) future_.wait();
    if (after_wait_) after_wait_();
  }
  Response Take() { return future_.get(); }

 private:
  Hooks& hooks_;
  std::function<void()> before_wait_;
  std::function<void()> after_wait_;
  std::future<Response> future_;
};

// Fixture wiring once Worker support is present. ADL keeps the tests buildable before the
// production factory exists. The RED path sends the very same requests through the only current
// listener (External REST), so missing Worker behavior fails at the wire assertion, not at link.
template <typename Config>
std::pair<std::shared_ptr<void>, std::uint16_t> StartWorker(const Config& options,
                                                            internal::JobOrchestrator& writer,
                                                            http::Backend& rest, Hooks& hooks) {
  std::string error;
  if constexpr (requires {
                  StartWorkerListenerForTest(options, writer, &hooks, &Hooks::Visit, error);
                }) {
    auto listener = StartWorkerListenerForTest(options, writer, &hooks, &Hooks::Visit, error);
    Require(static_cast<bool>(listener), "Worker listener did not start: " + error);
    const auto port = listener->port();
    return {std::shared_ptr<void>(std::move(listener)), port};
  } else {
    auto server = std::make_shared<http::Server>(options.http, rest);
    Require(server->Start(error), "baseline REST listener did not start: " + error);
    return {server, server->port()};
  }
}

class Effects final : public core::ApplicationRunnerPort, public core::SessionRetainerPort {
 public:
  void HandoffLaunch(core::ApplicationLaunchRequest&&) noexcept override {}
  void HandoffCooperativeStop(core::ApplicationStopRequest&&) noexcept override {}
  void HandoffForcedStop(core::ApplicationStopRequest&&) noexcept override {}
  void HandoffRetainSameIdentity(core::SessionRetainRequest&&) noexcept override {}
};

class Journal final : public core::JobJournalPort {
 public:
  explicit Journal(const std::string& path) : disk_(journal::SystemFileSystem()) {
    const auto opened = disk_.Open(path);
    Require(opened.ok, "fixture Journal open failed: " + opened.detail);
  }
  core::LogicalCommitResult Commit(const core::LogicalJobEvent& event) noexcept override {
    const auto next = next_.exchange(core::LogicalCommitResult::kCommitted);
    if (next == core::LogicalCommitResult::kDefiniteFailure) return next;
    const auto committed = disk_.Commit(event);
    if (committed != core::LogicalCommitResult::kCommitted) return committed;
    std::lock_guard lock(mutex_);
    records_.push_back(event);
    return next;
  }
  void Next(core::LogicalCommitResult result) { next_.store(result); }
  std::vector<core::LogicalJobEvent> Records() const {
    std::lock_guard lock(mutex_);
    return records_;
  }

 private:
  journal::SegmentJournal disk_;
  std::atomic<core::LogicalCommitResult> next_{core::LogicalCommitResult::kCommitted};
  mutable std::mutex mutex_;
  std::vector<core::LogicalJobEvent> records_;
};

struct FixtureOptions {
  std::size_t capacity = 4;
  std::uint16_t port = 0;
  bool with_worker = true;
  std::size_t normal_capacity = 4;
  std::uint64_t initial_ingress_sequence = 1;
  // Longer than the named CTest timeout: forced-expiry vectors must not pass via the real timer.
  std::uint64_t header_timeout_ms = 600000;
  std::uint64_t body_timeout_ms = 600000;
};

class Fixture final {
 public:
  explicit Fixture(const std::filesystem::path& directory, FixtureOptions settings = {},
                   std::function<void()> after_bind = {}) {
    std::filesystem::create_directories(directory);
    const auto path = Text(directory);
    const auto replay = journal::ReplayJournal(journal::SystemFileSystem(), path,
                                               journal::ReplayOptions{settings.capacity});
    Require(replay.status == journal::ReplayStatus::kReplayed,
            "fixture could not replay its Journal: " + replay.detail);
    journal_ = std::make_unique<Journal>(path);
    internal::Config config;
    config.max_jobs = settings.capacity;
    config.normal_capacity = settings.normal_capacity;
    config.trace_capacity = 1024;
    config.completion_capacity = 128;
    config.handoff_capacity = 4;
    config.ack_capacity = 8;
    config.callback_registration_capacity = 17;
    config.hold_supervisor_for_test = true;
    config.initial_ingress_sequence = settings.initial_ingress_sequence;
    config.initial_journal_sequence = replay.next_sequence;
    config.replayed_jobs = replay.jobs;
    config.replayed_created_sequences = replay.created_sequences;
    config.unresolved_jobs = replay.unresolved;
    config.ports = {&clock_, journal_.get(), &effects_, &effects_, &identity_};
    writer = std::make_unique<internal::JobOrchestrator>(config);
    rest = daemon::MakeJobBackend(*writer, settings.capacity, replay.jobs,
                                  std::vector<std::string>{"app"});
    options.http.listen_port = settings.port;
    options.http.header_timeout_ms = settings.header_timeout_ms;
    options.http.body_timeout_ms = settings.body_timeout_ms;
    if (settings.with_worker) {
      worker_hooks.AfterBind(std::move(after_bind));
      auto [owner, bound_port] = StartWorker(options, *writer, *rest, worker_hooks);
      listener_ = std::move(owner);
      worker_port = bound_port;
    }
  }
  ~Fixture() { Stop(); }
  void Stop() {
    worker_hooks.ReleaseAll();
    listener_.reset();
    rest.reset();
    writer.reset();
    journal_.reset();
  }
  Response Exchange(std::string_view request) { return Wire(Local(worker_port), request); }
  Response Report(std::string_view outcome = {}, unsigned job = 1, unsigned worker_number = 1) {
    return Exchange(Request("POST",
                            Path(outcome.empty() ? "running" : "outcome", retired::Job(job)),
                            Body(outcome, worker_number)));
  }
  template <typename Input>
  void Commit(const Input& input) {
    Require(retired::Success(*writer, retired::Submit(*writer, input)),
            "fixture input did not commit");
  }
  void Apply(const retired::Plan& plan, std::size_t from = 0,
             std::optional<std::size_t> end = std::nullopt) {
    for (auto i = from; i < end.value_or(plan.inputs.size()); ++i) Commit(plan.inputs.at(i));
  }
  void Prepare(bool observed = true, bool failed = false, unsigned job = 1) {
    retired::Plan plan;
    plan.Running(job, failed);
    Apply(plan, 0, !observed ? 3 : 4);
  }
  void Observe(unsigned job = 1) {
    retired::Plan plan;
    plan.Running(job);
    Commit(plan.inputs.at(3));
  }
  void Finalize(const std::string& outcome = "succeeded", unsigned job = 1) {
    const auto data = Json{{"session_id", retired::Job(job).value}}.dump();
    Commit(retired::Event(job, "session_retain_requested", data));
    Commit(retired::Event(job, "session_retained", data));
    Commit(retired::Event(job, "finalization_completed"));
    Commit(retired::Terminal(job, outcome));
  }
  void Close(const std::string& outcome = "failed", unsigned job = 1) {
    Commit(retired::Exit(job));
    Finalize(outcome, job);
    Commit(retired::Release(job));
    Commit(retired::Cleanup(job));
  }
  core::Snapshot Snapshot(unsigned job = 1) const {
    auto snapshot = writer->SnapshotFor(retired::Job(job));
    if (!snapshot) throw std::bad_optional_access{};
    return std::move(*snapshot);
  }
  std::size_t Records(core::EventType type) const {
    const auto records = journal_->Records();
    return static_cast<std::size_t>(
        std::ranges::count(records, type, &core::LogicalJobEvent::event_type));
  }
  auto Counts() const {
    return std::array{writer->CopyIngressSequences().size(), writer->writer_turn_count(),
                      journal_->Records().size(), writer->admission_attempt_count()};
  }
  void NextCommit(core::LogicalCommitResult result) { journal_->Next(result); }
  std::vector<core::LogicalJobEvent> RecordList() const { return journal_->Records(); }

  daemon::StartupConfig options;
  Hooks worker_hooks;
  std::uint16_t worker_port = 0;
  std::unique_ptr<internal::JobOrchestrator> writer;
  std::unique_ptr<http::Backend> rest;

 private:
  sitometron::test::FakeClock clock_{{{"2026-11-28T00:00:00Z"}, {0}}};
  Effects effects_;
  sitometron::test::FakeIdentitySource identity_{retired::Jobs(), retired::Workers(),
                                                 retired::Launches()};
  std::unique_ptr<Journal> journal_;
  std::shared_ptr<void> listener_;
};

// Scenario fragments use this translation unit's private fixtures and helpers.
// clang-format off
#include "tests/support/worker_v1_composition_checks.hpp"
#include "tests/support/worker_v1_wire_checks.hpp"
#include "tests/support/worker_v1_lifecycle_checks.hpp"
#include "tests/support/worker_v1_concurrency_checks.hpp"
#include "tests/support/worker_v1_retry_checks.hpp"
// clang-format on

constexpr std::pair<std::string_view, void (*)()> k_checks[] = {
    {"worker_v1_listener_loopback_only", ListenerLoopbackOnly},
    {"worker_v1_endpoint_in_environment", EndpointInEnvironment},
    {"worker_v1_running_after_launch_observed", RunningAfterLaunchObserved},
    {"worker_v1_outcome_recorded_then_acknowledged", OutcomeRecordedThenAcknowledged},
    {"worker_v1_repetition_answered_from_binding", RepetitionAnsweredFromBinding},
    {"worker_v1_conflicting_report_refused", ConflictingReportRefused},
    {"worker_v1_identity_mismatch_refused", IdentityMismatchRefused},
    {"worker_v1_report_after_exit_refused", ReportAfterExitRefused},
    {"worker_v1_job_not_resident", JobNotResident},
    {"worker_v1_not_ready_and_busy", NotReadyAndBusy},
    {"worker_v1_listener_has_its_own_thread", ListenerHasItsOwnThread},
    {"worker_v1_request_rules", RequestRules},
    {"worker_v1_error_envelope_and_codes", ErrorEnvelopeAndCodes},
    {"worker_v1_openapi_contract", OpenApiContract},
    {"rest_v1_worker_job_succeeds", WorkerJobSucceeds},
};
}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) return 2;
  for (const auto& [name, check] : k_checks) {
    if (name != argv[1]) continue;
    try {
      check();
      return 0;
    } catch (const std::exception& error) {
      std::cerr << name << ": " << error.what() << '\n';
      return 1;
    }
  }
  return 2;
}
