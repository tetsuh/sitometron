#ifndef SITOMETRON_TEST_WORKER_V1_CONCURRENCY_CHECKS_HPP_
#define SITOMETRON_TEST_WORKER_V1_CONCURRENCY_CHECKS_HPP_

void JobNotResident() {
  {
    proc::Directory dir;
    Fixture fixture(dir.path(), {.capacity = 1});
    const auto absent = [&] {
      NoWriterChange(fixture, [&] {
        for (const auto report : {"", "completed", "failed"})
          Error(fixture.Report(report), 404, "job", "job_not_found");
      });
    };
    absent();
    fixture.Prepare();
    Running(fixture.Report());
    fixture.Close();
    Error(fixture.Report("completed"), 409, "worker", "process_exited");
    fixture.Commit(retired::Create(2));
    absent();
  }
  for (const auto mode : {"claim", "commit_after_refusal", "retired", "latch_after_retirement"}) {
    proc::Directory dir;
    Fixture fixture(dir.path(), {.capacity = 1});
    fixture.Prepare();
    Running(fixture.Report());
    fixture.worker_hooks.Arm(k_after_snapshot);
    const bool commit_after = std::string_view(mode) == "commit_after_refusal";
    const bool busy = commit_after || std::string_view(mode) == "claim";
    const bool latch = std::string_view(mode) == "latch_after_retirement";
    if (commit_after) fixture.worker_hooks.Arm(k_lease_refused);
    Pending report(fixture.worker_hooks, [&] { return fixture.Report("failed"); });
    At(fixture.worker_hooks, k_after_snapshot);
    fixture.Close();
    retired::Hold claimed(*fixture.writer, internal::WriterPhase::kVictimClaimed);
    const auto create = SubmitHeld(fixture, retired::Create(2), claimed);
    if (!busy) {
      claimed.Release();
      Completed(fixture, create);
      if (latch) {
        fixture.NextCommit(core::LogicalCommitResult::kDefiniteFailure);
        Completed(fixture, retired::Submit(*fixture.writer, retired::Cancel(2)),
                  internal::Completion::Code::kServiceFailed);
      }
    }
    auto before = fixture.Counts();
    fixture.worker_hooks.Release(k_after_snapshot);
    if (commit_after) {
      At(fixture.worker_hooks, k_lease_refused);
      claimed.Release();
      Completed(fixture, create);
      before = fixture.Counts();
      fixture.worker_hooks.Release(k_lease_refused);
    }
    const auto answer = report.Take();
    if (busy)
      Error(answer, 503, "service", "busy");
    else if (latch)
      Error(answer, 503, "service", "service_failed");
    else
      Error(answer, 404, "job", "job_not_found");
    Require(fixture.Counts() == before && fixture.writer->failed() == latch,
            "lease refusal was not decided in one admission observation");
    if (busy && !commit_after) {
      claimed.Release();
      Completed(fixture, create);
    }
  }
  for (const auto mode : {"reducer_absent", "normal_full", "disposed"}) {
    proc::Directory dir;
    const bool full = std::string_view(mode) == "normal_full";
    const bool disposed = std::string_view(mode) == "disposed";
    Fixture fixture(dir.path(), {.capacity = 1, .normal_capacity = full ? 1U : 4U});
    fixture.Prepare();
    Error(fixture.Report("completed"), 409, "worker", "running_not_reported");
    fixture.worker_hooks.Arm(k_after_snapshot);
    std::unique_ptr<retired::Hold> other;
    Pending running(
        fixture.worker_hooks, [&] { return fixture.Report(); },
        [&] {
          if (other) other->Release();
        });
    At(fixture.worker_hooks, k_after_snapshot);
    fixture.Close();
    fixture.Commit(retired::Create(2));
    internal::IngressResult blocker;
    if (full || disposed) {
      if (disposed) fixture.NextCommit(core::LogicalCommitResult::kDefiniteFailure);
      other =
          std::make_unique<retired::Hold>(*fixture.writer, internal::WriterPhase::kBeforeCommit);
      blocker = SubmitHeld(fixture, retired::Cancel(2), *other);
    }
    const auto before = fixture.Counts();
    const auto attempts = fixture.writer->admission_attempt_count();
    fixture.worker_hooks.Release(k_after_snapshot);
    if (disposed) {
      Require(fixture.writer->WaitForAdmissionAttempts(attempts + 1) &&
                  fixture.writer->CopyIngressSequences().back() > blocker.ingress_sequence,
              "racing running request was not admitted behind the failing turn");
      other->Release();
      Completed(fixture, blocker, internal::Completion::Code::kServiceFailed);
    }
    const auto answer = running.Take();
    if (full)
      Error(answer, 503, "service", "busy");
    else if (disposed)
      Error(answer, 503, "service", "service_failed");
    else
      Error(answer, 404, "job", "job_not_found");
    Require(fixture.Counts()[0] == before[0] + (full ? 0U : 1U) &&
                fixture.Counts()[2] == before[2] && fixture.writer->failed() == disposed,
            "absent-running race changed record, latch or ingress disposition");
    if (full) {
      other->Release();
      Completed(fixture, blocker);
    }
  }
}

void OneRefusedSubmission(Fixture& fixture, const std::array<std::size_t, 4>& before,
                          bool failed_before) {
  auto expected = before;
  ++expected[3];  // Attempted, but no ingress sequence, writer turn or Journal record.
  Require(fixture.Counts() == expected && fixture.writer->failed() == failed_before,
          "expected one refused submission with no writer, Journal or latch change");
}

void NotReadyAndBusy() {
  {
    proc::Directory dir;
    Fixture fixture(dir.path());
    fixture.Prepare(true, false);
    const auto port = fixture.worker_port;
    fixture.Stop();
    Fixture restored(dir.path(), {.port = port});
    Require(restored.Snapshot().state == core::JobState::kPreparing &&
                restored.writer->unresolved().size() == 1,
            "observed preparing replay did not remain unresolved");
    const auto before = restored.Counts();
    Error(restored.Report(), 503, "service", "not_ready");
    OneRefusedSubmission(restored, before, false);
  }
  {
    proc::Directory dir;
    constexpr auto max_sequence = std::numeric_limits<std::uint64_t>::max();
    Fixture fixture(dir.path(), {.initial_ingress_sequence = max_sequence - 3U});
    fixture.Prepare();
    Require(fixture.Snapshot().state == core::JobState::kPreparing,
            "fail-closed setup did not remain preparing");
    const auto before = fixture.Counts();
    Error(fixture.Report(), 503, "service", "service_failed");
    OneRefusedSubmission(fixture, before, true);
  }
  {
    proc::Directory dir;
    Fixture fixture(dir.path());
    fixture.Prepare();
    Require(fixture.writer->LatchReadinessFailure() && fixture.writer->failed(),
            "service failure latch was not set before the running report");
    const auto before = fixture.Counts();
    Error(fixture.Report(), 503, "service", "service_failed");
    Require(fixture.Counts() == before,
            "already-latched running report changed ingress, writer or Journal state");
  }
  {
    proc::Directory dir;
    Fixture fixture(dir.path());
    fixture.Prepare();
    Error(fixture.Report("completed"), 409, "worker", "running_not_reported");
    Completed(fixture, fixture.writer->SubmitShutdown());
    const auto before = fixture.Counts();
    const auto failed = fixture.writer->failed();
    Error(fixture.Report(), 503, "service", "not_ready");
    OneRefusedSubmission(fixture, before, failed);
    NoWriterChange(fixture,
                   [&] { Error(fixture.Report("completed", 2, 2), 404, "job", "job_not_found"); });
  }
  for (const bool binding : {false, true}) {
    proc::Directory dir;
    Fixture fixture(dir.path());
    fixture.Prepare();
    Running(fixture.Report());
    if (binding) Ack(fixture.Report("completed"), false);
    const auto port = fixture.worker_port;
    fixture.Stop();
    Fixture restored(dir.path(), {.port = port});
    Require(!restored.writer->ready() && restored.writer->unresolved().size() == 1,
            "unresolved restart did not close admission");
    const auto before = restored.Counts();
    if (binding) {
      Ack(restored.Report("completed"), false);
      Ack(restored.Report("completed"), false);
    } else {
      Running(restored.Report());
      Error(restored.Report("completed"), 503, "service", "not_ready");
    }
    Require(restored.Counts() == before && restored.writer->ack_authorization_count() == 0,
            "unresolved replay let a report drive a Job or dispatch an ACK");
  }
  {
    proc::Directory dir;
    proc::Directory checkpoint;
    Fixture fixture(dir.path());
    fixture.Prepare();
    Running(fixture.Report());
    Ack(fixture.Report("completed"), false);
    fixture.Finalize();
    const auto port = fixture.worker_port;
    {
      retired::Hold committing(*fixture.writer, internal::WriterPhase::kAfterCommit);
      const auto exit = SubmitHeld(fixture, retired::Exit(1), committing);
      Require(!fixture.Snapshot().process_exit_confirmed, "exit snapshot installed before barrier");
      Ack(fixture.Report("completed"), true);
      DurablePrefix(fixture, checkpoint.path());
      committing.Release();
      Completed(fixture, exit);
    }
    fixture.Stop();
    Fixture restored(checkpoint.path(), {.port = port});
    NoWriterChange(restored,
                   [&] { Error(restored.Report("completed"), 409, "worker", "process_exited"); });
  }
  {
    proc::Directory dir;
    Fixture fixture(dir.path(), {.normal_capacity = 1});
    fixture.Prepare();
    Error(fixture.Report("completed"), 409, "worker", "running_not_reported");
    retired::Hold occupying(*fixture.writer, internal::WriterPhase::kBeforeDequeue);
    const auto fill = SubmitHeld(fixture, retired::Create(2), occupying);
    const auto before = fixture.Counts();
    const auto failed = fixture.writer->failed();
    Error(fixture.Report(), 503, "service", "busy");
    OneRefusedSubmission(fixture, before, failed);
    occupying.Release();
    Completed(fixture, fill);
  }
  for (const auto failure :
       {core::LogicalCommitResult::kDefiniteFailure, core::LogicalCommitResult::kOutcomeUnknown}) {
    proc::Directory dir;
    Fixture fixture(dir.path());
    fixture.Prepare();
    Running(fixture.Report());
    fixture.NextCommit(failure);
    const auto record_count = fixture.Counts()[2];
    Error(fixture.Report("completed"), 503, "service", "service_failed");
    const auto before = fixture.Counts();
    Require(before[2] == record_count +
                             (failure == core::LogicalCommitResult::kOutcomeUnknown ? 1 : 0) &&
                !fixture.Snapshot().pending_worker_event_ack && fixture.writer->failed(),
            "failed writer installed an unconfirmed record or lost the unknown durable record");
    Error(fixture.Report("completed"), 503, "service", "service_failed");
    Require(fixture.Counts() == before, "post-latch report entered the writer");
    if (failure == core::LogicalCommitResult::kOutcomeUnknown) {
      const auto port = fixture.worker_port;
      fixture.Stop();
      Fixture restored(dir.path(), {.port = port});
      NoWriterChange(restored, [&] { Ack(restored.Report("completed"), false); });
    }
  }
  for (const bool terminal : {false, true}) {
    proc::Directory dir;
    Fixture fixture(dir.path());
    fixture.Prepare();
    if (terminal)
      Running(fixture.Report());
    else
      Error(fixture.Report("completed"), 409, "worker", "running_not_reported");
    const auto phase = internal::WriterPhase::kAfterDequeueAuthorized;
    Require(fixture.writer->ArmBarrier(phase), "could not arm in-flight report barrier");
    const auto existing = fixture.writer->CopyIngressSequences().back();
    const auto attempts = fixture.writer->admission_attempt_count();
    auto seq = existing + 1;
    Pending report(
        fixture.worker_hooks, [&] { return fixture.Report(terminal ? "completed" : ""); },
        [&] { (void)fixture.writer->Release(seq, phase); });
    Require(fixture.writer->WaitForAdmissionAttempts(attempts + 1) &&
                fixture.writer->WaitUntil(seq, phase),
            "report did not reach its authorized writer turn");
    Require(fixture.writer->LatchReadinessFailure(), "could not latch independent failure");
    (void)fixture.writer->Release(seq, phase);
    if (terminal)
      Ack(report.Take(), false);
    else
      Running(report.Take());
    Require(fixture.writer->failed() &&
                fixture.Records(terminal ? core::EventType::kWorkerCompleted
                                         : core::EventType::kWorkerRunning) == 1,
            "already dequeued turn was replaced by the latch");
  }
}

class BlockingRest final : public http::Backend {
 public:
  explicit BlockingRest(http::Backend& real) : real_(real) {}
  http::Readiness GetReadiness() override { return real_.GetReadiness(); }
  http::JobResult CreateJob(const std::string& app) override {
    (void)Hooks::Visit(&hooks, "before_rest_submission");
    return real_.CreateJob(app);
  }
  std::optional<http::JobResource> GetJob(const std::string& id) override {
    return real_.GetJob(id);
  }
  std::vector<http::JobResource> ListJobs() override { return real_.ListJobs(); }
  http::JobResult CancelJob(const std::string& id, const std::string& principal) override {
    return real_.CancelJob(id, principal);
  }
  Hooks hooks;

 private:
  http::Backend& real_;
};

void ListenerHasItsOwnThread() {
  proc::Directory dir;
  Fixture fixture(dir.path());
  fixture.Prepare(true, false, 3);
  fixture.Prepare(true, false, 4);
  Running(fixture.Report({}, 3, 3));
  Running(fixture.Report({}, 4, 4));
  BlockingRest backend(*fixture.rest);
  http::Options options;
  options.listen_port = 0;
  http::Server rest(options, backend);
  std::string error;
  Require(rest.Start(error), "External REST listener could not start");
  const auto create_request = Request("POST", "/v1/jobs", R"({"application_id":"app"})");
  backend.hooks.Arm("before_rest_submission");
  {
    Pending external(backend.hooks, [&] { return Wire(Local(rest.port()), create_request); });
    At(backend.hooks, "before_rest_submission");
    NoWriterChange(fixture, [&] { Running(fixture.Report({}, 3, 3)); });
    Ack(fixture.Report("completed", 3, 3), false);
    backend.hooks.Release("before_rest_submission");
    Status(external.Take(), 202, "External REST after its handler resumes");
  }
  {
    const auto phase = internal::WriterPhase::kBeforeCommit;
    Require(fixture.writer->ArmBarrier(phase), "could not arm creation writer hold");
    const auto seq = fixture.writer->CopyIngressSequences().back() + 1;
    const auto before_rest = fixture.writer->await_attempt_count();
    Pending external(
        backend.hooks, [&] { return Wire(Local(rest.port()), create_request); },
        [&] { (void)fixture.writer->Release(seq, phase); });
    Require(fixture.writer->WaitUntil(seq, phase), "creation never reached precommit phase");
    Require(fixture.writer->WaitForAwaitAttempts(before_rest + 1),
            "External REST did not wait for the held creation");
    const auto n = fixture.writer->await_attempt_count();
    const auto completed = fixture.writer->completion_count();
    Pending worker_request(
        fixture.worker_hooks, [&] { return fixture.Report("completed", 4, 4); },
        [&] { (void)fixture.writer->Release(seq, phase); });
    Require(fixture.writer->WaitForAwaitAttempts(n + 1) &&
                fixture.writer->completion_count() == completed &&
                fixture.writer->CopyIngressSequences().back() == seq + 1,
            "Worker report did not wait for its admitted turn behind create in the shared writer");
    (void)fixture.writer->Release(seq, phase);
    Status(external.Take(), 202, "External REST after held creation commits");
    Ack(worker_request.Take(), false);
  }
}

void ErrorEnvelopeAndCodes() {
  proc::Directory dir;
  Fixture fixture(dir.path());
  fixture.Prepare(false);
  const auto expect = [&](std::string_view outcome, int status, std::string_view domain,
                          std::string_view code, unsigned job = 1, unsigned worker_number = 1) {
    auto reply = fixture.Report(outcome, job, worker_number);
    Error(reply, status, domain, code);
    NoLeak(reply);
  };
  expect("completed", 503, "worker", "launch_not_observed");
  expect("failed", 404, "job", "job_not_found", 2, 2);
  expect("failed", 409, "worker", "worker_mismatch", 1, 2);
  fixture.Observe();
  expect("completed", 409, "worker", "running_not_reported");
  RequestVectors(fixture);
  EmptyWorkerJobIds(fixture);
  constexpr auto expect_header = "Expect: 100-continue\r\n";
  for (const auto route : {"running", "outcome"}) {
    const auto valid = Body(route == std::string_view("outcome") ? "completed" : "");
    const auto refuse = [&](std::string request, int status, std::string_view code) {
      const auto response = WithContinue(Local(fixture.worker_port), request, false);
      Error(response, status, "request", code);
      NoLeak(response);
    };
    refuse(Request("POST", "/worker/v1/no-route", valid, "application/json", expect_header), 404,
           "route_not_found");
    refuse(Request("GET", Path(route), valid, "application/json", expect_header), 405,
           "method_not_allowed");
    refuse(Request("POST", Path(route), valid, "text/plain", expect_header), 415,
           "unsupported_media_type");
    refuse(Request("POST", Path(route), {}, {},
                   "Content-Type: application/json\r\nContent-Length: 999999\r\nExpect: "
                   "100-continue\r\n"),
           413, "payload_too_large");
    const auto non_head = fixture.Exchange(Request("GET", Path(route)));
    Error(non_head, 405, "request", "method_not_allowed");
    NoLeak(non_head);
    const auto head = fixture.Exchange(Request("HEAD", Path(route)));
    HeadMatches(head, non_head);
  }
  Running(fixture.Report());
  {
    fixture.worker_hooks.Arm(k_after_snapshot);
    Pending overlap(fixture.worker_hooks, [&] { return fixture.Report("completed"); });
    At(fixture.worker_hooks, k_after_snapshot);
    fixture.Commit(retired::WorkerFact(1, 2, true));
    const auto counts = fixture.Counts();
    const auto failed = fixture.writer->failed();
    fixture.worker_hooks.Release(k_after_snapshot);
    auto reply = overlap.Take();
    Error(reply, 409, "worker", "report_conflict");
    NoLeak(reply);
    OneRefusedSubmission(fixture, counts, failed);
  }
  NoWriterChange(fixture, [&] { expect("completed", 409, "worker", "report_conflict"); });
  expect("", 409, "job", "event_not_allowed_in_state");
  fixture.Commit(retired::Exit(1));
  expect("completed", 409, "worker", "process_exited");
  {
    proc::Directory service_dir;
    Fixture service(service_dir.path(), {.normal_capacity = 1});
    service.Prepare();
    retired::Hold hold(*service.writer, internal::WriterPhase::kBeforeDequeue);
    const auto busy = SubmitHeld(service, retired::Create(2), hold);
    const auto full = service.Report();
    Error(full, 503, "service", "busy");
    NoLeak(full);
    hold.Release();
    Completed(service, busy);
    Completed(service, service.writer->SubmitShutdown());
    auto closed = service.Report();
    Error(closed, 503, "service", "not_ready");
    NoLeak(closed);
  }
  {
    proc::Directory service_dir;
    Fixture service(service_dir.path());
    service.Prepare();
    Running(service.Report());
    service.worker_hooks.Arm(k_after_report, false);
    Pending pending(service.worker_hooks, [&] { return service.Report("completed"); });
    At(service.worker_hooks, k_after_report);
    service.worker_hooks.Release(k_after_report);
    auto failed = pending.Take();
    Error(failed, 500, "service", "internal");
    NoLeak(failed);
    service.Prepare(true, false, 2);
    service.NextCommit(core::LogicalCommitResult::kDefiniteFailure);
    auto failed_writer = service.Report("failed", 2, 2);
    Error(failed_writer, 503, "service", "service_failed");
    NoLeak(failed_writer);
  }
}

#endif
