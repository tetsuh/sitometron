#ifndef SITOMETRON_TEST_WORKER_V1_LIFECYCLE_CHECKS_HPP_
#define SITOMETRON_TEST_WORKER_V1_LIFECYCLE_CHECKS_HPP_

constexpr auto k_after_snapshot = "after_initial_snapshot";
constexpr auto k_before_snapshot = "before_initial_snapshot";
constexpr auto k_after_lease = "after_worker_lease";
constexpr auto k_lease_refused = "after_worker_lease_refused";
constexpr auto k_before_return = "before_worker_lease_return";
constexpr auto k_running_completed = "after_running_completion";
constexpr auto k_after_report = "before_post_report_snapshot";

void At(Hooks& hooks, std::string_view point) {
  Require(hooks.Wait(point), "request returned before barrier " + std::string(point));
}

void NoWriterChange(Fixture& fixture, const std::function<void()>& operation) {
  const auto counts = fixture.Counts();
  operation();
  Require(fixture.Counts() == counts && !fixture.writer->failed(),
          "snapshot- or request-only answer changed ingress, writer, Journal or latch");
}

internal::IngressResult SubmitHeld(Fixture& fixture, const retired::Input& input,
                                   retired::Hold& hold) {
  const auto issued = retired::Submit(*fixture.writer, input);
  Require(hold.Wait(issued), "writer did not enter its held phase");
  return issued;
}

void Completed(Fixture& fixture, const internal::IngressResult& submission,
               internal::Completion::Code expected = internal::Completion::Code::kSuccess) {
  const auto completion = fixture.writer->AwaitCompletion(submission.ingress_sequence);
  Require(submission.code == internal::IngressCode::kAdmitted && completion &&
              completion->code == expected,
          "unexpected fixture writer completion");
}

void DurablePrefix(Fixture& source, const std::filesystem::path& destination) {
  journal::SegmentJournal copy(journal::SystemFileSystem());
  const auto opened = copy.Open(Text(destination));
  Require(opened.ok, "durable checkpoint destination did not open");
  for (const auto& event : source.RecordList())
    Require(copy.Commit(event) == core::LogicalCommitResult::kCommitted,
            "could not materialize exact durable checkpoint");
}

void FirstReportsWait(Fixture& fixture) {
  NoWriterChange(fixture, [&] {
    for (const auto report : {"", "completed", "failed"})
      Error(fixture.Report(report), 503, "worker", "launch_not_observed");
  });
}

void RunningAfterLaunchObserved() {
  {
    proc::Directory dir;
    Fixture fixture(dir.path());
    fixture.Prepare(false);
    FirstReportsWait(fixture);
    std::vector<worker::Report> sent;
    const auto finished = worker::Run(
        {retired::Job(1).value, retired::Worker(1).value, "completed"}, true,
        [&](const worker::Report& report) {
          sent.push_back(report);
          if (sent.size() == 2) fixture.Observe();
          const auto response = fixture.Report(report.outcome);
          if (sent.size() == 1)
            Error(response, 503, "worker", "launch_not_observed");
          else if (sent.size() == 2) {
            Running(response);
            Require(fixture.Snapshot().state == core::JobState::kRunning,
                    "accepted repeated running did not enter running");
          } else if (sent.size() == 3) {
            Ack(response, false);
            fixture.Finalize();
          } else {
            Ack(response, true);
          }
          return worker::Reply{static_cast<unsigned>(response.status), response.body};
        },
        [] { return false; }, [] { return false; });
    Require(finished == worker::Finished::kAcknowledged && sent.size() == 4 && sent[0] == sent[1] &&
                sent[2] == sent[3],
            "Worker did not retry the identical reports");
  }
  {
    proc::Directory dir;
    Fixture fixture(dir.path());
    fixture.Prepare(false);
    fixture.Commit(retired::Cancel(1));
    retired::Plan plan;
    plan.Running(1);
    Require(retired::Rejected(*fixture.writer, retired::Submit(*fixture.writer, plan.inputs.at(3)),
                              core::RejectionReason::kEventNotAllowedInState),
            "unobserved launch was not rejected after cancel");
    FirstReportsWait(fixture);
    fixture.Commit(retired::Exit(1));
    NoWriterChange(fixture, [&] {
      for (const auto report : {"", "completed", "failed"})
        Error(fixture.Report(report), 409, "worker", "process_exited");
    });
  }
  {
    proc::Directory dir;
    Fixture fixture(dir.path());
    fixture.Prepare(true, true);
    Require(fixture.Snapshot().process_exit_confirmed &&
                fixture.Records(core::EventType::kProcessExitConfirmed) == 0,
            "accepted failed launch did not confirm exit by itself");
    NoWriterChange(fixture, [&] {
      for (const auto report : {"", "completed", "failed"})
        Error(fixture.Report(report), 409, "worker", "process_exited");
    });
  }
  for (const auto outcome : {"completed", "failed"}) {
    proc::Directory dir;
    Fixture fixture(dir.path());
    fixture.Prepare();
    fixture.Commit(retired::Cancel(1));
    const auto reject_running = [&] {
      const auto count = fixture.Records(core::EventType::kWorkerRunning);
      const auto turns = fixture.writer->writer_turn_count();
      Error(fixture.Report(), 409, "job", "event_not_allowed_in_state");
      Require(fixture.Records(core::EventType::kWorkerRunning) == count &&
                  fixture.writer->writer_turn_count() == turns + 1,
              "illegal running must be a reducer rejection, not another record or precheck");
    };
    reject_running();  // stopping
    Ack(fixture.Report(outcome), false);
    reject_running();  // finalizing
    fixture.Finalize("cancelled");
    reject_running();  // terminal with unconfirmed exit
  }
  {
    proc::Directory dir;
    Fixture fixture(dir.path());
    fixture.Prepare();
    fixture.worker_hooks.Arm(k_running_completed);
    Pending reporting(fixture.worker_hooks, [&] { return fixture.Report(); });
    At(fixture.worker_hooks, k_running_completed);
    fixture.Commit(retired::Cancel(1));
    fixture.worker_hooks.Release(k_running_completed);
    Running(reporting.Take());
    Require(fixture.Snapshot().state == core::JobState::kStopping,
            "the committed running response must survive an overtaking cancel");
  }
  for (const bool body : {false, true}) {
    for (const bool drop : {false, true}) {
      proc::Directory dir;
      Fixture fixture(dir.path());
      fixture.Prepare();
      const auto counts = fixture.Counts();
      const worker::Report running{retired::Job(1).value, retired::Worker(1).value, {}};
      auto attempts = 0;
      const auto expected_attempts = drop ? 3 : 2;
      const auto finished = worker::Run(
          {running.job, running.worker, "completed"}, true,
          [&](const worker::Report& report) {
            Require(report == running, "running retry mutated identity or moved to terminal early");
            ++attempts;
            if (drop && attempts == 1) {
              // Discard the committed answer without delivering any bytes to the test Worker.
              Running(fixture.Report());
              return worker::Reply{};
            }
            if (attempts < expected_attempts) {
              const auto before = fixture.Counts();
              const auto timeout = ReceiveTimeout(fixture, body);
              Error(timeout, 408, "request", "request_timeout");
              Require(fixture.Counts() == before, "incomplete running report reached ingress");
              return worker::Reply{408, timeout.body};
            }
            const auto reply = fixture.Report();
            Running(reply);
            return worker::Reply{204, {}};
          },
          [&] { return attempts == expected_attempts; }, [] { return false; });
      Require(finished == worker::Finished::kCooperativeStop && attempts == expected_attempts,
              "lost running answer or 408 ended its repetition");
      Require(fixture.Records(core::EventType::kWorkerRunning) == 1 &&
                  fixture.Counts()[0] == counts[0] + 1,
              "retried running report added a second input or record");
      Completed(fixture, fixture.writer->SubmitShutdown());
      NoWriterChange(fixture, [&] { Running(fixture.Report()); });
    }
  }
  {
    proc::Directory dir;
    Fixture fixture(dir.path());
    fixture.Prepare();
    NoWriterChange(fixture, [&] {
      Error(fixture.Report("completed"), 409, "worker", "running_not_reported");
    });
    Running(fixture.Report());
    Ack(fixture.Report("completed"), false);
  }
  {
    proc::Directory dir;
    Fixture fixture(dir.path());
    fixture.Prepare(false);
    std::vector<std::string> attempts;
    const auto finished = worker::Run(
        {retired::Job(1).value, retired::Worker(1).value, "failed"}, true,
        [&](const worker::Report& report) {
          attempts.push_back(report.outcome);
          const auto reply = fixture.Report(report.outcome);
          if (attempts.size() == 1) {
            Error(reply, 503, "worker", "launch_not_observed");
            fixture.Observe();
          } else if (attempts.size() == 2) {
            Ack(reply, false);
            fixture.Finalize("failed");
          } else {
            Ack(reply, true);
          }
          return worker::Reply{static_cast<unsigned>(reply.status), reply.body};
        },
        [] { return false; }, [] { return true; });
    Require(finished == worker::Finished::kAcknowledged &&
                attempts == std::vector<std::string>{"", "failed", "failed"} &&
                fixture.Records(core::EventType::kWorkerRunning) == 0,
            "Worker could not abandon running and retry failed as its only terminal report");
  }
}

std::uint16_t ReserveFixedReplayPort(Tcp::acceptor& reservation, std::uint16_t old_port) {
  reservation.open(Tcp::v4());
  reservation.set_option(Tcp::acceptor::reuse_address(true));
  // Test an explicitly selected nonzero port, not whether port 0 happens to change on restart.
  for (std::uint16_t candidate = 22000; candidate < 22100; ++candidate) {
    if (candidate == old_port) continue;
    boost::system::error_code error;
    if (!reservation.bind(Local(candidate), error)) return candidate;
  }
  throw std::runtime_error("no explicit Worker replay test port could be reserved");
}

void RepetitionAnsweredFromBinding() {
  for (const bool failed : {false, true}) {
    proc::Directory live_dir;
    proc::Directory other_dir;
    proc::Directory fixed_dir;
    proc::Directory off_dir;
    Fixture fixture(live_dir.path());
    fixture.Prepare();
    Running(fixture.Report());
    const auto outcome = failed ? "failed" : "completed";
    Ack(fixture.Report(outcome), false);
    NoWriterChange(fixture, [&] { Ack(fixture.Report(outcome), false); });
    const auto events = fixture.RecordList();
    const auto& event = events.back();
    Require(
        event.event_type ==
                (failed ? core::EventType::kWorkerFailed : core::EventType::kWorkerCompleted) &&
            std::get<core::WorkerEventPayload>(event.payload).event_sequence == (failed ? 2U : 1U),
        "terminal event sequence did not encode the outcome");
    fixture.Finalize(failed ? "failed" : "succeeded");
    NoWriterChange(fixture, [&] {
      Ack(fixture.Report(outcome), true);
      Ack(fixture.Report(outcome), true);
    });
    const auto port = fixture.worker_port;
    DurablePrefix(fixture, other_dir.path());
    DurablePrefix(fixture, fixed_dir.path());
    DurablePrefix(fixture, off_dir.path());
    fixture.NextCommit(core::LogicalCommitResult::kDefiniteFailure);
    Completed(fixture, retired::Submit(*fixture.writer, retired::Create(2)),
              internal::Completion::Code::kServiceFailed);
    const auto counts = fixture.Counts();
    Ack(fixture.Report(outcome), true);
    Require(fixture.Counts() == counts && fixture.writer->failed(),
            "latched service disturbed authorized read");
    {
      // Bind the replacement directly to port 0 while the original still owns its port.
      Fixture moved(other_dir.path());
      const auto changed = moved.worker_port;
      worker::asio::io_context context;
      Tcp::acceptor reservation(context);
      const auto fixed = ReserveFixedReplayPort(reservation, port);
      // Both sockets are bind-only and address-reusable during the controlled handoff.
      // Release the reservation after the fixture binds, before it can accept.
      Fixture fixed_replay(fixed_dir.path(), {.port = fixed}, [&] { reservation.close(); });
      fixture.Stop();
      Require(changed != 0 && changed != port && moved.worker_port == changed &&
                  moved.Snapshot().pending_worker_event_ack && Connects(Local(changed)) &&
                  !Connects(Local(port)),
              "restarted daemon unexpectedly answered at the old endpoint");
      Require(!reservation.is_open() && fixed != 0 && fixed != port &&
                  fixed_replay.worker_port == fixed &&
                  fixed_replay.Snapshot().pending_worker_event_ack && !Connects(Local(port)),
              "fixed-port replay did not retain the binding on its configured endpoint only");
      NoWriterChange(fixed_replay, [&] { Ack(fixed_replay.Report(outcome), true); });
    }
    {
      Fixture restarted(live_dir.path(), {.port = port});
      Require(restarted.worker_port == port && !restarted.Snapshot().process_exit_confirmed,
              "restart failed to restore the same fixed endpoint or unconfirmed process");
      NoWriterChange(restarted, [&] { Ack(restarted.Report(outcome), true); });
    }
    {
      Fixture off(off_dir.path(), {.with_worker = false});
      Require(off.Snapshot().pending_worker_event_ack && !Connects(Local(port)),
              "an absent listener changed the restored binding or reopened the old endpoint");
    }
  }
}

void ConflictingReportRefused() {
  for (const bool failed : {false, true}) {
    proc::Directory directory;
    Fixture fixture(directory.path());
    fixture.Prepare();
    Running(fixture.Report());
    auto chosen = failed ? "failed" : "completed";
    auto other = failed ? "completed" : "failed";
    Ack(fixture.Report(chosen), false);
    const auto refuse = [&](Fixture& f) {
      NoWriterChange(f, [&] { Error(f.Report(other), 409, "worker", "report_conflict"); });
    };
    refuse(fixture);
    fixture.Finalize(failed ? "failed" : "succeeded");
    Ack(fixture.Report(chosen), true);
    refuse(fixture);
    const auto port = fixture.worker_port;
    fixture.Stop();
    Fixture restarted(directory.path(), {.port = port});
    refuse(restarted);
  }
}

void IdentityMismatchRefused() {
  proc::Directory directory;
  Fixture fixture(directory.path());
  fixture.Prepare();
  fixture.Commit(retired::Create(2));
  NoWriterChange(fixture, [&] {
    for (const auto report : {"", "completed", "failed"}) {
      Error(fixture.Report(report, 1, 2), 409, "worker", "worker_mismatch");
      Error(fixture.Report(report, 2, 2), 409, "worker", "worker_mismatch");
    }
  });
}

void ReportAfterExitRefused() {
  {
    proc::Directory directory;
    Fixture fixture(directory.path());
    fixture.Prepare();
    Running(fixture.Report());
    fixture.worker_hooks.Arm(k_before_snapshot);
    Pending sent(fixture.worker_hooks, [&] { return fixture.Report("completed"); });
    At(fixture.worker_hooks, k_before_snapshot);
    fixture.Close();
    const auto counts = fixture.Counts();
    fixture.worker_hooks.Release(k_before_snapshot);
    Error(sent.Take(), 409, "worker", "process_exited");
    Require(fixture.Counts() == counts, "a report sent before exit but checked later was recorded");
    const auto refuse = [](Fixture& f) {
      NoWriterChange(f, [&] {
        for (const auto report : {"", "completed", "failed"}) {
          Error(f.Report(report), 409, "worker", "process_exited");
          Error(f.Report(report, 1, 2), 409, "worker", "worker_mismatch");
        }
      });
    };
    refuse(fixture);
    const auto port = fixture.worker_port;
    fixture.Stop();
    Fixture restored(directory.path(), {.port = port});
    Require(restored.writer->ready(), "resolved exit fixture should not block restart admission");
    refuse(restored);
  }
  RealWorkerSendsBeforeExit();
  for (const auto mode :
       {"record_late", "failure_after_lease", "disposed_before_dequeue", "own_commit_failure"}) {
    proc::Directory directory;
    const bool ok = std::string_view(mode) == "record_late";
    const bool dispose = std::string_view(mode) == "disposed_before_dequeue";
    Fixture fixture(directory.path(), {.capacity = ok ? 1U : 4U});
    fixture.Prepare();
    Running(fixture.Report());
    fixture.worker_hooks.Arm(k_after_snapshot);
    fixture.worker_hooks.Arm(k_after_lease);
    if (ok) fixture.worker_hooks.Arm(k_before_return);
    std::unique_ptr<retired::Hold> failing_turn;
    Pending submitted(
        fixture.worker_hooks, [&] { return fixture.Report("completed"); },
        [&] {
          if (failing_turn) failing_turn->Release();
        });
    At(fixture.worker_hooks, k_after_snapshot);
    fixture.Close();
    fixture.worker_hooks.Release(k_after_snapshot);
    At(fixture.worker_hooks, k_after_lease);
    if (std::string_view(mode) == "failure_after_lease") {
      fixture.NextCommit(core::LogicalCommitResult::kDefiniteFailure);
      Completed(fixture, retired::Submit(*fixture.writer, retired::Create(2)),
                internal::Completion::Code::kServiceFailed);
    }
    if (std::string_view(mode) == "own_commit_failure")
      fixture.NextCommit(core::LogicalCommitResult::kDefiniteFailure);
    if (dispose) {
      fixture.NextCommit(core::LogicalCommitResult::kDefiniteFailure);
      failing_turn =
          std::make_unique<retired::Hold>(*fixture.writer, internal::WriterPhase::kBeforeCommit);
      const auto first = SubmitHeld(fixture, retired::Create(2), *failing_turn);
      const auto accepted = fixture.writer->admission_attempt_count();
      fixture.worker_hooks.Release(k_after_lease);
      Require(fixture.writer->WaitForAdmissionAttempts(accepted + 1) &&
                  fixture.writer->CopyIngressSequences().back() > first.ingress_sequence,
              "late report did not enter ingress before the failing earlier turn");
      failing_turn->Release();
      Completed(fixture, first, internal::Completion::Code::kServiceFailed);
    } else {
      fixture.worker_hooks.Release(k_after_lease);
    }
    if (!ok) {
      Error(submitted.Take(), 503, "service", "service_failed");
      Require(fixture.Records(core::EventType::kLateWorkerEvent) == 0,
              "refused or failed late report was recorded");
      continue;
    }
    At(fixture.worker_hooks, k_before_return);
    const auto effects = fixture.writer->ack_authorization_count();
    Require(fixture.Records(core::EventType::kLateWorkerEvent) == 1 && effects == 2 &&
                fixture.Snapshot().state == core::JobState::kFailed &&
                !fixture.Snapshot().pending_worker_event_ack,
            "late input did not become exactly one audit fact with no retry obligation");
    Require(retired::CapacityCompletion(*fixture.writer,
                                        retired::Submit(*fixture.writer, retired::Create(2))),
            "retirement freed a Job whose late-report lease was held");
    fixture.worker_hooks.Release(k_before_return);
    Ack(submitted.Take(), true);
    NoWriterChange(fixture,
                   [&] { Error(fixture.Report("completed"), 409, "worker", "process_exited"); });
    fixture.Commit(retired::Create(3));
    Require(!fixture.writer->InspectSlotForTest(retired::Job(1)) &&
                fixture.writer->ack_authorization_count() == effects,
            "retirement did not discard the late report permit, or issued another ACK");
    NoWriterChange(fixture,
                   [&] { Error(fixture.Report("completed"), 404, "job", "job_not_found"); });
  }
}

#endif
