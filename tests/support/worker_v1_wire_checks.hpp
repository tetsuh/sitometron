#ifndef SITOMETRON_TEST_WORKER_V1_WIRE_CHECKS_HPP_
#define SITOMETRON_TEST_WORKER_V1_WIRE_CHECKS_HPP_

constexpr std::string_view k_continue = "HTTP/1.1 100 Continue\r\n\r\n";
constexpr std::string_view k_secret = "fixture-private-path-or-token-147";

Response WithContinue(Tcp::endpoint endpoint, std::string_view request, bool expected) {
  worker::asio::io_context context;
  Tcp::socket socket(context);
  const auto headers = request.find("\r\n\r\n") + 4;
  socket.connect(endpoint);
  Write(socket, request.substr(0, headers));
  std::string first;
  worker::asio::read_until(socket, worker::asio::dynamic_buffer(first), "\r\n\r\n");
  const bool continued = first.starts_with(k_continue);
  Require(continued == expected, expected ? "valid Expect did not receive 100 Continue"
                                          : "invalid request received 100 Continue");
  if (!expected) return Decode(first + ReadClose(socket));
  Require(first == k_continue, "listener issued a final answer before receiving the body");
  Write(socket, request.substr(headers));
  return Decode(ReadClose(socket));
}

Response ReceiveTimeout(Fixture& fixture, bool body, std::string_view outcome = {}) {
  const auto point = body ? "body_receive" : "header_receive";
  fixture.worker_hooks.Arm(point, false);
  const auto path = Path(outcome.empty() ? "running" : "outcome");
  const auto request = Request("POST", path, Body(outcome));
  const auto partial =
      body ? request.substr(0, request.size() - 1) : request.substr(0, request.find("\r\n\r\n"));
  Pending held(fixture.worker_hooks, [&] { return fixture.Exchange(partial); });
  Require(fixture.worker_hooks.Wait(point),
          "shared adapter did not arm the requested receive timer");
  fixture.worker_hooks.Release(point);
  return held.Take();
}

struct WireCase {
  std::string request;
  int status;
  std::string_view code;
};

std::vector<WireCase> WireCases() {
  const auto run = Path("running");
  const auto end = Path("outcome");
  const auto bad = core::Uuid{"01890F3E-7b00-7abc-8abc-000000000001"};
  const auto line = "POST " + run + " HTTP/1.1\r\n";
  std::vector<WireCase> cases{
      {line + "\r\n", 400, "malformed_request"},
      {line + "Host: localhost\r\nHost: other\r\n\r\n", 400, "malformed_request"},
      {line + "Host: bad host\r\n\r\n", 400, "malformed_request"},
      {"POST " + run + " HTTP/1.1\nHost: localhost\n\n", 400, "malformed_request"},
      {"POST " + run + " HTTP/2.0\r\nHost: localhost\r\n\r\n", 400, "malformed_request"},
      {line + "Host: localhost\r\nTransfer-Encoding: gzip, chunked\r\n\r\n", 501,
       "not_implemented"},
      {line + "Host: localhost\r\nTransfer-Encoding: chunked\r\nContent-Length: 0\r\n\r\n", 400,
       "malformed_request"},
      {line + "Host: localhost\r\nTransfer-Encoding: chunked, chunked\r\n\r\n", 400,
       "malformed_request"},
      {line + "Host: localhost\r\nTransfer-Encoding: chunked, gzip\r\n\r\n", 400,
       "malformed_request"},
      {line + "Host: localhost\r\nTransfer-Encoding: chunked; x=y\r\n\r\n", 400,
       "malformed_request"},
      {line + "Host: localhost\r\nTransfer-Encoding: ,\r\n\r\n", 400, "malformed_json"},
      {"POST " + run + " HTTP/1.0\r\nTransfer-Encoding: chunked\r\n\r\n", 400, "malformed_request"},
      {"OPTIONS * HTTP/1.1\r\nHost: localhost\r\n\r\n", 404, "route_not_found"},
      {"CONNECT localhost:80 HTTP/1.1\r\nHost: localhost\r\n\r\n", 404, "route_not_found"},
      {Request("POST", run + "?extra", Body()), 404, "route_not_found"},
      {Request("POST", end + "?", Body("completed")), 404, "route_not_found"},
      {Request("POST", "/worker/v1/" + std::string(k_secret), Body()), 404, "route_not_found"},
      {Request("POST", "/" + std::string(9000, 'x')), 414, "target_too_long"},
      {Request("POST", "/" + std::string(17000, 'x')), 431, "headers_too_large"},
      {Request("POST", run, {}, {}, "X-Large: " + std::string(17000, 'x') + "\r\n"), 431,
       "headers_too_large"},
      {Request("POST", "/no-route", std::nullopt, {}, "Content-Length: 100000\r\n"), 404,
       "route_not_found"},
      {Request("GET", run, std::nullopt, {}, "Content-Length: 100000\r\n"), 405,
       "method_not_allowed"},
      {Request("POST", run, {}, {}, "Content-Length: 100000\r\n"), 415, "unsupported_media_type"},
      {Request("POST", run, {}, {}, "Content-Length: 100000\r\nContent-Type: application/json\r\n"),
       413, "payload_too_large"},
      {Request("POST", end, R"({"outcome":"completed"})"), 422, "validation_failed"},
      {Request("POST", end, Body()), 422, "validation_failed"},
      {Request("POST", end,
               Json{{"worker_id", retired::Worker(1).value}, {"outcome", true}}.dump()),
       422, "validation_failed"},
      {Request("POST", end, Body("cancelled")), 422, "validation_failed"},
  };
  // Every route has the same framing, target, media type, strict JSON, and identifier order.
  for (const auto& route : {std::string("running"), std::string("outcome")}) {
    const auto path = Path(route);
    const auto valid = Body(route == "running" ? "" : "completed");
    for (const auto method : {"GET", "OPTIONS", "PUT", "DELETE", "PATCH", "TRACE"})
      cases.push_back({Request(method, path, valid), 405, "method_not_allowed"});
    cases.push_back({Request("POST", path, valid, "text/plain"), 415, "unsupported_media_type"});
    cases.push_back({Request("POST", path, valid, ""), 415, "unsupported_media_type"});
    cases.push_back({Request("POST", Path(route, bad), valid), 400, "invalid_job_id"});
    for (const auto& wrong :
         {Json{{"worker_id", 3}}, Json{{"worker_id", nullptr}}, Json{{"worker_id", bad.value}},
          Json{{"worker_id", "550E8400-e29b-41d4-a716-000000000001"}},
          Json{{"worker_id", "550e8400-e29b-71d4-a716-000000000001"}}, Json{{"worker_id", ""}},
          Json::object()}) {
      auto body = wrong;
      if (route == "outcome") body["outcome"] = "completed";
      cases.push_back({Request("POST", path, body.dump()), 422, "validation_failed"});
    }
    auto wrong_type = Json::parse(valid);
    wrong_type["worker_id"] = 5;
    cases.push_back(
        {Request("POST", Path(route, bad), wrong_type.dump()), 422, "validation_failed"});
    for (const auto unknown : {"event_sequence", k_secret.data()}) {
      auto body = Json::parse(valid);
      body[unknown] = 1;
      cases.push_back({Request("POST", path, body.dump()), 422, "validation_failed"});
    }
    for (const auto& bad_json :
         {std::string("{"), valid + "x", valid + '\0', std::string("\xef\xbb\xbf") + valid,
          std::string("\"\xc0\xaf\""), std::string(R"("\ud800")"),
          std::string(R"({"nested":{"x":0,"\u0078":1}})")})
      cases.push_back({Request("POST", path, bad_json), 400, "malformed_json"});
    for (const auto media : {std::string_view{}, std::string_view("application/json")}) {
      const std::string ct = media.empty() ? "" : "Content-Type: application/json\r\n";
      cases.push_back({Request("POST", path, std::nullopt, media, ct), 400, "malformed_json"});
      cases.push_back({Request("POST", path, "", media), 400, "malformed_json"});
      cases.push_back(
          {Request("POST", path, std::nullopt, media, ct + "Transfer-Encoding: chunked\r\n") +
               "0\r\n\r\n",
           media.empty() ? 415 : 400, media.empty() ? "unsupported_media_type" : "malformed_json"});
    }
  }
  std::string framing(0, 'x');
  for (std::size_t i = 0; i < 16000; ++i) framing += "1\r\nx\r\n";
  cases.push_back({Request("POST", run, {}, {},
                           "Content-Type: application/json\r\nTransfer-Encoding: chunked\r\n") +
                       framing + "0\r\n\r\n",
                   413, "payload_too_large"});
  return cases;
}

void NoLeak(const Response& response) {
  const auto value = Json::parse(response.body);
  const auto text = value.at("error").dump();
  for (const auto forbidden : {k_secret, std::string_view("/tmp/"), std::string_view("\\\\"),
                               std::string_view("system_error"), std::string_view("recorded_at"),
                               std::string_view("boost::")})
    Require(text.find(forbidden) == std::string::npos,
            "error details or message leaked internal data");
}

void RequestVectors(Fixture& fixture) {
  const auto counts = fixture.Counts();
  for (const auto& v : WireCases()) {
    const auto response = fixture.Exchange(v.request);
    Error(response, v.status, "request", v.code);
    if (v.status == 405)
      Require(response.headers.at("allow") == "POST", "Allow must name POST only");
    NoLeak(response);
  }
  for (const bool body : {false, true})
    Error(ReceiveTimeout(fixture, body), 408, "request", "request_timeout");
  Require(fixture.Counts() == counts, "a request refusal entered ingress or wrote the Journal");
}

void RequestRules() {
  proc::Directory directory;
  Fixture fixture(directory.path());
  fixture.Prepare();
  // Controls also ensure an unimplemented Worker route cannot make all 404 vectors pass.
  const auto run = Path("running");
  auto high = Request("POST", run, Body());
  high.replace(high.find("HTTP/1.1"), 8, "HTTP/1.8");
  Running(fixture.Exchange("\r\n" + high));
  auto old = Request("POST", "http://localhost" + run, Body());
  old.replace(old.find("HTTP/1.1"), 8, "HTTP/1.0");
  Running(fixture.Exchange(old));
  const auto target = Local(fixture.worker_port);
  constexpr auto expect = "Expect: 100-continue\r\n";
  Running(WithContinue(target, Request("POST", run, Body(), "application/json", expect), true));
  for (const auto& [req, status, code] : std::vector<WireCase>{
           {Request("POST", "/invalid", Body(), "application/json", expect), 404,
            "route_not_found"},
           {Request("GET", run, Body(), "application/json", expect), 405, "method_not_allowed"},
           {Request("POST", run, Body(), "text/plain", expect), 415, "unsupported_media_type"},
           {Request("POST", run, {}, {},
                    "Content-Type: application/json\r\nContent-Length: 999999\r\nExpect: "
                    "100-continue\r\n"),
            413, "payload_too_large"}})
    Error(WithContinue(target, req, false), status, "request", code);
  RequestVectors(fixture);
}

std::set<std::string> Strings(const Json& array) {
  const auto values = array.get<std::vector<std::string>>();
  std::set<std::string> result(values.begin(), values.end());
  Require(values.size() == result.size(), "OpenAPI list contains duplicate entries");
  return result;
}

Json Deref(const Json& root, Json value) {
  for (int i = 0; i < 16; ++i) {
    if (!value.contains("$ref")) return value;
    const auto ref = value.at("$ref").get<std::string>();
    Require(ref.starts_with("#/"), "OpenAPI reference must be local");
    value = root.at(Json::json_pointer(ref.substr(1)));
  }
  throw std::runtime_error("OpenAPI local reference cycle");
}

void OpenApiContract() {
  const auto path =
      std::filesystem::path(SITOMETRON_TEST_SOURCE_DIR) / "schemas/openapi/worker-v1.openapi.json";
  Require(std::filesystem::is_regular_file(path), "Worker HTTP v1 OpenAPI document does not exist");
  const auto doc = ReadJson(path);
  Require(doc.at("openapi").get<std::string>().starts_with("3.1."), "expected OpenAPI 3.1");
  const auto& paths = doc.at("paths");
  Require(paths.is_object() && paths.size() == 2, "expected exactly two Worker HTTP v1 paths");
  constexpr std::pair<std::string_view, std::string_view> error_labels[] = {
      {"400", "request/malformed_request"},
      {"400", "request/malformed_json"},
      {"400", "request/invalid_job_id"},
      {"404", "request/route_not_found"},
      {"404", "job/job_not_found"},
      {"405", "request/method_not_allowed"},
      {"408", "request/request_timeout"},
      {"409", "worker/worker_mismatch"},
      {"409", "worker/process_exited"},
      {"409", "worker/running_not_reported"},
      {"409", "worker/report_conflict"},
      {"409", "job/event_not_allowed_in_state"},
      {"413", "request/payload_too_large"},
      {"414", "request/target_too_long"},
      {"415", "request/unsupported_media_type"},
      {"422", "request/validation_failed"},
      {"431", "request/headers_too_large"},
      {"500", "service/internal"},
      {"501", "request/not_implemented"},
      {"503", "worker/launch_not_observed"},
      {"503", "service/service_failed"},
      {"503", "service/not_ready"},
      {"503", "service/busy"}};
  const std::regex error_label(R"(\b(?:request|job|worker|service)/[a-z][a-z0-9_]*\b)");
  for (const bool terminal : {false, true}) {
    const auto& item = paths.at(terminal ? "/worker/v1/jobs/{job_id}/outcome"
                                         : "/worker/v1/jobs/{job_id}/running");
    for (const auto forbidden : {"get", "put", "head", "delete", "patch", "options", "trace"})
      Require(!item.contains(forbidden),
              "non-POST method must not be published for a Worker route");
    const auto& operation = item.at("post");
    const auto params = operation.value("parameters", item.value("parameters", Json::array()));
    Require(params.size() == 1, "Worker route requires exactly the job_id parameter");
    const auto param = Deref(doc, params.at(0));
    Require(
        param.at("name") == "job_id" && param.at("in") == "path" && param.at("required") == true,
        "Worker path parameter disagrees with ADR-0017");
    const auto path_schema = Deref(doc, param.at("schema"));
    const auto v7 = std::regex(path_schema.at("pattern").get<std::string>());
    Require(path_schema.at("type") == "string" && std::regex_match(retired::Job(1).value, v7) &&
                !std::regex_match(retired::Worker(1).value, v7) &&
                !std::regex_match(std::string("01890F3E-7b00-7abc-8abc-000000000001"), v7),
            "Worker job_id schema must be canonical lowercase UUIDv7");
    const auto request = Deref(doc, operation.at("requestBody"));
    Require(request.at("required") == true, "Worker request must have a body");
    const auto schema = Deref(doc, request.at("content").at("application/json").at("schema"));
    const auto fields = terminal ? std::set<std::string>{"worker_id", "outcome"}
                                 : std::set<std::string>{"worker_id"};
    Require(schema.at("type") == "object" && schema.at("additionalProperties") == false &&
                Strings(schema.at("required")) == fields &&
                schema.at("properties").size() == fields.size(),
            "wrong closed Worker request fields");
    const auto worker_id = Deref(doc, schema.at("properties").at("worker_id"));
    const auto v4 = std::regex(worker_id.at("pattern").get<std::string>());
    Require(worker_id.at("type") == "string" && std::regex_match(retired::Worker(1).value, v4) &&
                !std::regex_match(retired::Job(1).value, v4) &&
                !std::regex_match(std::string("550E8400-e29b-41d4-a716-000000000001"), v4),
            "worker_id schema must be canonical lowercase UUIDv4");
    if (terminal) {
      const auto outcome = Deref(doc, schema.at("properties").at("outcome"));
      Require(outcome.at("type") == "string" &&
                  Strings(outcome.at("enum")) == std::set<std::string>{"completed", "failed"},
              "wrong outcome vocabulary");
    }
    const auto& answers = operation.at("responses");
    for (const auto status : {"400", "404", "405", "408", "409", "413", "414", "415", "422", "431",
                              "500", "501", "503"}) {
      const auto answer = Deref(doc, answers.at(status));
      const auto err = Deref(doc, answer.at("content").at("application/json").at("schema"));
      const auto contents = Deref(doc, err.at("properties").at("error"));
      Require(Strings(err.at("required")).contains("error") &&
                  Strings(contents.at("required")) ==
                      std::set<std::string>{"code", "details", "domain", "message"},
              "wrong Worker error envelope schema");
      const auto description = answer.at("description").get<std::string>();
      std::set<std::string, std::less<>> documented;
      for (auto match = std::sregex_iterator(description.begin(), description.end(), error_label);
           match != std::sregex_iterator{}; ++match)
        documented.insert(match->str());
      for (const auto& [expected_status, label] : error_labels) {
        Require(documented.contains(label) == (expected_status == status),
                std::string(terminal ? "outcome" : "running") + " response " + status +
                    " misdocuments " + std::string(label) + " (required under " +
                    std::string(expected_status) + ")");
      }
    }
    if (!terminal) {
      Require(!Deref(doc, answers.at("204")).contains("content") && !answers.contains("200") &&
                  !answers.contains("202"),
              "running success must be a bodyless 204");
    } else {
      Require(!answers.contains("204"), "outcome must not advertise 204");
      for (const bool acknowledged : {false, true}) {
        const auto answer = Deref(doc, answers.at(acknowledged ? "200" : "202"));
        const auto value = Deref(doc, answer.at("content").at("application/json").at("schema"));
        const auto ack = Deref(doc, value.at("properties").at("acknowledged"));
        Require(value.at("type") == "object" &&
                    Strings(value.at("required")).contains("acknowledged") &&
                    ack.at("type") == "boolean" &&
                    (ack.value("const", Json()) == acknowledged ||
                     ack.value("enum", Json()) == Json::array({acknowledged})),
                "ACK response code and boolean schema disagree");
      }
    }
  }
}

#endif
