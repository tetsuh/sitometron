#ifndef SITOMETRON_TEST_WORKER_V1_COMPOSITION_CHECKS_HPP_
#define SITOMETRON_TEST_WORKER_V1_COMPOSITION_CHECKS_HPP_

#include <array>
#include <charconv>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#endif

// Included from worker_http_v1_test.cpp. These checks use the production daemon composition,
// not either of the test ports in the lifecycle fixture.
template <typename Composition>
std::uint16_t WorkerPort(const Composition& composition) {
  if constexpr (requires { composition.worker_listen_port(); }) {
    return composition.worker_listen_port();
  } else {
    return 0;
  }
}

template <typename Composition>
void ObserveStartup(Composition& composition, Hooks& hooks) {
  if constexpr (requires { composition.SetWorkerHookForTest(&hooks, &Hooks::Visit); })
    composition.SetWorkerHookForTest(&hooks, &Hooks::Visit);
}

void Started(daemon::Phase1Composition& daemon_instance) {
  std::string error;
  const bool ok = daemon_instance.Start(error);
  Require(ok, "production sitometrond declined startup: " + error);
}

class EntrypointProcess final {
 public:
  EntrypointProcess(const std::string& executable, const std::vector<std::string>& arguments) {
    std::vector<std::string> values;
    values.reserve(arguments.size() + 1);
    values.push_back(executable);
    values.insert(values.end(), arguments.begin(), arguments.end());
#ifdef _WIN32
    SECURITY_ATTRIBUTES security{};
    security.nLength = sizeof(security);
    security.bInheritHandle = TRUE;
    HANDLE read_pipe = nullptr;
    HANDLE write_pipe = nullptr;
    Require(::CreatePipe(&read_pipe, &write_pipe, &security, 0) != FALSE,
            "could not create sitometrond output pipe");
    if (::SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0) == FALSE) {
      (void)::CloseHandle(read_pipe);
      (void)::CloseHandle(write_pipe);
      throw std::runtime_error("could not isolate sitometrond output pipe");
    }
    std::string command_line;
    for (const auto& value : values) {
      if (!command_line.empty()) command_line.push_back(' ');
      command_line += QuoteWindowsArgument(value);
    }
    std::vector<char> mutable_command(command_line.begin(), command_line.end());
    mutable_command.push_back('\0');
    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = ::GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = write_pipe;
    startup.hStdError = write_pipe;
    PROCESS_INFORMATION process{};
    const bool created =
        ::CreateProcessA(executable.c_str(), mutable_command.data(), nullptr, nullptr, TRUE,
                         CREATE_NEW_PROCESS_GROUP, nullptr, nullptr, &startup, &process) != FALSE;
    (void)::CloseHandle(write_pipe);
    if (!created) {
      (void)::CloseHandle(read_pipe);
      throw std::runtime_error("could not start sitometrond executable");
    }
    (void)::CloseHandle(process.hThread);
    output_ = read_pipe;
    process_ = process.hProcess;
    process_id_ = process.dwProcessId;
#else
    int pipes[2] = {-1, -1};
    if (::pipe(pipes) != 0) throw std::runtime_error("could not create sitometrond output pipe");
    const auto child = ::fork();
    if (child < 0) {
      (void)::close(pipes[0]);
      (void)::close(pipes[1]);
      throw std::runtime_error("could not fork sitometrond executable");
    }
    if (child == 0) {
      (void)::close(pipes[0]);
      if (::dup2(pipes[1], STDOUT_FILENO) < 0 || ::dup2(pipes[1], STDERR_FILENO) < 0) _exit(126);
      (void)::close(pipes[1]);
      std::vector<char*> argv;
      argv.reserve(values.size() + 1);
      for (auto& value : values) argv.push_back(value.data());
      argv.push_back(nullptr);
      ::execv(executable.c_str(), argv.data());
      _exit(127);
    }
    (void)::close(pipes[1]);
    output_ = pipes[0];
    process_ = child;
#endif
  }
  ~EntrypointProcess() { Stop(); }
  EntrypointProcess(const EntrypointProcess&) = delete;
  EntrypointProcess& operator=(const EntrypointProcess&) = delete;

  std::string ReadStartupLine() {
    std::string line;
    std::array<char, 512> buffer{};
    for (;;) {
      const auto newline = line.find('\n');
      if (newline != std::string::npos) {
        line.resize(newline);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        return line;
      }
#ifdef _WIN32
      DWORD count = 0;
      if (::ReadFile(output_, buffer.data(), static_cast<DWORD>(buffer.size()), &count, nullptr) ==
              FALSE ||
          count == 0)
        throw std::runtime_error("sitometrond did not produce a startup line");
#else
      const auto count = ::read(output_, buffer.data(), buffer.size());
      if (count <= 0) {
        if (count < 0 && errno == EINTR) continue;
        throw std::runtime_error("sitometrond did not produce a startup line");
      }
#endif
      line.append(buffer.data(), static_cast<std::size_t>(count));
    }
  }

  int Stop() noexcept {
#ifdef _WIN32
    if (!process_) return exit_code_;
    if (::GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, process_id_) == FALSE)
      (void)::TerminateProcess(process_, 1);
    if (::WaitForSingleObject(process_, INFINITE) != WAIT_OBJECT_0) {
      (void)::TerminateProcess(process_, 1);
      (void)::WaitForSingleObject(process_, INFINITE);
    }
    DWORD code = 1;
    if (::GetExitCodeProcess(process_, &code) == FALSE) code = 1;
    exit_code_ = static_cast<int>(code);
    (void)::CloseHandle(process_);
    (void)::CloseHandle(output_);
    process_ = nullptr;
    output_ = nullptr;
#else
    if (process_ <= 0) return exit_code_;
    (void)::kill(process_, SIGTERM);
    int status = 0;
    for (;;) {
      const auto waited = ::waitpid(process_, &status, 0);
      if (waited == process_) break;
      if (waited < 0 && errno == EINTR) continue;
      exit_code_ = -1;
      (void)::close(output_);
      process_ = -1;
      return exit_code_;
    }
    exit_code_ = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    (void)::close(output_);
    process_ = -1;
#endif
    return exit_code_;
  }

 private:
#ifdef _WIN32
  static std::string QuoteWindowsArgument(std::string_view value) {
    std::string quoted;
    quoted.reserve(value.size() + 2);
    quoted.push_back('"');
    std::size_t slashes = 0;
    for (const char character : value) {
      if (character == '\\') {
        ++slashes;
      } else if (character == '"') {
        quoted.append(slashes * 2 + 1, '\\');
        quoted.push_back('"');
        slashes = 0;
      } else {
        quoted.append(slashes, '\\');
        slashes = 0;
        quoted.push_back(character);
      }
    }
    quoted.append(slashes * 2, '\\');
    quoted.push_back('"');
    return quoted;
  }
  HANDLE output_ = nullptr;
  HANDLE process_ = nullptr;
  DWORD process_id_ = 0;
#else
  int output_ = -1;
  pid_t process_ = -1;
#endif
  int exit_code_ = -1;
};

std::uint16_t EntrypointRestPort(std::string_view line) {
  constexpr std::string_view marker = "listening on 127.0.0.1:";
  const auto begin = line.find(marker);
  Require(begin != std::string_view::npos, "sitometrond startup line omitted its REST endpoint");
  std::uint64_t value = 0;
  const auto start = begin + marker.size();
  const auto parsed = std::from_chars(line.data() + start, line.data() + line.size(), value);
  Require(parsed.ec == std::errc{} && parsed.ptr == line.data() + line.size() && value != 0 &&
              value <= 65535,
          "sitometrond startup line contained an invalid REST port");
  return static_cast<std::uint16_t>(value);
}

daemon::StartupConfig Parsed(const std::vector<std::string>& args) {
  const auto parsed = daemon::ParseStartupOptions(args);
  Require(parsed.ok, "production sitometrond refused valid --worker-listen: " + parsed.error);
  return parsed.config;
}

struct ChildFixture {
  explicit ChildFixture(std::string_view mode, std::string_view control_port = {}) {
    const auto child = std::filesystem::path(SITOMETRON_PROCESS_TEST_CHILD);
    boost::hash2::sha2_256 sha;
    std::ifstream input(child, std::ios::binary);
    Require(static_cast<bool>(input), "built test child is missing");
    std::array<char, 65536> buffer{};
    while (input) {
      input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
      if (input.gcount() > 0) sha.update(buffer.data(), static_cast<std::size_t>(input.gcount()));
    }
    Require(input.eof() && !input.bad(), "could not hash test child");
    auto argv = Json::array(
        {"--mode", mode, "--control-port", control_port, "--report", Text(ReportPath())});
    if (mode.starts_with("worker-")) argv.push_back("--fixture-drives-deadlines");
    const Json data{
        {"schema", "application-registry.v1"},
        {"applications", Json::array({Json{{"application_id", "worker-fixture"},
                                           {"version", "1"},
                                           {"executable", Text(child)},
                                           {"bundle_sha256", boost::hash2::to_string(sha.result())},
                                           {"arguments", std::move(argv)}}})}};
    std::ofstream out(directory.path() / "registry.json", std::ios::binary);
    out << data.dump() << '\n';
    out.close();
    Require(static_cast<bool>(out), "could not save verified fixture registry");
  }
  std::filesystem::path ReportPath() const { return directory.path() / "child observation.json"; }
  daemon::StartupConfig Options(std::optional<std::string> worker_address) const {
    std::vector<std::string> args{"--journal",      Text(directory.path() / "journal"),
                                  "--listen",       "127.0.0.1:0",
                                  "--applications", Text(directory.path() / "registry.json")};
    if (worker_address) args.insert(args.end(), {"--worker-listen", *worker_address});
    return Parsed(args);
  }
  proc::Directory directory;
};

std::string CreateChild(const daemon::Phase1Composition& composition) {
  const auto created = Wire(Local(composition.listen_port()),
                            Request("POST", "/v1/jobs", R"({"application_id":"worker-fixture"})"));
  Status(created, 202, "verified registry-backed create");
  const auto id = Json::parse(created.body).at("job_id").get<std::string>();
  Require(created.headers.at("location") == "/v1/jobs/" + id, "wrong created Job location");
  return id;
}

void ListenerLoopbackOnly() {
  proc::Directory root;
  const auto path = Text(root.path() / "journal");
  const auto base = std::vector<std::string>{"--journal", path, "--listen", "127.0.0.1:0"};
  const auto configure = [&](const std::vector<std::string>& extra) {
    auto args = base;
    args.insert(args.end(), extra.begin(), extra.end());
    return daemon::ParseStartupOptions(args);
  };
  const auto correct = configure({"--worker-listen", "127.0.0.1:0"});
  Require(correct.ok, "valid --worker-listen with port 0 was refused: " + correct.error);
  const auto refuses = [](const daemon::ParseResult& parsed) {
    if (!parsed.ok) return;
    daemon::Phase1Composition bad(parsed.config);
    std::string error;
    const auto started = bad.Start(error);
    Require(!started && bad.listen_port() == 0 && WorkerPort(bad) == 0,
            "invalid Worker option opened a listener");
  };
  for (const auto& extra : std::vector<std::vector<std::string>>{
           {"--worker-listen", "0.0.0.0:0"},
           {"--worker-listen", "[::]:0"},
           {"--worker-listen", "127.0.0.1:0", "--worker-listen", "127.0.0.1:0"},
           {"--worker-listen", ""},
           {"--worker-listen"},
           {"--worker-listen", "--help"},
           {"--worker-listen", "[::1]0"},
           {"--worker-listen", "127.0.0.1:65536"}})
    refuses(configure(extra));
  refuses(daemon::ParseStartupOptions({"--journal", path, "--listen", "[::1]:36000",
                                       "--worker-listen", "[0:0:0:0:0:0:0:1]:36000"}));

  std::string scope_failures;
  for (const auto scope : {"[::1%]:0", "[::1%%1]:0", "[::1%1!]:0", "[::1%18446744073709551616]:0",
                           "[::1%smt_noif_148]:0"}) {
    const auto parsed = configure({"--worker-listen", scope});
    Require(parsed.ok, "scope refusal must use the startup error path, not the option parser");
    daemon::Phase1Composition scoped(parsed.config);
    std::string error;
    const bool accepted = scoped.Start(error);
    if (accepted || scoped.listen_port() != 0 || WorkerPort(scoped) != 0 ||
        error != "worker listen address is malformed") {
      scope_failures += "\n  " + std::string(scope) +
                        (accepted ? ": malformed scope opened a Worker listener"
                                  : ": wrong malformed scope startup error: " + error);
    }
    scoped.Stop();
  }
  Require(scope_failures.empty(), "malformed Worker scope cases failed:" + scope_failures);
  {
    daemon::Phase1Composition scoped(
        Parsed({"--journal", path, "--listen", "127.0.0.1:0", "--worker-listen", "[::1%1]:0"}));
    Started(scoped);
    Require(WorkerPort(scoped) != 0 &&
                Connects({worker::asio::ip::address_v6::loopback(), WorkerPort(scoped)}),
            "valid numeric Worker scope did not open a loopback listener");
    scoped.Stop();
  }

  daemon::Phase1Composition composition(correct.config);
  Hooks hook;
  hook.Arm("before_runner_producer");
  ObserveStartup(composition, hook);
  Pending started(hook, [&] {
    Started(composition);
    return Response{200, "HTTP/1.1", {}, {}, false, {}};
  });
  Require(hook.Wait("before_runner_producer"),
          "startup did not reach producer construction barrier");
  const auto port = WorkerPort(composition);
  Require(port != 0 && !Connects(Local(port)) && composition.listen_port() == 0,
          "a listener accepted before the runner producer was constructed");
  hook.Release("before_runner_producer");
  Status(started.Take(), 200, "startup after releasing producer barrier");
  Require(WorkerPort(composition) == port && composition.listen_port() != 0 &&
              composition.listen_port() != port && Connects(Local(port)),
          "ephemeral listeners were not distinct or bound port was replaced on listen");
  const auto worker_request = Request("POST", Path("running"), Body());
  Error(Wire(Local(composition.listen_port()), worker_request), 404, "request", "route_not_found");
  Error(Wire(Local(port), Request("GET", "/v1/health")), 404, "request", "route_not_found");
  Error(Wire(Local(composition.listen_port()), "POST " + Path("running") + " HTTP/1.1\r\n\r\n"),
        400, "request", "malformed_request");
  Error(Wire(Local(port), "GET /v1/health HTTP/1.1\r\n\r\n"), 400, "request", "malformed_request");
  composition.Stop();

  {
    worker::asio::io_context context;
    Tcp::acceptor free_port(context, Local(0));
    const auto fixed = free_port.local_endpoint().port();
    const auto options =
        Parsed({"--journal", path, "--listen", "127.0.0.1:" + std::to_string(fixed),
                "--worker-listen", "127.0.0.1:0"});
    daemon::Phase1Composition fixed_rest(options);
    Hooks startup;
    startup.Arm("before_runner_producer");
    ObserveStartup(fixed_rest, startup);
    free_port.close();
    Pending bound(startup, [&] {
      Started(fixed_rest);
      return Response{200, "HTTP/1.1", {}, {}, false, {}};
    });
    Require(startup.Wait("before_runner_producer"),
            "fixed REST startup missed the producer barrier");
    const auto worker_port = WorkerPort(fixed_rest);
    Require(worker_port != 0 && worker_port != fixed,
            "automatic Worker bind took the fixed REST port");
    // Check the reservation, not a chance collision in the kernel's ephemeral allocator.
    Tcp::acceptor probe(context, Tcp::v4());
    boost::system::error_code ec;
    ec = probe.bind(Local(fixed), ec);
    Require(ec == worker::asio::error::address_in_use || ec == worker::asio::error::access_denied,
            "fixed REST endpoint was not reserved before starting the runner");
    Require(!Connects(Local(fixed)) && !Connects(Local(worker_port)),
            "a bound endpoint listened before the runner producer was constructed");
    startup.Release("before_runner_producer");
    Status(bound.Take(), 200, "startup with fixed REST and automatic Worker ports");
    Require(fixed_rest.listen_port() == fixed && WorkerPort(fixed_rest) == worker_port &&
                Connects(Local(fixed)) && Connects(Local(worker_port)),
            "fixed REST and automatic Worker listeners did not both start on distinct ports");
    fixed_rest.Stop();
  }

  {
    worker::asio::io_context context;
    Tcp::acceptor free_port(context, Local(0));
    const auto fixed = free_port.local_endpoint().port();
    const auto options = Parsed({"--journal", path, "--listen", "127.0.0.1:0", "--worker-listen",
                                 "127.0.0.1:" + std::to_string(fixed)});
    daemon::Phase1Composition fixed_worker(options);
    Hooks startup;
    startup.Arm("before_rest_bind");
    startup.Arm("before_runner_producer");
    ObserveStartup(fixed_worker, startup);
    free_port.close();
    Pending bound(startup, [&] {
      Started(fixed_worker);
      return Response{200, "HTTP/1.1", {}, {}, false, {}};
    });
    Require(startup.Wait("before_rest_bind"), "startup missed the REST bind barrier");
    // Observe the order without waiting for a random port-0 collision.
    Tcp::acceptor probe(context, Tcp::v4());
    boost::system::error_code ec;
    ec = probe.bind(Local(fixed), ec);
    Require(ec == worker::asio::error::address_in_use || ec == worker::asio::error::access_denied,
            "fixed Worker endpoint was not reserved before automatic REST bind");
    startup.Release("before_rest_bind");
    Require(startup.Wait("before_runner_producer") && WorkerPort(fixed_worker) == fixed &&
                fixed_worker.listen_port() == 0 && !Connects(Local(fixed)),
            "fixed Worker endpoint was not bound-only before starting the runner");
    startup.Release("before_runner_producer");
    Status(bound.Take(), 200, "startup with fixed Worker and automatic REST ports");
    const auto rest_port = fixed_worker.listen_port();
    Require(WorkerPort(fixed_worker) == fixed && rest_port != 0 && rest_port != fixed &&
                Connects(Local(fixed)) && Connects(Local(rest_port)),
            "fixed Worker and automatic REST listeners did not both start on distinct ports");
    fixed_worker.Stop();
  }

  constexpr auto env = "SITOMETRON_WORKER_ENDPOINT";
  for (const auto& inherited :
       {std::optional<std::string>{}, std::optional<std::string>{"inherited"}}) {
    proc::Environment scoped(env, inherited);
    ChildFixture fixture("exit");
    daemon::Phase1Composition only_rest(fixture.Options(std::nullopt));
    Started(only_rest);
    Require(WorkerPort(only_rest) == 0, "Worker listener present without --worker-listen");
    Error(Wire(Local(only_rest.listen_port()), worker_request), 404, "request", "route_not_found");
    (void)CreateChild(only_rest);
    Require(only_rest.WaitForRunnerExitForTest() && only_rest.WaitForSupervisorIdleForTest(),
            "protocol-less child did not exit");
    Require(ReadJson(fixture.ReportPath()).at("worker_endpoint") ==
                (inherited ? Json(*inherited) : Json(nullptr)),
            "runner introduced or erased an environment value without a listener");
  }
}

void EndpointInEnvironment() {
  for (const auto& [option, host, inherited] :
       std::vector<std::tuple<std::string, std::string, std::optional<std::string>>>{
           {"127.0.0.1:0", "127.0.0.1", {}},
           {"[0:0:0:0:0:0:0:1]:0", "[::1]", {}},
           {"[::1%1]:0", "[::1]", "http://127.0.0.1:1"}}) {
    proc::Environment scoped("SITOMETRON_WORKER_ENDPOINT", inherited);
    ChildFixture fixture("exit");
    daemon::Phase1Composition composition(fixture.Options(option));
    Started(composition);
    const auto port = WorkerPort(composition);
    Require(port != 0, "bound Worker port was not reported");
    const auto id = CreateChild(composition);
    Require(composition.WaitForRunnerExitForTest() && composition.WaitForSupervisorIdleForTest(),
            "child did not publish its environment before exit");
    const auto observed = ReadJson(fixture.ReportPath());
    const auto value = "http://" + host + ":" + std::to_string(port);
    Require(observed.at("job_id") == id && observed.at("worker_endpoint") == value,
            "child endpoint was not canonical, bound, unscoped and overriding");
    const auto endpoint = worker::ParseEndpoint(value);
    Error(Wire(endpoint.socket,
               worker::Report{id, observed.at("worker_id"), {}}.Request(endpoint.authority)),
          409, "worker", "process_exited");
  }
}

void RealWorkerSendsBeforeExit() {
  constexpr auto before_snapshot = "before_initial_snapshot";
  constexpr auto process_exited_answer = "worker_answer:409:process_exited";
  ChildFixture fixture("worker-send-and-stop");
  Hooks hooks;
  daemon::Phase1Composition composition(fixture.Options("127.0.0.1:0"));
  ObserveStartup(composition, hooks);
  Started(composition);
  [[maybe_unused]] auto release_on_error =
      std::unique_ptr<Hooks, void (*)(Hooks*)>(&hooks, [](Hooks* active) { active->ReleaseAll(); });
  hooks.Arm(before_snapshot);
  hooks.Arm(process_exited_answer);
  const auto id = CreateChild(composition);
  Require(hooks.Wait(before_snapshot), "own Worker report did not reach the snapshot barrier");
  Require(composition.WaitForRunnerExitForTest() && composition.WaitForSupervisorIdleForTest(),
          "own Worker did not exit before its report's snapshot check");
  const auto view = composition.SnapshotJobsForTest({id});
  Require(view.size() == 1 && view.front().process_exit_confirmed &&
              ReadJson(fixture.ReportPath()).at("worker_cooperatively_stopped") == true,
          "test Worker did not issue its report and stop cooperatively before snapshot check");
  const auto turns = composition.writer_turn_count();
  hooks.Release(before_snapshot);
  Require(hooks.Wait(process_exited_answer), "original report did not resolve to process_exited");
  hooks.Release(process_exited_answer);
  Require(composition.writer_turn_count() == turns,
          "original report reached the writer after exit");
  composition.Stop();
}

void RealEntrypointWorkerJobSucceeds() {
#ifndef SITOMETRON_DAEMON_EXECUTABLE
  throw std::runtime_error("real sitometrond executable path was not configured");
#else
  proc::Control control;
  ChildFixture fixture("worker-completed", control.port());
  const auto journal_path = Text(fixture.directory.path() / "journal");
  const auto registry_path = Text(fixture.directory.path() / "registry.json");
  EntrypointProcess daemon(SITOMETRON_DAEMON_EXECUTABLE,
                           {"--journal", journal_path, "--listen", "127.0.0.1:0", "--worker-listen",
                            "127.0.0.1:0", "--applications", registry_path});
  const auto rest_port = EntrypointRestPort(daemon.ReadStartupLine());
  const auto created =
      Wire(Local(rest_port), Request("POST", "/v1/jobs", R"({"application_id":"worker-fixture"})"));
  Status(created, 202, "real sitometrond Worker create");
  const auto id = Json::parse(created.body).at("job_id").get<std::string>();
  const auto child = control.Ready();
  control.WorkerFinished(child);
  const auto observed = ReadJson(fixture.ReportPath());
  Require(observed.at("worker_acknowledged") == true,
          "real sitometrond Worker did not report its acknowledgment");
  const auto read = Wire(Local(rest_port), Request("GET", "/v1/jobs/" + id));
  Status(read, 200, "real sitometrond Worker Job read");
  const auto view = Json::parse(read.body);
  Require(view.at("job_id") == id && view.at("state") == "succeeded" &&
              view.at("outcome") == "succeeded" && view.at("terminal") == true,
          "real sitometrond did not expose the succeeded Worker outcome through /v1");
  Require(daemon.Stop() == 0, "real sitometrond did not stop after the Worker exited");
#endif
}

void SupervisorHeldWorker202() {
  proc::Control control;
  ChildFixture fixture("worker-completed", control.port());
  const auto options = fixture.Options("127.0.0.1:0");
  daemon::Phase1Composition composition(options);
  Hooks hooks;
  hooks.Arm("after_initial_snapshot", true, true);
  ObserveStartup(composition, hooks);
  Started(composition);
  Require(composition.ArmSupervisorBarrierForTest("after_decision", "terminal_outcome_committed"),
          "could not arm the production terminal-outcome supervisor barrier");
  const auto id = CreateChild(composition);
  const auto child = control.Ready();
  Require(hooks.Wait("after_initial_snapshot"),
          "production Worker running report did not reach its snapshot hook");
  hooks.Release("after_initial_snapshot");
  Require(composition.WaitForSupervisorBarrierForTest(),
          "production supervisor did not stop before terminal outcome commit");
  Require(hooks.WaitForVisits("after_initial_snapshot", 3),
          "identical terminal Worker report was not retried while 202 was pending");
  Require(composition.ReleaseSupervisorBarrierForTest(),
          "production terminal-outcome supervisor barrier did not release");
  control.WorkerFinished(child);
  Require(composition.WaitForRunnerExitForTest() && composition.WaitForSupervisorIdleForTest(),
          "production Worker did not finish after the 200 acknowledgment");
  const auto view = composition.SnapshotJobsForTest({id});
  Require(view.size() == 1 && view.front().state == core::JobState::kSucceeded &&
              !view.front().pending_worker_event_ack,
          "supervisor-held Worker retry did not finish at the acknowledged succeeded state");
  composition.Stop();
  std::size_t worker_records = 0;
  for (const auto& entry : std::filesystem::directory_iterator(options.journal_path)) {
    if (entry.path().extension() != ".ndjson") continue;
    std::ifstream input(entry.path(), std::ios::binary);
    std::string line;
    while (std::getline(input, line)) {
      const auto record = Json::parse(line);
      if (record.value("job_id", "") == id && record.value("event_type", "") == "worker_completed")
        ++worker_records;
    }
  }
  Require(worker_records == 1, "supervisor-held Worker retry appended a second Worker record");
}

void WorkerJobSucceeds() {
  proc::Environment inherited("SITOMETRON_WORKER_ENDPOINT", std::nullopt);
  for (const std::string mode : {"worker-completed", "worker-failed"}) {
    ChildFixture fixture(mode);
    const auto options = fixture.Options("127.0.0.1:0");
    std::string id;
    {
      daemon::Phase1Composition composition(options);
      Started(composition);
      id = CreateChild(composition);
      Require(composition.WaitForRunnerExitForTest() && composition.WaitForSupervisorIdleForTest(),
              "reporting Worker did not reach exit and cleanup");
      const auto read = Wire(Local(composition.listen_port()), Request("GET", "/v1/jobs/" + id));
      Status(read, 200, "production Job read");
      const auto view = Json::parse(read.body);
      const auto outcome = mode == "worker-completed" ? "succeeded" : "failed";
      Require(view.at("state") == outcome && view.at("outcome") == outcome &&
                  view.at("terminal") == true &&
                  ReadJson(fixture.ReportPath()).at("worker_acknowledged") == true,
              "Job did not reach its Worker-reported outcome with acknowledgment");
      composition.Stop();
    }
    const auto replayed = journal::ReplayJournal(journal::SystemFileSystem(), options.journal_path,
                                                 journal::ReplayOptions{options.max_jobs});
    Require(replayed.status == journal::ReplayStatus::kReplayed && replayed.jobs.size() == 1 &&
                replayed.unresolved.empty() && replayed.jobs[0].job_id.value == id &&
                replayed.jobs[0].process_exit_confirmed &&
                replayed.jobs[0].cleanup_status == core::CleanupStatus::kCompleted,
            "Worker Job exit or cleanup was not recorded durably");
  }
  SupervisorHeldWorker202();
  RealEntrypointWorkerJobSucceeds();
}

#endif
