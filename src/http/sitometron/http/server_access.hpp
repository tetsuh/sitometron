#ifndef SITOMETRON_HTTP_SERVER_ACCESS_HPP_
#define SITOMETRON_HTTP_SERVER_ACCESS_HPP_

#include <string_view>

#include "sitometron/http/server.hpp"

namespace sitometron::http {

struct WorkerTestHook {
  using Function = bool (*)(void*, std::string_view);
  void* context = nullptr;
  Function function = nullptr;
  bool Visit(std::string_view point) const { return !function || function(context, point); }
};

// Internal access shared by daemon composition and the adapter, never installed.
class ServerAccess final {
 public:
  static void InstallWorkerHook(Server&, WorkerTestHook) noexcept;
  static bool ValidateWorkerListener(const Options& worker, const Options& rest,
                                     std::string& error);
};

}  // namespace sitometron::http

#endif  // SITOMETRON_HTTP_SERVER_ACCESS_HPP_
