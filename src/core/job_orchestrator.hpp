#ifndef SITOMETRON_CORE_JOB_ORCHESTRATOR_HPP_
#define SITOMETRON_CORE_JOB_ORCHESTRATOR_HPP_

#include <array>
#include <condition_variable>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "job_supervisor.hpp"
#include "sitometron/core/job_ports.hpp"
#include "sitometron/core/job_reducer.hpp"

namespace sitometron::core::internal {

// ADR-0006 resolution and ADR-0014 retirement share this Journal-only policy.
inline bool IsUnresolved(const Snapshot& snapshot) noexcept {
  return !IsTerminalState(snapshot.state) ||
         snapshot.resource_status == ResourceStatus::kCommitted ||
         snapshot.cleanup_status == CleanupStatus::kPending;
}
inline bool IsClosed(const Snapshot& snapshot) noexcept {
  // Nonpending includes reducer-derived incomplete cleanup (no event-seen metadata).
  // https://github.com/tetsuh/sitometron/issues/120#issuecomment-6554697941
  return !IsUnresolved(snapshot) &&
         (!snapshot.pending_worker_event_ack || snapshot.process_exit_confirmed);
}
template <typename SnapshotAt, typename SequenceAt>
std::optional<std::size_t> OldestClosed(std::size_t count, SnapshotAt snapshot_at,
                                        SequenceAt sequence_at) {
  std::optional<std::size_t> oldest;
  for (std::size_t index = 0; index != count; ++index) {
    const auto* snapshot = snapshot_at(index);
    if (snapshot != nullptr && IsClosed(*snapshot) &&
        (!oldest || sequence_at(index) < sequence_at(*oldest)))
      oldest = index;
  }
  return oldest;
}

enum class IngressCode {
  kAdmitted,
  kCoalescedPending,
  kAlreadyPending,
  kNormalFull,
  kResidentLimit,
  kAdmissionClosed,
  kServiceFailed
};
struct IngressResult {
  IngressCode code = IngressCode::kServiceFailed;
  std::uint64_t ingress_sequence = 0;
  std::size_t completion_count_before = 0;
};
struct Ports {
  ClockPort* clock = nullptr;
  JobJournalPort* journal = nullptr;
  ApplicationRunnerPort* runner = nullptr;
  SessionRetainerPort* session = nullptr;
  IdentitySourcePort* identity = nullptr;
  void* context = nullptr;
  void (*set_commit_result)(void*, LogicalCommitResult) noexcept = nullptr;
  void (*after_event_installed)(void*, const LogicalJobEvent&) noexcept = nullptr;
};
enum class WriterPhase {
  kBeforeDequeue,
  kAfterDequeueAuthorized,
  kAfterDecision,
  kVictimClaimed,
  kBeforeCommit,
  kAfterCommit,
  kAfterApply,
  kAfterEffects,
  kResponseReleased,
  kTurnFinished,
  kFailureDisposed,
  kShutdownMarker,
  kSealed
};
enum class TraceKind {
  kJournalAttempt,
  kJournalCommitted,
  kSnapshotActivated,
  kEffect,
  kTimerAction,
  kCapabilityHandoff,
  kAckAuthorized,
  kTerminalPublished,
  kSafetyAction,
  kSourceRegistered,
  kResponseReleased
};
struct TraceRecord {
  std::uint64_t ordinal = 0;
  TraceKind kind = TraceKind::kJournalAttempt;
  std::uint64_t journal_sequence = 0;
  EventType event_type = EventType::kInvalid;
  EffectId effect_id = EffectId::kInvalid;
  std::string action;
  bool ingress_mutex_held = false;
  bool writer_context = false;
  friend bool operator==(const TraceRecord&, const TraceRecord&) = default;
};
struct Completion {
  enum class Code { kSuccess, kReducerRejection, kResidentLimit, kServiceFailed };
  Code code = Code::kServiceFailed;
  std::optional<Rejection> rejection;
  bool normalized_to_late_worker_event = false;
};
// The result of creating a Job: the ingress result and, when it is admitted, the generated Job
// identity. The Job exists only once the completion of `ingress.ingress_sequence` reports success.
struct CreatedJob {
  IngressResult ingress{};
  std::optional<Uuid> job_id;
};
class CallbackHandle;

struct Config {
  std::size_t max_jobs = 0;
  std::size_t normal_capacity = 0;
  std::size_t trace_capacity = 0;
  std::size_t completion_capacity = 0;
  std::size_t handoff_capacity = 0;
  std::size_t ack_capacity = 0;
  std::size_t callback_registration_capacity = 0;
  std::uint64_t initial_ingress_sequence = 1;
  std::uint64_t initial_journal_sequence = 1;
  LogicalCommitResult commit_result = LogicalCommitResult::kCommitted;
  Ports ports{};
  // Startup seed from the replayed JobJournal (ADR-0006 Section 6): replayed snapshots in creation
  // order, and the IDs of the replayed Jobs that are unresolved. Any unresolved Job starts the
  // writer with readiness false and admission closed.
  std::vector<Snapshot> replayed_jobs;
  std::vector<Uuid> unresolved_jobs;
  std::vector<std::uint64_t> replayed_created_sequences{};
  // Private deterministic hold for writer-only contract fixtures. Production leaves it false.
  bool hold_supervisor_for_test = false;
  void* producer_context = nullptr;
  void (*stop_producers)(void*) noexcept = nullptr;
  bool (*join_producers)(void*) noexcept = nullptr;
  constexpr std::size_t critical_reserve() const noexcept {
    constexpr auto m = std::numeric_limits<std::size_t>::max();
    return max_jobs > (m - 1U) / 9U - 1U ? 0U : 9U * (max_jobs + 1U) + 1U;
  }
  constexpr std::size_t total_capacity() const noexcept {
    const auto reserve = critical_reserve();
    if (reserve == 0U) return 0U;
    return reserve > std::numeric_limits<std::size_t>::max() - normal_capacity
               ? 0U
               : normal_capacity + reserve;
  }
};

// Each producer owns an independent level. The shared object remains safe after core closure;
// it contains no writer pointer. Only the core closes it; producers may clear/set their own level.
class CapacityWaiter final {
 public:
  void Clear() noexcept;
  void Set() noexcept;
  bool Wait();
  bool Closed() const noexcept;
  // Private test seam, invoked with the flag mutex held immediately before CV wait.
  void SetWaitEntryHookForTest(void* context, void (*hook)(void*) noexcept);

 private:
  void Close() noexcept;
  mutable std::mutex mutex_;
  std::condition_variable wake_;
  bool level_ = false;
  bool closed_ = false;
  void* wait_context_ = nullptr;
  void (*wait_entry_)(void*) noexcept = nullptr;
  friend class JobOrchestrator;
};

class JobOrchestrator final {
 public:
  explicit JobOrchestrator(const Config& config);
  ~JobOrchestrator();
  JobOrchestrator(const JobOrchestrator&) = delete;
  JobOrchestrator& operator=(const JobOrchestrator&) = delete;

  IngressResult Create();
  // Create() that also returns the identity it generated, so callers need not serialize creation
  // around LastCreated().
  CreatedJob CreateJob();
  CreatedJob CreateJob(const JobLaunchInputs&);
  // Internal producer capacity wait; closure wins over a free normal slot.
  bool WaitForNormalCapacityOrClosure();
  // Bounded by the existing callback inventory, registered before the listener opens.
  std::shared_ptr<CapacityWaiter> RegisterCapacityWaiter();
  void NotifyProducerExited() noexcept;

  struct SupervisorState {
    std::size_t physical_slots = 0;
    bool marked = false;
    bool parked = false;
    std::size_t in_flight = 0;
    std::size_t max_in_flight = 0;
    std::uint64_t decisions = 0;
    std::uint64_t submissions = 0;
    std::size_t breaches = 0;
    bool rejection_history_empty = true;
    bool stopped = false;
    bool joined = false;
    std::size_t writer_reentries = 0;
    std::size_t handoff_reentries = 0;
    std::size_t reads_after_sealed = 0;
    std::thread::id supervisor_thread{};
    std::thread::id writer_thread{};
  };
  SupervisorState InspectSupervisorForTest(const Uuid&) const;
  bool WaitForSupervisorIdleForTest();
  bool ArmSupervisorBarrierForTest(std::string_view, std::string_view = {});
  bool WaitForSupervisorBarrierForTest();
  bool ReleaseSupervisorBarrierForTest();
  bool ReleaseSupervisorBarrierAndArmForTest(std::string_view, std::string_view = {});
  std::uint64_t WaitForSupervisorSubmissionForTest(const Uuid&);
  bool InjectSupervisorIngressCodeForTest(IngressCode);
  bool InjectSupervisorRejectionForTest(RejectionReason, unsigned);
  static std::size_t LiveSupervisorThreadsForTest();
  // Production derives normal/critical class, resident reservation, and source
  // gate solely from the closed command/candidate vocabulary.
  IngressResult SubmitCandidate(const RawCandidateEvent&);
  IngressResult SubmitCandidate(RawCandidateEvent&&) noexcept;
  IngressResult SubmitCommand(const Command&);
  IngressResult SubmitCommand(Command&&) noexcept;
  IngressResult SubmitWorker(const RawCandidateEvent&);
  IngressResult SubmitWorker(RawCandidateEvent&&) noexcept;
  // Typed timer ingress validates the registered writer-owned generation
  // before it can become a raw reducer candidate. Discarded notifications do
  // not enter ingress and therefore do not receive an IngressResult.
  struct TimerSubmitResult {
    bool discarded = false;
    IngressResult admitted{};
  };
  TimerSubmitResult SubmitTimeout(const TimerNotification&);
  IngressResult SubmitShutdown();
  struct SourceLease {
    std::size_t index = 0;
    std::size_t gate = 0;
    std::uint64_t serial = 0;
    bool borrowed = false;
    bool acquired_permit = false;
  };
  std::optional<SourceLease> AcquireSourceLease(const Uuid&, EventType, TimeoutPhase);
  enum class WorkerLeaseRefusal { kServiceFailed, kNotReady, kJobNotFound, kBusy };
  using WorkerLeaseResult = std::variant<SourceLease, WorkerLeaseRefusal>;
  [[nodiscard]] WorkerLeaseResult AcquireWorkerReportLease(const Uuid& job_id);
  bool ReturnSourceLease(SourceLease);
  struct SlotState {
    std::size_t index = 0;
    std::array<std::uint64_t, 4> timer_generation{};
    bool state_banks_empty = false;
    bool prepared_banks_empty = false;
    bool gates_empty = false;
    bool identities_empty = false;
    bool generated_bindings_empty = false;
    bool supervisor_mark_empty = false;
    bool supervisor_parked_empty = false;
    bool supervisor_accounting_empty = false;
    bool launch_inputs_empty = false;
  };
  std::optional<SlotState> InspectSlotForTest(const Uuid&) const;
  std::optional<SlotState> InspectSlotForTest(std::size_t) const;
  bool SetTimerGenerationForTest(const Uuid&, TimeoutPhase, std::uint64_t);
  bool SetNextTraceOrdinalForTest(std::uint64_t);
  bool SetNextSourceLeaseForTest(std::uint64_t);
  bool RetainTimerLease(const Uuid&, TimeoutPhase);
  bool RetainWorkerLease(const Uuid&);
  bool RetainProcessExitLease(const Uuid&);
  bool RetainResourcesReleasedLease(const Uuid&);
  bool RetainCleanupLease(const Uuid&);
  bool RetireWorkerAck(const RawCandidateEvent&);
  bool LatchReadinessFailure();
  bool WaitForWriterIdle();
  bool BeginShutdown();
  bool FinishShutdown();
  bool ArmPause(WriterPhase);
  bool ArmBarrier(WriterPhase);
  bool ArmAdmissionPause();
  bool WaitForAdmissionPause();
  std::size_t admission_attempt_count() const noexcept;
  bool WaitForAdmissionAttempts(std::size_t);
  bool WaitForWaitUntilAttempts(std::size_t);
  bool ReleaseAdmissionPause();
  bool WaitUntil(std::uint64_t, WriterPhase);
  bool Release(std::uint64_t, WriterPhase);
  bool failed() const noexcept;
  // False while a replayed Job is unresolved, after a failure, and once shutdown begins.
  bool ready() const noexcept;
  std::vector<Uuid> unresolved() const;
  bool sealed() const noexcept;
  bool stopped() const noexcept;
  std::optional<Uuid> LastCreated() const;
  std::optional<Uuid> GeneratedJob() const;
  std::optional<Uuid> GeneratedWorker() const;
  std::optional<StableId> GeneratedLaunch() const;
  std::optional<Uuid> GeneratedWorker(const Uuid&) const;
  std::optional<StableId> GeneratedLaunch(const Uuid&) const;
  std::size_t journal_attempts() const noexcept;
  std::size_t apply_count() const noexcept;
  std::size_t writer_turn_count() const noexcept;
  std::size_t max_concurrent_writer_turns() const noexcept;
  std::size_t disposed_count() const noexcept;
  std::size_t completion_count() const noexcept;
  std::size_t ack_authorization_count() const noexcept;
  std::size_t effect_count() const noexcept;
  std::size_t response_count() const noexcept;
  std::size_t resident_count() const noexcept;
  std::size_t live_critical_permit_count() const noexcept;
  std::size_t critical_occupancy() const noexcept;
  std::size_t normal_occupancy() const noexcept;
  std::size_t total_occupancy() const noexcept;
  std::size_t creation_claim_count(const Uuid&) const noexcept;
  std::optional<Completion> TakeCompletion(std::uint64_t);
  // Blocks until the completion registered for this admitted ingress sequence is released, then
  // takes it as TakeCompletion does. Waits for that sequence only, not for the writer to go idle.
  // Returns nullopt at once when no completion is registered for the sequence (never admitted, or
  // already taken). Call it from the submitting thread, never from a callback or the writer.
  std::optional<Completion> AwaitCompletion(std::uint64_t);
  // Test probe: the number of AwaitCompletion calls so far, including ones that returned at once.
  std::size_t await_attempt_count() const noexcept;
  bool WaitForAwaitAttempts(std::size_t);
  std::optional<Snapshot> SnapshotFor(const Uuid&) const;
  struct WorkerAckView {
    Snapshot snapshot;
    bool acknowledgment_authorized = false;
  };
  [[nodiscard]] std::optional<WorkerAckView> SnapshotWithWorkerAck(const Uuid& job_id) const;
  std::vector<TraceRecord> CopyTrace() const;
  std::vector<LogicalJobEvent> CopyJournalAttempts() const;
  std::vector<std::uint64_t> CopyIngressSequences() const;
  std::vector<ApplicationLaunchRequest> CopyLaunchRequests() const;
  std::vector<SessionRetainRequest> CopySessionRequests() const;
  std::optional<RawCandidateEvent> TakeRunnerCandidate();
  std::optional<RawCandidateEvent> TakeSessionCandidate();
  bool CancelRunnerCandidate() const;
  bool CancelSessionCandidate() const;
  bool VerifyFakes() const noexcept;
  bool NoForbiddenPostcommitActions() const noexcept;
  bool NoPostcommitAllocationOrCopy() const noexcept;
  bool DestinationCapacityCheckedBeforeCommit() const noexcept;
  void InjectPrecommitMaterializationFailure();
  void InjectAccountingCorruption();
  void InjectResidualCriticalPermit();
  void SetNextCommitResult(LogicalCommitResult);
  void SetDestinationCapacity(std::size_t);
  bool IsWriterThread() const noexcept;
  void Notify() noexcept;
  [[nodiscard]] CallbackHandle RetainedCallback();

 private:
  friend class CallbackHandle;
  struct Impl;
  struct FailureExit;
  IngressResult CreateWith(std::optional<Uuid>& created,
                           std::optional<JobLaunchInputs> = std::nullopt);
  void RunSupervisor() noexcept;
  void ReapSupervisorCompletion(std::size_t);
  void DriveSupervisorJob(std::size_t);
  IngressResult SubmitSupervisorInput(RawCandidateEvent, std::optional<IngressCode>);
  IngressResult SubmitWorkerReport(SourceLease, RawCandidateEvent&&) noexcept;
  void ParkSupervisorJob(std::size_t, const Uuid&);
  void StopProducers() const noexcept;
  bool JoinSupervisor(bool wait) noexcept;
  void RequestMaintenance() noexcept;
  void Run() noexcept;
  void Stop() noexcept;
  void ScheduleAcceptedEntry() noexcept;
  void LatchFailureFromCallback() noexcept;
  void TrySealFailure(bool allow_one_invocation = false) noexcept;
  void RetryDeferredSealing() noexcept;
  void RetryLatchedFailure() noexcept;
  std::unique_ptr<Impl> impl_;
  // Scheduler mutex. It precedes the ingress mutex (Impl::mutex) in the lock order; producers
  // schedule the writer only after releasing ingress ownership.
  mutable std::mutex mutex_;
  std::condition_variable wake_;
  std::condition_variable idle_;
  bool started_ = false;
  bool stopping_ = false;
  std::size_t pending_ = 0;
  std::size_t active_ = 0;
  std::thread::id writer_id_{};
  std::thread writer_;
  std::mutex supervisor_join_mutex_;
  std::thread supervisor_;
  bool maintenance_ = false;
};

// A private lifetime-safe ingress endpoint. It retains only a shared control
// block; sealing severs its writer access before writer-owned state is gone.
class CallbackHandle final {
 public:
  CallbackHandle() = default;
  [[nodiscard]] IngressResult Invoke(const RawCandidateEvent&) const;
  [[nodiscard]] IngressResult Invoke(RawCandidateEvent&&) const noexcept;
  [[nodiscard]] IngressResult InvokeWorkerReport(JobOrchestrator::SourceLease,
                                                 RawCandidateEvent&&) const noexcept;
  [[nodiscard]] bool HoldLease() const;
  [[nodiscard]] bool ReleaseLease() const;

 private:
  IngressResult InvokeImpl(RawCandidateEvent&&,
                           std::optional<JobOrchestrator::SourceLease>) const noexcept;
  struct Control;
  explicit CallbackHandle(std::shared_ptr<Control> control) : control_(std::move(control)) {}
  std::shared_ptr<Control> control_;
  friend class JobOrchestrator;
};

}  // namespace sitometron::core::internal
#endif
