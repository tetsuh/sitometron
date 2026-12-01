#ifndef SITOMETRON_TEST_WORKER_V1_RETRY_CHECKS_HPP_
#define SITOMETRON_TEST_WORKER_V1_RETRY_CHECKS_HPP_

worker::Reply ClientReply(Response response) {
  return {static_cast<unsigned>(response.status), std::move(response.body)};
}

std::string ReplyBytes(unsigned status, std::string_view body) {
  if (status == 204) return "HTTP/1.1 204 Test\r\nConnection: close\r\n\r\n";
  return "HTTP/1.1 " + std::to_string(status) + " Test\r\nContent-Type: application/json\r\n" +
         "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" +
         std::string(body);
}

// Script complete and intentionally incomplete responses over a real loopback stream to exercise
// the *same* client used by the test child. Its synthetic deadline cancels a pending read while
// the peer keeps its send side open. No time measurement decides any step.
struct ClientStep {
  std::string bytes;
  std::optional<worker::Wait> expire;
  unsigned status;
};

worker::asio::awaitable<std::string> ScriptPeer(Tcp::acceptor& acceptor, Tcp::socket& socket,
                                                std::string_view response,
                                                std::atomic_bool* diagnosed = nullptr) {
  co_await acceptor.async_accept(socket, worker::asio::use_awaitable);
  worker::http::request_parser<worker::http::string_body> parser;
  parser.eager(true);
  std::string received;
  std::size_t consumed = 0;
  std::array<char, 4096> bytes{};
  while (!parser.is_done()) {
    boost::system::error_code error;
    const auto count = co_await socket.async_read_some(
        worker::asio::buffer(bytes),
        worker::asio::redirect_error(worker::asio::use_awaitable, error));
    if (error == worker::asio::error::eof && diagnosed)
      diagnosed->store(true, std::memory_order_release);
    Require(error != worker::asio::error::eof,
            "scripted Worker upload ended before a complete request frame");
    if (error) throw boost::system::system_error(error, "reading scripted Worker request");
    received.append(bytes.data(), count);
    consumed += parser.put(
        worker::asio::buffer(received.data() + consumed, received.size() - consumed), error);
    if (error && error != worker::http::error::need_more)
      throw boost::system::system_error(error, "framing scripted Worker request");
  }
  Require(consumed == received.size(), "trailing bytes after scripted Worker request");
  if (!response.empty()) {
    (void)co_await worker::asio::async_write(socket, worker::asio::buffer(response),
                                             worker::asio::use_awaitable);
  }
  co_return received;
}

std::string RunScriptPeer(worker::asio::io_context& context, Tcp::acceptor& acceptor,
                          Tcp::socket& socket, std::string_view response,
                          std::atomic_bool* diagnosed = nullptr) {
  std::string received;
  std::exception_ptr failure;
  worker::asio::co_spawn(context, ScriptPeer(acceptor, socket, response, diagnosed),
                         [&](std::exception_ptr error, std::string request) {
                           failure = std::move(error);
                           received = std::move(request);
                         });
  context.run();
  if (failure) std::rethrow_exception(failure);
  return received;
}

struct SignalOnExit {
  std::latch* signal = nullptr;
  ~SignalOnExit() {
    if (signal) signal->count_down();
  }
};

void IncompleteClientRequest() {
  worker::asio::io_context context;
  Tcp::acceptor acceptor(context, Local(0));
  Tcp::socket socket(context);
  const auto endpoint =
      worker::ParseEndpoint("http://127.0.0.1:" + std::to_string(acceptor.local_endpoint().port()));
  auto truncated =
      worker::Report{retired::Job(1).value, retired::Worker(1).value, "completed"}.Request(
          endpoint.authority);
  truncated.pop_back();  // Content-Length still advertises the missing last byte.
  std::atomic_bool frame_checked = false;
  auto peer = std::async(std::launch::async, [&] {
    return RunScriptPeer(context, acceptor, socket, "", &frame_checked);
  });
  bool expired = false;
  const auto reply = worker::ExchangeBytes(
      endpoint, truncated,
      [&](worker::Wait point) {
        if (point != worker::Wait::kFirstHeader) return false;
        // The peer signals diagnosis from its own thread. This callback only reads that signal;
        // it never blocks the client's executor while the controlled expiry is delivered.
        expired = frame_checked.load(std::memory_order_acquire);
        return expired;
      },
      worker::Upload::kAwaitControlledExpiry, worker::DeadlineMode::kControlled);
  bool incomplete = false;
  try {
    (void)peer.get();
  } catch (const std::runtime_error& error) {
    incomplete = std::string_view(error.what()) ==
                 "scripted Worker upload ended before a complete request frame";
  }
  Require(incomplete && expired && reply.status == 0,
          "a short request must fail locally at the scripted upload/expiry boundary");
}

void ClientScript(const std::vector<ClientStep>& steps, worker::Finished wanted,
                  std::optional<std::size_t> stop_after = std::nullopt) {
  worker::asio::io_context context;
  Tcp::acceptor acceptor(context, Local(0));
  const auto endpoint =
      worker::ParseEndpoint("http://127.0.0.1:" + std::to_string(acceptor.local_endpoint().port()));
  const worker::Report terminal{retired::Job(1).value, retired::Worker(1).value, "completed"};
  std::size_t cursor = 0;
  const auto finished = worker::Run(
      terminal, true,
      [&](const worker::Report& report) {
        Require(cursor <= steps.size(), "test Worker invented an additional retry");
        const auto i = cursor++;
        const ClientStep step = i == 0 ? ClientStep{ReplyBytes(204, ""), {}, 204} : steps.at(i - 1);
        const auto expected =
            (i == 0 ? worker::Report{terminal.job, terminal.worker, {}} : terminal)
                .Request(endpoint.authority);
        std::latch attempt_finished(1);
        auto peer = std::async(std::launch::async, [&] {
          context.restart();
          Tcp::socket socket(context);
          auto received = RunScriptPeer(context, acceptor, socket, step.bytes);
          // Keep the incomplete response open through the attempt, independent of the socket
          // error the peer would see when the client aborts a read.
          if (step.expire) attempt_finished.wait();
          return received;
        });
        bool expiry_called = false;
        const auto reply = [&] {
          const SignalOnExit on_exit{&attempt_finished};
          return worker::ExchangeBytes(
              endpoint, report.Request(endpoint.authority),
              [&](worker::Wait point) {
                if (step.expire != point) return false;
                expiry_called = true;
                return true;
              },
              worker::Upload::kHalfClose, worker::DeadlineMode::kControlled);
        }();
        Require(peer.get() == expected,
                "the test Worker did not resend the identical request bytes");
        Require(reply.status == step.status && (!step.expire || expiry_called),
                "partial/interim/final client response classification differed");
        return reply;
      },
      [&] { return stop_after && cursor == *stop_after + 1; }, [] { return false; });
  Require(finished == wanted && cursor == steps.size() + 1,
          "test Worker stopped or retried incorrectly");
}

void ClientAckExtensions(const ClientStep& ack) {
  const auto body = R"({"acknowledged":true,"extension":1e400})";
  const std::string bom_body =
      "\xef\xbb\xbf"
      R"({"acknowledged":true})";
  std::string failures;
  const auto check = [&](std::string_view label, const std::vector<ClientStep>& steps) {
    try {
      ClientScript(steps, worker::Finished::kAcknowledged, steps.size());
    } catch (const std::exception& error) {
      failures += "\n  " + std::string(label) + ": " + error.what();
    }
  };
  const auto response = [](std::string_view payload) {
    return ClientStep{ReplyBytes(200, payload), {}, 200};
  };
  check("valid 1e400 extension did not acknowledge", {response(body)});
  check("leading UTF-8 BOM did not trigger retry", {response(bom_body), ack});
  check("lone high surrogate in an extension name did not acknowledge",
        {response(R"({"acknowledged":true,"\uD800":"name"})")});
  check("lone low surrogate in an extension value did not acknowledge",
        {response(R"({"acknowledged":true,"extension":"\uDEAD"})")});
  check("lone surrogates in nested extension text did not acknowledge",
        {response(R"({"acknowledged":true,"nested":{"text":"\uD800\uDEAD"}})")});
  check("duplicate top-level extension names did not acknowledge",
        {response(R"({"acknowledged":true,"extension":1,"extension":2})")});
  check("duplicate nested extension names did not acknowledge",
        {response(R"({"acknowledged":true,"nested":{"name":1,"\u006Eame":2}})")});
  check("distinct emoji and replacement top-level names did not acknowledge",
        {response(R"({"acknowledged":true,"\uD83D\uDE00":1,"\uFFFD":2})")});
  check("distinct emoji and replacement nested names did not acknowledge",
        {response(R"({"acknowledged":true,"nested":{"\uD83D\uDE00":1,"\uFFFD":2}})")});
  check("invalid hex escape in an extension did not trigger retry",
        {response(R"({"acknowledged":true,"\uD80X":"name"})"),
         response(R"({"acknowledged":true,"extension":"\uDEAX"})"),
         response(R"({"acknowledged":true,"nested":{"text":"\uD8X0"}})"), ack});
  const auto nested =
      R"({"extension":[-0.1E+400,{"numeric text":"1e+\"-00","acknowledged":false}],"acknowledg\u0065d":true})";
  check("nested number, escaped string or escaped ACK key did not acknowledge", {response(nested)});
  check("invalid extension number, invalid escape or numeric ACK did not trigger retry",
        {response(R"({"acknowledged":true,"extension":01})"),
         response(R"({"acknowledged":true,"extension":1.})"),
         response(R"({"acknowledged":true,"extension":1e+})"),
         response(R"({"acknowledged":true,"extension":1x})"),
         response(R"({"acknowledged":true,"extension":"\q"})"),
         response(R"({"acknowledged":1e400})"), ack});
  Require(failures.empty(), "scripted ACK extension/BOM cases failed:" + failures);
}

void ClientResponseSizes() {
  const auto ack = R"({"acknowledged":true})";
  const auto extended_header = [&](std::size_t size) {
    auto response = ReplyBytes(200, ack);
    response.insert(response.find("\r\n") + 2, "X-Extension: " + std::string(size, 'x') + "\r\n");
    return response;
  };
  const std::string extension(8U * 1024 * 1024, 'x');
  const auto extended_ack =
      std::string(R"({"acknowledged":true,"extension":")") + extension + "\"}";
  const auto extended_error =
      std::string(
          R"({"error":{"domain":"job","code":"job_not_found","message":"Missing job","details":{}},"extension":")") +
      extension + "\"}";
  std::string failures;
  const auto check = [&](std::string_view label, const ClientStep& step, worker::Finished wanted) {
    try {
      ClientScript({step}, wanted, 1);
    } catch (const std::exception& error) {
      failures += "\n  " + std::string(label) + ": " + error.what();
    }
  };
  check("8192-byte extension header hid 200 ACK", {extended_header(8192), {}, 200},
        worker::Finished::kAcknowledged);
  check("70 KiB extension header hid 200 ACK", {extended_header(70U * 1024), {}, 200},
        worker::Finished::kAcknowledged);
  check("body over 8 MiB hid 200 ACK", {ReplyBytes(200, extended_ack), {}, 200},
        worker::Finished::kAcknowledged);
  check("body over 8 MiB hid final 404", {ReplyBytes(404, extended_error), {}, 404},
        worker::Finished::kFinalRefusal);
  Require(failures.empty(), "scripted Worker response size cases failed:" + failures);
}

void ClientRetries() {
  const auto pending = ClientStep{ReplyBytes(202, R"({"acknowledged":false})"), {}, 202};
  const auto ack = ClientStep{ReplyBytes(200, R"({"acknowledged":true,"extension":1})"), {}, 200};
  IncompleteClientRequest();
  ClientAckExtensions(ack);
  ClientResponseSizes();
  const auto no_ack = [](std::string_view value) {
    return ClientStep{ReplyBytes(200, value), {}, 200};
  };
  const auto retry = [](unsigned status, std::string_view code) {
    return ClientStep{ReplyBytes(status, Json{{"error", {{"code", code}}}}.dump()), {}, status};
  };
  std::string nul_body = R"({"acknowledged":true})";
  nul_body.push_back('\0');
  nul_body.append("trailing bytes");
  // Both the NUL and trailer belong to the complete 200 body. The next exchange must retry.
  ClientScript({no_ack(nul_body), ack}, worker::Finished::kAcknowledged);
  ClientScript({pending, pending, no_ack(""), no_ack(R"({"acknowledged":false})"),
                no_ack("not JSON"), no_ack(R"({"acknowledged":false,"acknowledged":true})"),
                no_ack(R"({"acknowledged":true,"acknowledged":false})"),
                no_ack(R"({"acknowledged":false,"acknowledg\u0065d":true})"),
                no_ack(R"({"acknowledged":"true"})"), ack},
               worker::Finished::kAcknowledged);
  for (const auto status : {400U, 404U, 409U, 422U})
    ClientScript({retry(status, "final_refusal")}, worker::Finished::kFinalRefusal);
  for (const auto& step :
       {ClientStep{"", worker::Wait::kFirstHeader, 0},
        ClientStep{std::string(k_continue), worker::Wait::kHeaderAfterInterim, 0},
        ClientStep{"HTTP/1.1 200 Test\r\nContent-Length: 21\r\n\r\n{\"ack", worker::Wait::kBody,
                   0}}) {
    ClientScript({step, pending, step, ack}, worker::Finished::kAcknowledged);
    ClientScript({step}, worker::Finished::kCooperativeStop, 1);
  }
  ClientScript({pending}, worker::Finished::kCooperativeStop, 1);
  ClientScript({pending, {std::string(k_continue), {}, 0}, ack}, worker::Finished::kAcknowledged);
  ClientScript({retry(503, "service_failed"),
                retry(503, "busy"),
                retry(500, "internal"),
                retry(408, "request_timeout"),
                {"", {}, 0}},
               worker::Finished::kCooperativeStop, 5);
  ClientScript({pending, retry(503, "code_from_later_version"),
                retry(500, "code_from_later_version"), retry(408, "code_from_later_version"), ack},
               worker::Finished::kAcknowledged);
  ClientScript({pending, {std::string(k_continue), worker::Wait::kHeaderAfterInterim, 0}, ack},
               worker::Finished::kAcknowledged);
}

worker::Reply InterruptedInterim(Fixture& fixture, std::string_view outcome) {
  const auto endpoint =
      worker::ParseEndpoint("http://127.0.0.1:" + std::to_string(fixture.worker_port));
  const auto report =
      worker::Report{retired::Job(1).value, retired::Worker(1).value, std::string(outcome)};
  const auto reply = worker::ExchangeBytes(
      endpoint, report.Request(endpoint.authority),
      [](worker::Wait point) { return point == worker::Wait::kHeaderAfterInterim; },
      worker::Upload::kExpectContinueThenClose, worker::DeadlineMode::kControlled);
  Require(reply.status == 0, "recorded binding did not end after interim-only close");
  return reply;
}

void SuccessiveLive202(std::string_view outcome) {
  proc::Directory directory;
  Fixture fixture(directory.path());
  fixture.Prepare();
  Running(fixture.Report());
  Ack(fixture.Report(outcome), false);
  const auto state = outcome == "failed" ? "failed" : "succeeded";
  retired::Plan plan;
  plan.Running(1)
      .Add(retired::WorkerFact(1, state == std::string_view("failed") ? 2 : 1,
                               state == std::string_view("failed")))
      .Finalize(1, state);
  fixture.Apply(plan, 6, 9);
  const auto terminal =
      worker::Report{retired::Job(1).value, retired::Worker(1).value, std::string(outcome)};
  retired::Hold held(*fixture.writer, internal::WriterPhase::kAfterApply);
  const auto submission = SubmitHeld(fixture, retired::Terminal(1, state), held);
  unsigned attempts = 0;
  const auto finished = worker::Run(
      terminal, true,
      [&](const worker::Report& report) {
        if (report.outcome.empty()) return worker::Reply{204, {}};
        Require(report == terminal, "successive 202 retry changed the report identity");
        ++attempts;
        const auto response = fixture.Report(outcome);
        if (attempts < 3) {
          Ack(response, false);
          if (attempts == 2) {
            held.Release();
            Completed(fixture, submission);
          }
          return ClientReply(response);
        }
        Ack(response, true);
        return ClientReply(response);
      },
      [] { return false; }, [] { return false; });
  Require(finished == worker::Finished::kAcknowledged && attempts == 3,
          "live Worker loop did not stop at 200 after two 202 answers");
  Require(
      fixture.Records(core::EventType::kWorkerCompleted) == (outcome == "completed" ? 1U : 0U) &&
          fixture.Records(core::EventType::kWorkerFailed) == (outcome == "failed" ? 1U : 0U),
      "successive live 202 answers added a second Worker record");
}

void RecordedThenInterim(std::string_view outcome) {
  proc::Directory directory;
  Fixture fixture(directory.path());
  fixture.Prepare();
  Running(fixture.Report());
  const auto recorded = fixture.Report(outcome);
  Ack(recorded, false);
  const auto binding_counts = fixture.Counts();
  unsigned attempts = 0;
  const auto state = outcome == "failed" ? "failed" : "succeeded";
  const auto terminal =
      worker::Report{retired::Job(1).value, retired::Worker(1).value, std::string(outcome)};
  const auto finished = worker::Run(
      terminal, true,
      [&](const worker::Report& report) {
        if (report.outcome.empty()) return worker::Reply{204, {}};
        Require(report == terminal, "interim retry changed the report identity");
        ++attempts;
        if (attempts == 1) {
          const auto response = fixture.Report(outcome);
          Ack(response, false);
          Require(fixture.Counts() == binding_counts, "recorded 202 response changed writer state");
          return ClientReply(response);
        }
        if (attempts == 2) {
          const auto response = InterruptedInterim(fixture, outcome);
          Require(response.status == 0 && fixture.Counts() == binding_counts,
                  "interim-only retry entered ingress or changed the Journal");
          return response;
        }
        fixture.Finalize(state);
        const auto acknowledged = fixture.Report(outcome);
        Ack(acknowledged, true);
        return ClientReply(acknowledged);
      },
      [] { return false; }, [] { return false; });
  Require(finished == worker::Finished::kAcknowledged && attempts == 3,
          "interim-only binding retry did not reach the released acknowledgment");
  Require(
      fixture.Records(core::EventType::kWorkerCompleted) == (outcome == "completed" ? 1U : 0U) &&
          fixture.Records(core::EventType::kWorkerFailed) == (outcome == "failed" ? 1U : 0U),
      "interim-only binding retry added a second Worker fact");
}

void RecordedBeforeTransient(std::string_view outcome) {
  enum class Second { kRequestTimeout, kBusy };
  const auto state = outcome == "failed" ? "failed" : "succeeded";
  for (const auto status : {503U, 500U}) {
    for (const auto second : {Second::kRequestTimeout, Second::kBusy}) {
      proc::Directory directory;
      Fixture fixture(directory.path());
      fixture.Prepare();
      Running(fixture.Report());
      const auto recorded = fixture.Report(outcome);
      Ack(recorded, false);
      const auto binding_counts = fixture.Counts();
      unsigned attempts = 0;
      const auto finished = worker::Run(
          {retired::Job(1).value, retired::Worker(1).value, std::string(outcome)}, true,
          [&](const worker::Report& report) {
            if (report.outcome.empty()) return worker::Reply{204, {}};
            Require(report.outcome == outcome, "terminal transient changed the report identity");
            ++attempts;
            if (attempts == 1) return worker::Reply{status, R"({"error":{"code":"unknown"}})"};
            if (attempts == 2) {
              if (second == Second::kRequestTimeout) {
                const auto timeout = ReceiveTimeout(fixture, false, outcome);
                Error(timeout, 408, "request", "request_timeout");
                NoLeak(timeout);
              } else {
                const auto before = fixture.Counts();
                const auto busy = worker::Reply{503, R"({"error":{"code":"busy"}})"};
                Require(fixture.Counts() == before, "busy transient changed writer state");
                return busy;
              }
              Require(fixture.Counts() == binding_counts,
                      "second transient changed writer state before binding retry");
              return worker::Reply{408, R"({"error":{"code":"request_timeout"}})"};
            }
            if (attempts == 3) {
              Response binding;
              NoWriterChange(fixture, [&] {
                binding = fixture.Report(outcome);
                Ack(binding, false);
              });
              Require(fixture.Counts() == binding_counts,
                      "binding answer after two transients changed writer state");
              return ClientReply(binding);
            }
            fixture.Finalize(state);
            const auto acknowledged = fixture.Report(outcome);
            Ack(acknowledged, true);
            return ClientReply(acknowledged);
          },
          [] { return false; }, [] { return false; });
      Require(finished == worker::Finished::kAcknowledged && attempts == 4,
              "recorded terminal report did not retry through the binding after two transients");
      Require(
          fixture.Records(core::EventType::kWorkerCompleted) ==
                  (outcome == "completed" ? 1U : 0U) &&
              fixture.Records(core::EventType::kWorkerFailed) == (outcome == "failed" ? 1U : 0U),
          "recorded terminal transient added a second Worker fact");
    }
  }
}

void TerminalTransients(std::string_view outcome) {
  enum class First {
    kHeaderTimeout,
    kBodyTimeout,
    kUnavailable,
    kInternal,
    kLostResponse,
    kPostReadFailed
  };
  enum class Next { kRequestTimeout, kBusy, kUnknown408 };
  for (const auto& [first, second] : {std::pair{First::kHeaderTimeout, Next::kUnknown408},
                                      {First::kBodyTimeout, Next::kUnknown408},
                                      {First::kUnavailable, Next::kRequestTimeout},
                                      {First::kUnavailable, Next::kBusy},
                                      {First::kInternal, Next::kRequestTimeout},
                                      {First::kInternal, Next::kBusy},
                                      {First::kLostResponse, Next::kRequestTimeout},
                                      {First::kLostResponse, Next::kBusy},
                                      {First::kPostReadFailed, Next::kUnknown408}}) {
    proc::Directory directory;
    proc::Directory replay;
    Fixture fixture(directory.path());
    fixture.Prepare();
    const auto terminal =
        worker::Report{retired::Job(1).value, retired::Worker(1).value, std::string(outcome)};
    const auto terminal_kind =
        outcome == "failed" ? core::EventType::kWorkerFailed : core::EventType::kWorkerCompleted;
    unsigned n = 0;
    const auto finished = worker::Run(
        terminal, true,
        [&](const worker::Report& report) {
          if (report.outcome.empty()) {
            const auto response = fixture.Report();
            Running(response);
            return ClientReply(response);
          }
          Require(report == terminal, "terminal retry changed identity or outcome");
          ++n;
          const auto records = fixture.Records(terminal_kind);
          if (n == 1) {
            switch (first) {
              case First::kHeaderTimeout:
              case First::kBodyTimeout: {
                const auto response =
                    ReceiveTimeout(fixture, first == First::kBodyTimeout, outcome);
                Error(response, 408, "request", "request_timeout");
                Require(fixture.Records(terminal_kind) == records,
                        "partial terminal report reached Journal");
                return ClientReply(response);
              }
              case First::kUnavailable:
                return worker::Reply{503, R"({"error":{"code":"unknown"}})"};
              case First::kInternal:
                return worker::Reply{500, R"({"error":{"code":"unknown"}})"};
              case First::kLostResponse:
                Ack(fixture.Report(outcome), false);
                return worker::Reply{};
              case First::kPostReadFailed: {
                fixture.worker_hooks.Arm(k_after_report, false);
                Pending failed(fixture.worker_hooks, [&] { return fixture.Report(outcome); });
                At(fixture.worker_hooks, k_after_report);
                fixture.worker_hooks.Release(k_after_report);
                const auto reply = failed.Take();
                Error(reply, 500, "service", "internal");
                Require(fixture.Records(terminal_kind) == 1,
                        "post-commit read failure lost record");
                DurablePrefix(fixture, replay.path());
                return ClientReply(reply);
              }
            }
          }
          if (n == 2 || n == 4) {
            if (second == Next::kRequestTimeout || n == 4) {
              // Delayed receive interrupts a retry (after a lost answer or after a 202).
              const auto response = ReceiveTimeout(fixture, n == 2, outcome);
              Error(response, 408, "request", "request_timeout");
              Require(fixture.Records(terminal_kind) == records,
                      "retry timeout caused another record");
              return ClientReply(response);
            }
            if (second == Next::kBusy) return worker::Reply{503, R"({"error":{"code":"busy"}})"};
            return worker::Reply{408, R"({"error":{"code":"unknown"}})"};
          }
          if (n == 3 || n == 6) {
            const auto response = fixture.Report(outcome);
            Ack(response, false);
            if (n == 6) fixture.Finalize(outcome == "failed" ? "failed" : "succeeded");
            return ClientReply(response);
          }
          if (n == 5) return worker::Reply{503, R"({"error":{"code":"busy"}})"};
          const auto response = fixture.Report(outcome);
          Ack(response, true);
          return ClientReply(response);
        },
        [] { return false; }, [] { return false; });
    Require(
        n == 7 && finished == worker::Finished::kAcknowledged &&
            fixture.Records(terminal_kind) == 1,
        "transient terminal retry did not end at acknowledgment with exactly one Worker record");
    if (first == First::kPostReadFailed) {
      const auto port = fixture.worker_port;
      fixture.Stop();
      Fixture restored(replay.path(), {.port = port});
      NoWriterChange(restored, [&] { Ack(restored.Report(outcome), false); });
    }
  }
}

void OutcomeRecordedThenAcknowledged() {
  ClientRetries();
  for (const auto outcome : {"completed", "failed"}) {
    proc::Directory dir;
    proc::Directory before_terminal;
    proc::Directory after_terminal;
    Fixture fixture(dir.path());
    fixture.Prepare();
    Running(fixture.Report());
    Ack(fixture.Report(outcome), false);
    NoWriterChange(fixture, [&] {
      Ack(fixture.Report(outcome), false);
      Ack(fixture.Report(outcome), false);
    });
    const auto state = std::string_view(outcome) == "failed" ? "failed" : "succeeded";
    retired::Plan plan;
    plan.Running(1)
        .Add(retired::WorkerFact(1, state == std::string_view("failed") ? 2 : 1,
                                 state == std::string_view("failed")))
        .Finalize(1, state);
    fixture.Apply(plan, 6, 9);
    DurablePrefix(fixture, before_terminal.path());
    const auto initial = fixture.writer->ack_authorization_count();
    {
      retired::Hold held(*fixture.writer, internal::WriterPhase::kAfterApply);
      const auto terminal = SubmitHeld(fixture, retired::Terminal(1, state), held);
      Require(core::IsTerminalState(fixture.Snapshot().state) &&
                  fixture.writer->ack_authorization_count() == initial,
              "fixture did not stop between terminal install and ACK effect");
      NoWriterChange(fixture, [&] { Ack(fixture.Report(outcome), false); });
      DurablePrefix(fixture, after_terminal.path());
      held.Release();
      Completed(fixture, terminal);
    }
    Ack(fixture.Report(outcome), true);
    const auto port = fixture.worker_port;
    fixture.Stop();
    for (const bool committed : {false, true}) {
      Fixture restored(committed ? after_terminal.path() : before_terminal.path(), {.port = port});
      Require(restored.writer->ack_authorization_count() == 0,
              "replay dispatched a post-sync acknowledgment effect");
      NoWriterChange(restored, [&] { Ack(restored.Report(outcome), committed); });
    }
    TerminalTransients(outcome);
  }
  for (const auto outcome : {"completed", "failed"}) {
    SuccessiveLive202(outcome);
    RecordedBeforeTransient(outcome);
    RecordedThenInterim(outcome);
  }
  for (const bool latch : {false, true}) {
    proc::Directory dir;
    Fixture fixture(dir.path());
    fixture.Prepare();
    Running(fixture.Report());
    fixture.worker_hooks.Arm(k_after_report);
    Pending report(fixture.worker_hooks, [&] { return fixture.Report("completed"); });
    At(fixture.worker_hooks, k_after_report);
    fixture.Commit(retired::Exit(1));
    fixture.Finalize();
    if (latch) {
      fixture.NextCommit(core::LogicalCommitResult::kDefiniteFailure);
      Completed(fixture, retired::Submit(*fixture.writer, retired::Create(2)),
                internal::Completion::Code::kServiceFailed);
    }
    fixture.worker_hooks.Release(k_after_report);
    Error(report.Take(), 409, "worker", "process_exited");
    Require(fixture.Records(core::EventType::kWorkerCompleted) == 1 &&
                fixture.Snapshot().state == core::JobState::kSucceeded &&
                fixture.writer->failed() == latch,
            "exit or later latch replaced a report's successfully committed effect on outcome");
  }
}

#endif
