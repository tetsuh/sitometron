#ifndef SITOMETRON_TEST_WORKER_V1_COMPOSITION_CHECKS_HPP_
#define SITOMETRON_TEST_WORKER_V1_COMPOSITION_CHECKS_HPP_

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

daemon::StartupConfig Parsed(const std::vector<std::string>& args) {
  const auto parsed = daemon::ParseStartupOptions(args);
  Require(parsed.ok, "production sitometrond refused valid --worker-listen: " + parsed.error);
  return parsed.config;
}

struct ChildFixture {
  explicit ChildFixture(std::string_view mode) {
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
    auto argv = Json::array({"--mode", mode, "--control-port", "", "--report", Text(ReportPath())});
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
    return Response{200, "HTTP/1.1", {}, {}};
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
      return Response{200, "HTTP/1.1", {}, {}};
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
      return Response{200, "HTTP/1.1", {}, {}};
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
}

#endif
