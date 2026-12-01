#include "worker_backend.hpp"

#include <optional>
#include <utility>

#include "composition.hpp"
#include "job_orchestrator.hpp"

namespace sitometron::daemon {
namespace {

using core::internal::Completion;
using core::internal::IngressCode;
using core::internal::JobOrchestrator;
using http::WorkerReply;
using http::WorkerReplyCode;
using http::WorkerReport;
using http::WorkerReportKind;
using http::WorkerTestHook;

std::uint64_t EventSequence(WorkerReportKind kind) {
  return kind == WorkerReportKind::kCompleted ? 1U : 2U;
}

std::optional<WorkerReply> FromSnapshot(const WorkerReport& report,
                                        const std::optional<JobOrchestrator::WorkerAckView>& view) {
  using enum WorkerReplyCode;
  if (!view) return WorkerReply{kJobNotFound};
  const auto& snapshot = view->snapshot;
  if (!snapshot.worker_id || snapshot.worker_id->value != report.worker_id)
    return WorkerReply{kWorkerMismatch};
  if (snapshot.process_exit_confirmed) return WorkerReply{kProcessExited};
  if (snapshot.worker_launch_status != core::LaunchStatus::kObserved)
    return WorkerReply{kLaunchNotObserved};
  if (report.kind != WorkerReportKind::kRunning && snapshot.pending_worker_event_ack) {
    if (snapshot.pending_worker_event_sequence != EventSequence(report.kind))
      return WorkerReply{kReportConflict};
    return WorkerReply{view->acknowledgment_authorized ? kAcknowledged : kRecorded};
  }
  if (report.kind == WorkerReportKind::kRunning && snapshot.state == core::JobState::kRunning)
    return WorkerReply{kRunningAccepted};
  if (report.kind == WorkerReportKind::kCompleted && snapshot.state == core::JobState::kPreparing)
    return WorkerReply{kRunningNotReported};
  return std::nullopt;
}

WorkerReply Refused(JobOrchestrator::WorkerLeaseRefusal refusal) {
  using enum JobOrchestrator::WorkerLeaseRefusal;
  switch (refusal) {
    case kServiceFailed:
      return {WorkerReplyCode::kServiceFailed};
    case kNotReady:
      return {WorkerReplyCode::kNotReady};
    case kJobNotFound:
      return {WorkerReplyCode::kJobNotFound};
    case kBusy:
      return {WorkerReplyCode::kBusy};
  }
  return {};
}

WorkerReply Refused(IngressCode code) {
  using enum IngressCode;
  switch (code) {
    case kServiceFailed:
      return {WorkerReplyCode::kServiceFailed};
    case kAdmissionClosed:
      return {WorkerReplyCode::kNotReady};
    case kNormalFull:
      return {WorkerReplyCode::kBusy};
    case kAlreadyPending:
      return {WorkerReplyCode::kReportConflict};
    default:
      return {};
  }
}

WorkerReply FailedCompletion(const std::optional<Completion>& done) {
  if (!done) return {};
  if (done->code == Completion::Code::kServiceFailed) return {WorkerReplyCode::kServiceFailed};
  if (done->code != Completion::Code::kReducerRejection || !done->rejection) return {};
  const auto reason = done->rejection->reason;
  if (reason == core::RejectionReason::kJobNotFound) return {WorkerReplyCode::kJobNotFound};
  return {WorkerReplyCode::kReducerRejected, std::string(core::ToString(reason))};
}

class HeldLease final {
 public:
  HeldLease(JobOrchestrator& writer, JobOrchestrator::SourceLease lease)
      : writer_(writer), lease_(lease) {}
  ~HeldLease() { (void)writer_.ReturnSourceLease(lease_); }
  HeldLease(const HeldLease&) = delete;
  HeldLease& operator=(const HeldLease&) = delete;

 private:
  JobOrchestrator& writer_;
  JobOrchestrator::SourceLease lease_;
};

class WorkerAdapter final : public http::WorkerBackend {
 public:
  WorkerAdapter(JobOrchestrator& writer, WorkerTestHook hook)
      : writer_(writer), ingress_(writer.RetainedCallback()), hook_(hook) {}

  WorkerReply Report(const WorkerReport& report) override {
    const auto id = core::Uuid{report.job_id};
    (void)hook_.Visit("before_initial_snapshot");
    const auto answer = FromSnapshot(report, writer_.SnapshotWithWorkerAck(id));
    (void)hook_.Visit("after_initial_snapshot");
    if (answer) return *answer;

    // IDs were validated as canonical UUID text by the HTTP adapter (no JSON escapes possible).
    auto payload = "{\"worker_id\":\"" + report.worker_id + '\"';
    if (report.kind == WorkerReportKind::kRunning) {
      auto admitted =
          ingress_.Invoke(core::RawCandidateEvent{1, id, "worker_running", payload + '}'});
      if (admitted.code != IngressCode::kAdmitted) return Refused(admitted.code);
      const auto done = writer_.AwaitCompletion(admitted.ingress_sequence);
      if (!done || done->code != Completion::Code::kSuccess) return FailedCompletion(done);
      (void)hook_.Visit("after_running_completion");
      return {WorkerReplyCode::kRunningAccepted};
    }

    payload += ",\"event_sequence\":" + std::to_string(EventSequence(report.kind)) + '}';
    auto event = core::RawCandidateEvent{
        1, id, report.kind == WorkerReportKind::kCompleted ? "worker_completed" : "worker_failed",
        std::move(payload)};
    const auto attempt = writer_.AcquireWorkerReportLease(id);
    if (const auto* refusal = std::get_if<JobOrchestrator::WorkerLeaseRefusal>(&attempt)) {
      (void)hook_.Visit("after_worker_lease_refused");
      return Refused(*refusal);
    }
    const auto lease = std::get<JobOrchestrator::SourceLease>(attempt);
    const HeldLease held(writer_, lease);
    (void)hook_.Visit("after_worker_lease");
    auto result = SubmitTerminal(report, lease, std::move(event));
    (void)hook_.Visit("before_worker_lease_return");
    return result;
  }

 private:
  WorkerReply SubmitTerminal(const WorkerReport& report, JobOrchestrator::SourceLease lease,
                             core::RawCandidateEvent event) {
    const auto admitted = ingress_.InvokeWorkerReport(lease, std::move(event));
    if (admitted.code != IngressCode::kAdmitted) return Refused(admitted.code);
    const auto done = writer_.AwaitCompletion(admitted.ingress_sequence);
    if (!done || done->code != Completion::Code::kSuccess) return FailedCompletion(done);
    if (done->normalized_to_late_worker_event) return {WorkerReplyCode::kAcknowledged};
    if (!hook_.Visit("before_post_report_snapshot")) return {};
    const auto after =
        FromSnapshot(report, writer_.SnapshotWithWorkerAck(core::Uuid{report.job_id}));
    return after.value_or(WorkerReply{});
  }

  JobOrchestrator& writer_;
  core::internal::CallbackHandle ingress_;
  WorkerTestHook hook_;
};

struct ListeningWorker {
  ListeningWorker(const StartupConfig& config, JobOrchestrator& writer, WorkerTestHook hook)
      : backend(MakeWorkerBackend(writer, hook)), server(config.http, *backend) {
    http::ServerAccess::InstallWorkerHook(server, hook);
  }
  std::unique_ptr<http::WorkerBackend> backend;
  http::Server server;
};

}  // namespace

std::unique_ptr<http::WorkerBackend> MakeWorkerBackend(JobOrchestrator& writer,
                                                       WorkerTestHook hook) {
  return std::make_unique<WorkerAdapter>(writer, hook);
}

std::shared_ptr<http::Server> StartWorkerListenerForTest(const StartupConfig& options,
                                                         JobOrchestrator& writer, void* context,
                                                         bool (*hook)(void*, std::string_view),
                                                         std::string& error) {
  auto listener = std::make_shared<ListeningWorker>(options, writer, WorkerTestHook{context, hook});
  if (!listener->server.Bind(error)) return {};
  (void)WorkerTestHook{context, hook}.Visit("fixture_worker_bound");
  if (!listener->server.StartListening(error)) return {};
  auto* const server = &listener->server;
  return {std::move(listener), server};
}

}  // namespace sitometron::daemon
