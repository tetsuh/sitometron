#include <boost/asio/buffer.hpp>
#include <boost/asio/connect.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/write.hpp>
#include <csignal>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <vector>

#include "process_child_platform.hpp"
#include "worker_v1_test_client.hpp"

#ifndef _WIN32
#include <unistd.h>
#endif

namespace {
std::string Environment(const char* name) {
  return sitometron::test::process::EnvironmentValue(name).value_or(std::string{});
}
#ifndef _WIN32
volatile std::sig_atomic_t control_descriptor = -1;
volatile std::sig_atomic_t ignore_cooperative = 0;
volatile std::sig_atomic_t requested_status = 0;
volatile std::sig_atomic_t worker_stop_requested = 0;
extern "C" void StopWorker(int) { worker_stop_requested = 1; }
extern "C" void Cooperative(int) {
  if (ignore_cooperative != 0) {
    const char observed = 'T';
    // Async-signal-safe acknowledgement, not a Worker protocol fact.
    if (control_descriptor >= 0) (void)::write(static_cast<int>(control_descriptor), &observed, 1);
  } else {
    ::_exit(static_cast<int>(requested_status));
  }
}
#endif
}  // namespace

namespace {
namespace worker = sitometron::test::worker_v1;

void WriteObservation(const std::string& report, const nlohmann::json& observation) {
  const std::u8string native(report.begin(), report.end());
  std::ofstream output(std::filesystem::path(native), std::ios::binary);
  output << observation.dump() << '\n';
  output.close();
  if (!output) throw std::runtime_error("test report write failed");
}

int RunChild(const std::vector<std::string>& arguments) {
  try {
    std::string report = Environment("ISSUE141_TEST_REPORT");
    std::string port = Environment("ISSUE141_TEST_CONTROL_PORT");
    std::string mode = Environment("ISSUE141_TEST_MODE");
    int status = 0;
    bool fixture_drives_deadlines = false;
    if (const auto value = Environment("ISSUE141_TEST_STATUS"); !value.empty())
      status = std::stoi(value);
    for (std::size_t index = 1; index < arguments.size(); ++index) {
      const auto& argument = arguments[index];
      if (argument == "--report" && index + 1 < arguments.size())
        report = arguments[++index];
      else if (argument == "--control-port" && index + 1 < arguments.size())
        port = arguments[++index];
      else if (argument == "--mode" && index + 1 < arguments.size())
        mode = arguments[++index];
      else if (argument == "--status" && index + 1 < arguments.size())
        status = std::stoi(arguments[++index]);
      else if (argument == "--fixture-drives-deadlines")
        fixture_drives_deadlines = true;
    }
    if (report.empty()) throw std::runtime_error("test report path missing");
    const auto cwd = std::filesystem::current_path().u8string();
    nlohmann::json observation{{"process_id", sitometron::test::process::ProcessId()},
                               {"fixture_nonce", Environment("ISSUE141_TEST_NONCE")},
#ifndef _WIN32
                               {"sigterm_blocked", sitometron::test::process::TermBlocked()},
                               {"sigterm_ignored", sitometron::test::process::TermIgnored()},
#endif
                               {"argv", arguments},
                               {"cwd", std::string(cwd.begin(), cwd.end())},
                               {"sentinel", Environment("ISSUE141_TEST_SENTINEL")},
                               {"job_id", Environment("SITOMETRON_JOB_ID")},
                               {"worker_id", Environment("SITOMETRON_WORKER_ID")},
                               {"operation_id", Environment("SITOMETRON_LAUNCH_OPERATION_ID")}};
    if (mode == "descendant")
      observation["parent_process_id"] = sitometron::test::process::ParentProcessId();
#ifndef _WIN32
    if (mode == "descriptor-report")
      observation["open_descriptors"] = sitometron::test::process::OpenDescriptors();
#endif
    const auto endpoint = sitometron::test::process::EnvironmentValue("SITOMETRON_WORKER_ENDPOINT");
    observation["worker_endpoint"] = endpoint ? nlohmann::json(*endpoint) : nlohmann::json(nullptr);
    WriteObservation(report, observation);
    if (mode == "worker-completed" || mode == "worker-failed" || mode == "worker-send-and-stop") {
#ifndef _WIN32
      if (std::signal(SIGTERM, StopWorker) == SIG_ERR)
        throw std::runtime_error("test Worker stop registration failed");
#endif
      const auto address = worker::ParseEndpoint(endpoint.value_or(""));
      boost::asio::io_context worker_control_context;
      std::unique_ptr<boost::asio::ip::tcp::socket> worker_control;
      if (!port.empty()) {
        const auto parsed_port = std::stoul(port);
        if (parsed_port == 0 || parsed_port > 65535)
          throw std::runtime_error("invalid Worker control port");
        worker_control = std::make_unique<boost::asio::ip::tcp::socket>(worker_control_context);
        worker_control->connect(
            {boost::asio::ip::make_address("127.0.0.1"), static_cast<unsigned short>(parsed_port)});
        const char ready = 'R';
        boost::asio::write(*worker_control, boost::asio::buffer(&ready, 1));
        const auto process_id = sitometron::test::process::ProcessId();
        boost::asio::write(*worker_control, boost::asio::buffer(&process_id, sizeof(process_id)));
      }
      const bool completed = mode == "worker-completed";
      bool stop_after_send = false;
      worker::ExpireAt expired;
      if (fixture_drives_deadlines) {
        // Every fixture attempt uses only this controlled decision; CTest TIMEOUT bounds a
        // broken fixture without closing the socket or entering another retry.
        expired = [&](worker::Wait point) {
          // The send-and-stop fixture expires at its cooperative stop after the request was
          // written, before reading any answer. The daemon still checks the original request.
          stop_after_send = mode == "worker-send-and-stop" && point == worker::Wait::kFirstHeader;
          return stop_after_send;
        };
      }
      const auto deadline = fixture_drives_deadlines ? worker::DeadlineMode::kControlled
                                                     : worker::DeadlineMode::kReal;
      const auto finished = worker::Run(
          {observation.at("job_id"), observation.at("worker_id"),
           completed ? "completed" : "failed"},
          completed,
          [&](const auto& fact) { return worker::Exchange(address, fact, expired, deadline); },
          [&] {
#ifndef _WIN32
            return stop_after_send || worker_stop_requested != 0;
#else
            return stop_after_send;  // No delivered signal in the Windows runner.
#endif
          },
          [] { return false; });
      observation["worker_acknowledged"] = finished == worker::Finished::kAcknowledged;
      observation["worker_cooperatively_stopped"] = finished == worker::Finished::kCooperativeStop;
      WriteObservation(report, observation);
      if (worker_control && finished == worker::Finished::kAcknowledged) {
        const char acknowledged = 'A';
        boost::asio::write(*worker_control, boost::asio::buffer(&acknowledged, 1));
      }
      return finished == worker::Finished::kAcknowledged ||
                     finished == worker::Finished::kCooperativeStop
                 ? status
                 : 124;
    }
    if (mode == "exit" && port.empty()) return status;
    if (port.empty()) throw std::runtime_error("test control port missing");
    boost::asio::io_context context;
    boost::asio::ip::tcp::socket control(context);
    const auto parsed_port = std::stoul(port);
    if (parsed_port == 0 || parsed_port > 65535) throw std::runtime_error("invalid test port");
    control.connect(
        {boost::asio::ip::make_address("127.0.0.1"), static_cast<unsigned short>(parsed_port)});
#ifndef _WIN32
    control_descriptor = control.native_handle();
    ignore_cooperative = mode == "ignore-term" ? 1 : 0;
    requested_status = status;
    if (mode != "default-term" && std::signal(SIGTERM, Cooperative) == SIG_ERR)
      throw std::runtime_error("test signal registration failed");
#endif
    const char ready = 'R';
    boost::asio::write(control, boost::asio::buffer(&ready, 1));
    const auto process_id = sitometron::test::process::ProcessId();
    boost::asio::write(control, boost::asio::buffer(&process_id, sizeof(process_id)));
    if (mode == "exit") return status;
    std::unique_ptr<sitometron::test::process::ChildProcess> descendant;
    if (mode == "descendant-parent")
      descendant =
          sitometron::test::process::SpawnDescendant(arguments.at(0), report + ".desc", port);
    for (;;) {
      char command = 0;
      boost::system::error_code error;
      boost::asio::read(control, boost::asio::buffer(&command, 1), error);
      if (error || command == 'X') break;
      if (command == 'P') boost::asio::write(control, boost::asio::buffer(&command, 1));
    }
    return status;
  } catch (const std::exception& error) {
    std::cerr << "process test child: " << error.what() << '\n';
    return 125;
  }
}
}  // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
#else
int main(int argc, char** argv) {
#endif
  try {
    std::vector<std::string> arguments;
    arguments.reserve(static_cast<std::size_t>(argc));
    for (int index = 0; index < argc; ++index) {
#ifdef _WIN32
      arguments.push_back(sitometron::test::process::Utf8Argument(argv[index]));
#else
      arguments.emplace_back(argv[index]);
#endif
    }
    return RunChild(arguments);
  } catch (const std::exception& error) {
    std::cerr << "process test child arguments: " << error.what() << '\n';
    return 125;
  }
}
