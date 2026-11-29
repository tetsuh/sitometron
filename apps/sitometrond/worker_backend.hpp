#ifndef SITOMETRON_SITOMETROND_WORKER_BACKEND_HPP_
#define SITOMETRON_SITOMETROND_WORKER_BACKEND_HPP_

#include <memory>

#include "sitometron/http/server_access.hpp"
#include "sitometron/http/worker_backend.hpp"

namespace sitometron::core::internal {
class JobOrchestrator;
}

namespace sitometron::daemon {
[[nodiscard]] std::unique_ptr<http::WorkerBackend> MakeWorkerBackend(
    core::internal::JobOrchestrator&, http::WorkerTestHook = {});
}

#endif  // SITOMETRON_SITOMETROND_WORKER_BACKEND_HPP_
