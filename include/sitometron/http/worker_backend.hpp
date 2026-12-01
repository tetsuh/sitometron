#ifndef SITOMETRON_HTTP_WORKER_BACKEND_HPP_
#define SITOMETRON_HTTP_WORKER_BACKEND_HPP_

#include <cstdint>
#include <string>

namespace sitometron::http {

enum class WorkerReportKind : std::uint8_t { kRunning, kCompleted, kFailed };

struct WorkerReport {
  std::string job_id;
  std::string worker_id;
  WorkerReportKind kind = WorkerReportKind::kRunning;
};

enum class WorkerReplyCode : std::uint8_t {
  kRunningAccepted,
  kRecorded,
  kAcknowledged,
  kJobNotFound,
  kWorkerMismatch,
  kProcessExited,
  kLaunchNotObserved,
  kRunningNotReported,
  kServiceFailed,
  kNotReady,
  kBusy,
  kReportConflict,
  kReducerRejected,
  kInternal,
};

struct WorkerReply {
  WorkerReplyCode code = WorkerReplyCode::kInternal;
  std::string rejection{};  // Stable reducer reason; used only with kReducerRejected.
};

class WorkerBackend {
 public:
  virtual ~WorkerBackend() = default;
  [[nodiscard]] virtual WorkerReply Report(const WorkerReport&) = 0;
};

}  // namespace sitometron::http

#endif  // SITOMETRON_HTTP_WORKER_BACKEND_HPP_
