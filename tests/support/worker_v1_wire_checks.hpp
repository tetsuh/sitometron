#ifndef SITOMETRON_TEST_WORKER_V1_WIRE_CHECKS_HPP_
#define SITOMETRON_TEST_WORKER_V1_WIRE_CHECKS_HPP_

constexpr std::string_view k_continue = "HTTP/1.1 100 Continue\r\n\r\n";
constexpr std::string_view k_secret = "fixture-private-path-or-token-147";

template <typename Function>
void ExpectFailure(Function&& function, std::string_view label);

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

void ReadCompletedThenExpiry() {
  proc::Directory directory;
  Fixture fixture(directory.path());
  fixture.Prepare(true, true);
  constexpr std::string_view read_point = "read_complete_before_expiry";
  constexpr std::string_view next_read_point = "header_read_some";
  fixture.worker_hooks.Arm(read_point, false);
  const auto request = Request("POST", Path("running"), Body());
  const auto header_end = request.find("\r\n\r\n");
  Require(header_end != std::string::npos, "read-completes-then-expiry request lacks headers");
  worker::asio::io_context context;
  Tcp::socket socket(context);
  socket.connect(Local(fixture.worker_port));
  Write(socket, std::string_view(request).substr(0, header_end));
  Require(fixture.worker_hooks.Wait(read_point),
          "shared adapter did not expose the read-completes-then-expiry seam");
  fixture.worker_hooks.Arm(next_read_point);
  fixture.worker_hooks.Release(read_point);
  Require(fixture.worker_hooks.Wait(next_read_point),
          "read-completes-then-expiry did not arm the following read");
  Write(socket, std::string_view(request).substr(header_end));
  fixture.worker_hooks.Release(next_read_point);
  Error(Decode(ReadClose(socket)), 409, "worker", "process_exited");
}

Response ReceiveTimeout(Fixture& fixture, bool body, std::string_view outcome = {}) {
  const auto point = body ? "body_read_some" : "header_read_some";
  fixture.worker_hooks.Arm(point, false, true);
  const auto path = Path(outcome.empty() ? "running" : "outcome");
  const auto request = Request("POST", path, Body(outcome));
  const auto partial =
      body ? request.substr(0, request.size() - 1) : request.substr(0, request.find("\r\n\r\n"));
  Response result;
  {
    Pending held(
        fixture.worker_hooks, [&] { return fixture.Exchange(partial); }, {},
        [&] { fixture.worker_hooks.Disarm(point); });
    Require(fixture.worker_hooks.Wait(point),
            "shared adapter did not arm the requested receive timer");
    fixture.worker_hooks.Release(point);
    result = held.Take();
  }
  Require(!fixture.worker_hooks.Armed(point),
          "forced receive expiry remained armed after the partial exchange");
  return result;
}

Response DisconnectedReceiveTimeout(Fixture& fixture, bool body) {
  const auto point = body ? "body_read_some" : "header_read_some";
  fixture.worker_hooks.Arm(point, true, true);
  const auto path = Path("running");
  const auto request = Request("POST", path, Body());
  const auto partial =
      body ? request.substr(0, request.size() - 1) : request.substr(0, request.find("\r\n\r\n"));
  worker::asio::io_context context;
  Tcp::socket socket(context);
  try {
    socket.connect(Local(fixture.worker_port));
    Write(socket, partial);
    Require(fixture.worker_hooks.Wait(point),
            "disconnected forced-expiry control did not reach the receive seam");
    fixture.worker_hooks.Release(point);
    boost::system::error_code shutdown_error;
    socket.shutdown(Tcp::socket::shutdown_send, shutdown_error);
    Require(!shutdown_error,
            "short request send-side shutdown failed: " + shutdown_error.message());
    const auto response = Decode(ReadClose(socket));
    fixture.worker_hooks.Disarm(point);
    return response;
  } catch (...) {
    fixture.worker_hooks.ReleaseAll();
    fixture.worker_hooks.Disarm(point);
    throw;
  }
}

Response HeldValidRequest(Fixture& fixture) {
  constexpr std::string_view point = "header_read_some";
  fixture.worker_hooks.Arm(point);
  worker::asio::io_context context;
  Tcp::socket socket(context);
  try {
    socket.connect(Local(fixture.worker_port));
    Require(fixture.worker_hooks.Wait(point),
            "following valid request did not reach the header receive seam");
    Write(socket, Request("POST", Path("running"), Body()));
    fixture.worker_hooks.Release(point);
    const auto response = Decode(ReadClose(socket));
    fixture.worker_hooks.Disarm(point);
    return response;
  } catch (...) {
    fixture.worker_hooks.ReleaseAll();
    fixture.worker_hooks.Disarm(point);
    throw;
  }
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
  const auto value = worker::ParseStrictJson(response.body);
  const auto text = value.at("error").dump();
  for (const auto forbidden : {k_secret, std::string_view("/tmp/"), std::string_view("\\\\"),
                               std::string_view("system_error"), std::string_view("recorded_at"),
                               std::string_view("boost::")})
    Require(text.find(forbidden) == std::string::npos,
            "error details or message leaked internal data");
}

Response MakeAckFramingControl(std::string body, bool is_head = false) {
  Response response;
  response.status = 200;
  response.version = "HTTP/1.1";
  response.headers.emplace("content-type", "application/json");
  response.headers.emplace("content-length", std::to_string(body.size()));
  response.body = std::move(body);
  response.is_head = is_head;
  return response;
}

void ResponseJsonNegativeControls() {
  auto trailing = MakeAckFramingControl(R"({"acknowledged":true})");
  trailing.body.push_back('\0');
  trailing.body += "junk";
  trailing.headers.at("content-length") = std::to_string(trailing.body.size());
  ExpectFailure([&] { Ack(trailing, true); },
                "daemon response raw NUL and trailing junk negative control");

  auto duplicate = MakeAckFramingControl(R"({"acknowledged":true,"acknowledged":false})");
  ExpectFailure([&] { Ack(duplicate, true); },
                "daemon response duplicate acknowledgment key negative control");
}

void RawResponseFramingNegativeControls() {
  const std::string body =
      R"({"error":{"domain":"request","code":"malformed_request","message":"x","details":{}}})";
  const auto length = std::to_string(body.size());
  ExpectFailure(
      [&] {
        (void)Decode("HTTP/1.1 400 Bad Request\r\nContent-Length: " + length +
                     "\r\nContent-Length: " + std::to_string(body.size() + 1) + "\r\n\r\n" + body);
      },
      "raw conflicting Content-Length negative control");
  ExpectFailure(
      [&] {
        (void)Decode("HTTP/1.1 400 Bad Request\r\nContent-Length: " + length +
                     "\r\nTransfer-Encoding: chunked\r\n\r\n" + body);
      },
      "raw Content-Length and Transfer-Encoding negative control");
  ExpectFailure(
      [&] {
        (void)Decode("HTTP/1.1 400 Bad Request\r\nTransfer-Encoding: chunked\r\n\r\nZ\r\n" + body +
                     "\r\n0\r\n\r\n");
      },
      "raw malformed chunk negative control");
  ExpectFailure(
      [&] {
        (void)Decode(
            "HTTP/1.1 400 Bad Request\r\nTransfer-Encoding: "
            "chunked\r\n\r\n2;=bad\r\n{}\r\n0\r\n\r\n");
      },
      "raw malformed chunk extension negative control");
  ExpectFailure(
      [&] {
        (void)Decode(
            "HTTP/1.1 400 Bad Request\r\nTransfer-Encoding: "
            "chunked\r\n\r\n0\r\nBroken-Trailer\r\n\r\n");
      },
      "raw malformed trailer negative control");

  const std::string ack = R"({"acknowledged":true})";
  const auto get =
      "HTTP/1.1 405 Method Not Allowed\r\nAllow: POST\r\nContent-Type: "
      "application/json\r\nContent-Length: " +
      std::to_string(ack.size()) + "\r\n\r\n" + ack;
  const auto validated_get = Decode(get);
  const auto head =
      "HTTP/1.1 405 Method Not Allowed\r\nAllow: POST\r\nContent-Type: "
      "application/json\r\nContent-Length: " +
      std::to_string(ack.size() + 1) + "\r\n\r\n";
  ExpectFailure([&] { HeadMatches(Decode(head, true), validated_get); },
                "raw HEAD representation length negative control");
  ExpectFailure([&] { (void)Decode(head + ack, true); },
                "raw HEAD body-after-headers negative control");
  const auto raw_405 = [&](bool is_head, std::string_view allow = {}, std::string_view extra = {},
                           std::string_view content_type = "Content-Type: application/json\r\n") {
    std::string bytes = "HTTP/1.1 405 Method Not Allowed\r\n";
    bytes += allow;
    bytes += content_type;
    bytes += extra;
    bytes += "Content-Length: " + std::to_string(ack.size()) + "\r\n\r\n";
    if (!is_head) bytes += ack;
    return bytes;
  };
  const auto raw_non_head = Decode(raw_405(false, "Allow: POST\r\n"));
  const auto raw_head = Decode(raw_405(true, "Allow: POST\r\n"), true);
  HeadMatches(raw_head, raw_non_head);
  ExpectFailure(
      [&] {
        HeadMatches(Decode(raw_405(true, "Allow: POST\r\nAllow: GET\r\n"), true), raw_non_head);
      },
      "raw repeated mismatched Allow on HEAD negative control");
  ExpectFailure(
      [&] { HeadMatches(raw_head, Decode(raw_405(false, "Allow: POST\r\nAllow: GET\r\n"))); },
      "raw repeated mismatched Allow on non-HEAD negative control");
  ExpectFailure(
      [&] {
        HeadMatches(
            Decode(raw_405(true, "Allow: POST\r\n", "X-Extra: one\r\nX-Extra: two\r\n"), true),
            raw_non_head);
      },
      "raw extra repeated header on HEAD negative control");
  ExpectFailure(
      [&] {
        HeadMatches(raw_head,
                    Decode(raw_405(false, "Allow: POST\r\n", "X-Extra: one\r\nX-Extra: two\r\n")));
      },
      "raw extra repeated header on non-HEAD negative control");
  ExpectFailure([&] { HeadMatches(Decode(raw_405(true, "Allow: GET\r\n"), true), raw_non_head); },
                "raw wrong Allow on HEAD negative control");
  ExpectFailure([&] { HeadMatches(Decode(raw_405(true), true), raw_non_head); },
                "raw missing Allow on HEAD negative control");
  ExpectFailure([&] { HeadMatches(raw_head, Decode(raw_405(false, "Allow: GET\r\n"))); },
                "raw wrong Allow on non-HEAD negative control");
  ExpectFailure([&] { HeadMatches(raw_head, Decode(raw_405(false))); },
                "raw missing Allow on non-HEAD negative control");
  ExpectFailure(
      [&] {
        HeadMatches(
            Decode(raw_405(true, "Allow: POST\r\n", {},
                           "Content-Type: application/json\r\nContent-Type: text/plain\r\n"),
                   true),
            raw_non_head);
      },
      "raw repeated mismatched Content-Type on HEAD negative control");
  ExpectFailure(
      [&] {
        HeadMatches(
            raw_head,
            Decode(raw_405(false, "Allow: POST\r\n", {},
                           "Content-Type: application/json\r\nContent-Type: text/plain\r\n")));
      },
      "raw repeated mismatched Content-Type on non-HEAD negative control");
  ExpectFailure([&] { (void)Decode("HTTP/1.1 204 No Content\r\nContent-Length: 0\r\n\r\n"); },
                "raw 204 Content-Length negative control");
  ExpectFailure(
      [&] {
        (void)Decode("HTTP/1.1 204 No Content\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n");
      },
      "raw 204 Transfer-Encoding negative control");
}

void ResponseFramingNegativeControls() {
  const auto body = R"({"acknowledged":true})";
  auto overstated = MakeAckFramingControl(body);
  overstated.headers.at("content-length") = std::to_string(overstated.body.size() + 1);
  ExpectFailure([&] { Ack(overstated, true); }, "overstated Content-Length negative control");

  auto understated = MakeAckFramingControl(body);
  understated.headers.at("content-length") = std::to_string(understated.body.size() - 1);
  ExpectFailure([&] { Ack(understated, true); }, "understated Content-Length negative control");

  const auto make_head_pair = [&] {
    auto valid_non_head = MakeAckFramingControl(body);
    valid_non_head.status = 405;
    valid_non_head.headers.emplace("allow", "POST");
    auto valid_head = valid_non_head;
    valid_head.is_head = true;
    valid_head.body.clear();
    return std::pair{std::move(valid_head), std::move(valid_non_head)};
  };
  auto [valid_head, valid_non_head] = make_head_pair();
  HeadMatches(valid_head, valid_non_head);

  auto wrong_length_non_head = valid_non_head;
  wrong_length_non_head.headers.at("content-length") =
      std::to_string(wrong_length_non_head.body.size() + 1);
  ExpectFailure([&] { HeadMatches(valid_head, wrong_length_non_head); },
                "matching wrong HEAD and non-HEAD length negative control");

  auto chunked_non_head = valid_non_head;
  chunked_non_head.headers.erase("content-length");
  chunked_non_head.headers.emplace("transfer-encoding", "chunked");
  auto no_length_head = valid_head;
  no_length_head.headers.erase("content-length");
  ExpectFailure([&] { HeadMatches(no_length_head, chunked_non_head); },
                "HEAD without Content-Length against chunked non-HEAD negative control");
  auto chunked_head = no_length_head;
  chunked_head.headers.emplace("transfer-encoding", "chunked");
  ExpectFailure([&] { HeadMatches(chunked_head, chunked_non_head); },
                "chunked HEAD without Content-Length negative control");

  auto different_allow = valid_head;
  different_allow.headers.at("allow") = "GET";
  ExpectFailure([&] { HeadMatches(different_allow, valid_non_head); },
                "different Allow header negative control");
  auto different_content_type = valid_head;
  different_content_type.headers.at("content-type") = "text/plain";
  ExpectFailure([&] { HeadMatches(different_content_type, valid_non_head); },
                "different Content-Type header negative control");
  auto extra_head = valid_head;
  extra_head.headers.emplace("x-extra", "head");
  ExpectFailure([&] { HeadMatches(extra_head, valid_non_head); },
                "extra HEAD header negative control");
  auto extra_non_head = valid_non_head;
  extra_non_head.headers.emplace("x-extra", "non-head");
  ExpectFailure([&] { HeadMatches(valid_head, extra_non_head); },
                "extra non-HEAD header negative control");

  Response content_length_204;
  content_length_204.status = 204;
  content_length_204.version = "HTTP/1.1";
  content_length_204.headers.emplace("content-length", "0");
  ExpectFailure([&] { Running(content_length_204); }, "204 Content-Length negative control");

  Response transfer_encoding_204;
  transfer_encoding_204.status = 204;
  transfer_encoding_204.version = "HTTP/1.1";
  transfer_encoding_204.headers.emplace("transfer-encoding", "chunked");
  ExpectFailure([&] { Running(transfer_encoding_204); }, "204 Transfer-Encoding negative control");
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
  for (const bool body : {false, true}) {
    const auto timeout = ReceiveTimeout(fixture, body);
    Error(timeout, 408, "request", "request_timeout");
    NoLeak(timeout);
    const auto disconnected = DisconnectedReceiveTimeout(fixture, body);
    Require(disconnected.status != 408,
            "disconnected forced-expiry control unexpectedly produced HTTP 408");
    if (body) {
      Error(disconnected, 400, "request", "malformed_request");
      NoLeak(disconnected);
    } else {
      Require(disconnected.status == 0, "header-stage EOF unexpectedly produced a Worker response");
    }
  }
  Require(fixture.Counts() == counts, "a request refusal entered ingress or wrote the Journal");
  for (int i = 0; i < 2; ++i) Running(HeldValidRequest(fixture));
}

void EmptyWorkerJobIds(Fixture& fixture) {
  const auto counts = fixture.Counts();
  std::string failures;
  for (const std::string_view action : {"running", "outcome"}) {
    const auto path = "/worker/v1/jobs//" + std::string(action);
    const auto valid = Body(action == "outcome" ? "completed" : "");
    auto invalid = Json::parse(valid);
    invalid["worker_id"] = 5;
    const auto check = [&](std::string_view body, int status, std::string_view code) {
      try {
        const auto response = fixture.Exchange(Request("POST", path, std::string(body)));
        Error(response, status, "request", code);
        NoLeak(response);
      } catch (const std::exception& error) {
        failures += "\n  " + path + " (expected " + std::string(code) + "): " + error.what();
      }
    };
    check(valid, 400, "invalid_job_id");
    check(invalid.dump(), 422, "validation_failed");
    check("{", 400, "malformed_json");
  }
  Require(fixture.Counts() == counts, "an empty Job ID request entered ingress or the Journal");
  Require(failures.empty(), "empty Worker Job ID cases failed:" + failures);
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
  ResponseJsonNegativeControls();
  ResponseFramingNegativeControls();
  RawResponseFramingNegativeControls();
  RequestVectors(fixture);
  EmptyWorkerJobIds(fixture);
  ReadCompletedThenExpiry();
}

std::set<std::string> Strings(const Json& array) {
  const auto values = array.get<std::vector<std::string>>();
  std::set<std::string> result(values.begin(), values.end());
  Require(values.size() == result.size(), "OpenAPI list contains duplicate entries");
  return result;
}

std::set<std::string> ObjectKeys(const Json& object) {
  Require(object.is_object(), "expected an OpenAPI object");
  std::set<std::string> keys;
  for (const auto& field : object.items()) keys.insert(field.key());
  return keys;
}

void RequireStringDescription(const Json& object, std::string_view label) {
  if (object.contains("description"))
    Require(object.at("description").is_string(),
            std::string(label) + " description must be a string");
}

void CheckReferenceLayer(const Json& layer, std::string_view label) {
  if (!layer.contains("$ref")) return;
  Require(layer.at("$ref").is_string(), std::string(label) + " reference must be a string");
  RequireStringDescription(layer, label);
}

void RequireReferenceObject(const Json& layer, std::string_view label) {
  CheckReferenceLayer(layer, label);
  const auto keys = ObjectKeys(layer);
  Require(
      keys == std::set<std::string>{"$ref"} || keys == std::set<std::string>{"$ref", "description"},
      std::string(label) + " reference object has an unexpected keyword");
}

Json Deref(const Json& root, Json value) {
  for (int i = 0; i < 16; ++i) {
    CheckReferenceLayer(value, "OpenAPI");
    if (!value.contains("$ref")) return value;
    const auto ref = value.at("$ref").get<std::string>();
    Require(ref.starts_with("#/"), "OpenAPI reference must be local");
    value = root.at(Json::json_pointer(ref.substr(1)));
  }
  throw std::runtime_error("OpenAPI local reference cycle");
}

std::string EffectiveDescription(const Json& root, Json value) {
  std::optional<std::string> override;
  for (int i = 0; i < 16; ++i) {
    CheckReferenceLayer(value, "OpenAPI response");
    if (value.contains("description")) {
      Require(value.at("description").is_string(), "OpenAPI response description must be a string");
      if (!override) override = value.at("description").get<std::string>();
    }
    if (!value.contains("$ref")) {
      Require(value.contains("description"), "OpenAPI response lacks a description");
      return override.value_or(value.at("description").get<std::string>());
    }
    const auto ref = value.at("$ref").get<std::string>();
    Require(ref.starts_with("#/"), "OpenAPI reference must be local");
    value = root.at(Json::json_pointer(ref.substr(1)));
  }
  throw std::runtime_error("OpenAPI local reference cycle");
}

bool LabelTokenCharacter(char value) {
  return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z') ||
         (value >= '0' && value <= '9') || value == '_' || value == '-' || value == '.' ||
         value == '+' || value == '/';
}

std::set<std::string> ErrorLabels(std::string_view description) {
  std::set<std::string> labels;
  for (std::size_t slash = 0; slash < description.size(); ++slash) {
    if (description[slash] != '/') continue;
    std::size_t begin = slash;
    while (begin > 0 && LabelTokenCharacter(description[begin - 1])) --begin;
    std::size_t end = slash + 1;
    while (end < description.size() && LabelTokenCharacter(description[end])) ++end;
    std::string token(description.substr(begin, end - begin));
    while (!token.empty() && token.back() == '.') token.pop_back();
    if (token == "application/json") continue;
    const auto first_slash = token.find('/');
    if (first_slash == std::string::npos || first_slash == 0 || first_slash + 1 >= token.size() ||
        token[first_slash + 1] == '/')
      continue;
    if (token.find_first_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") ==
        std::string::npos)
      continue;
    labels.insert(std::move(token));
  }
  return labels;
}

template <typename Function>
void ExpectFailure(Function&& function, std::string_view label) {
  try {
    function();
  } catch (const std::exception&) {
    return;
  }
  throw std::runtime_error(std::string(label) + " unexpectedly passed");
}

Json JsonContentSchema(const Json& entry) {
  const auto keys = ObjectKeys(entry);
  Require(keys.contains("content") && std::ranges::all_of(keys,
                                                          [](const std::string& key) {
                                                            return key == "content" ||
                                                                   key == "description" ||
                                                                   key == "headers" ||
                                                                   key == "required";
                                                          }),
          "Worker content entry has an unexpected keyword");
  const auto& content = entry.at("content");
  Require(ObjectKeys(content) == std::set<std::string>{"application/json"},
          "Worker content must declare only application/json");
  const auto& media = content.at("application/json");
  Require(ObjectKeys(media) == std::set<std::string>{"schema"},
          "Worker media type must declare only its schema");
  return media.at("schema");
}

Json WorkerPathParameter(const Json& root, const Json& path, const Json& operation) {
  using ParameterKey = std::pair<std::string, std::string>;
  std::map<ParameterKey, Json> effective;
  for (const auto* level : {&path, &operation}) {
    const auto entries = level->value("parameters", Json::array());
    Require(entries.is_array(), "Worker parameters must be an array");
    std::set<ParameterKey> declared;
    for (const auto& entry : entries) {
      if (entry.contains("$ref"))
        Require(ObjectKeys(entry) == std::set<std::string>{"$ref"},
                "Worker parameter reference has an unexpected sibling");
      auto parameter = Deref(root, entry);
      Require(ObjectKeys(parameter) == std::set<std::string>{"in", "name", "required", "schema"},
              "Worker parameter has an unexpected keyword");
      const ParameterKey key{parameter.at("in").get<std::string>(),
                             parameter.at("name").get<std::string>()};
      Require(declared.insert(key).second, "duplicate Worker parameter at one level");
      effective.insert_or_assign(key, std::move(parameter));
    }
  }
  // An operation override does not hide other parameters inherited from its path item.
  const auto job = effective.find({"path", "job_id"});
  Require(effective.size() == 1 && job != effective.end(),
          "Worker route requires precisely one effective job_id path parameter");
  const auto& parameter = job->second;
  Require(parameter.at("required") == true, "Worker path parameter must be required");
  // OpenAPI defaults a path parameter to simple, with explode false for that style.
  Require(parameter.value("style", Json("simple")) == "simple" &&
              parameter.value("explode", Json(false)) == false,
          "Worker job_id must use simple serialization with explode false");
  return parameter.at("schema");
}

// Test-only evaluator for the validation vocabulary of this document. Fail closed if a new
// keyword appears, rather than treating negative samples as rejected by an untested constraint.
// Apply $ref and its siblings, and apply const and enum independently (JSON Schema 2020-12).
bool WorkerSchemaAccepts(const Json& root, const Json& schema, const Json& instance,
                         unsigned depth = 0) {
  Require(depth < 16, "Worker schema local reference cycle or excessive depth");
  if (schema.is_boolean()) return schema.get<bool>();
  constexpr std::string_view keywords[]{"$ref",          "type",       "maxLength",
                                        "pattern",       "const",      "enum",
                                        "required",      "properties", "additionalProperties",
                                        "maxProperties", "description"};
  for (const auto& key : ObjectKeys(schema)) {
    Require(std::ranges::find(keywords, key) != std::ranges::end(keywords),
            "unsupported Worker schema keyword: " + key);
  }
  if (schema.contains("$ref")) {
    const auto ref = schema.at("$ref").get<std::string>();
    Require(ref.starts_with("#/"), "Worker schema reference must be local");
    if (!WorkerSchemaAccepts(root, root.at(Json::json_pointer(ref.substr(1))), instance, depth + 1))
      return false;
  }
  if (schema.contains("type")) {
    const auto type = schema.at("type").get<std::string>();
    Require(type == "object" || type == "string" || type == "boolean",
            "unsupported Worker schema type: " + type);
    if ((type == "object" && !instance.is_object()) ||
        (type == "string" && !instance.is_string()) ||
        (type == "boolean" && !instance.is_boolean()))
      return false;
  }
  if (schema.contains("const") && instance != schema.at("const")) return false;
  if (schema.contains("enum")) {
    const auto& choices = schema.at("enum");
    Require(choices.is_array() && !choices.empty(), "Worker schema enum must not be empty");
    if (std::ranges::find(choices, instance) == choices.end()) return false;
  }
  if (schema.contains("maxLength") && instance.is_string() &&
      instance.get_ref<const std::string&>().size() > schema.at("maxLength").get<std::size_t>())
    return false;
  if (schema.contains("pattern") && instance.is_string() &&
      !std::regex_search(instance.get_ref<const std::string&>(),
                         std::regex(schema.at("pattern").get<std::string>())))
    return false;
  if (!instance.is_object()) return true;
  if (schema.contains("maxProperties") &&
      instance.size() > schema.at("maxProperties").get<std::size_t>())
    return false;
  if (schema.contains("required")) {
    for (const auto& field : Strings(schema.at("required"))) {
      if (!instance.contains(field)) return false;
    }
  }
  const auto properties = schema.value("properties", Json::object());
  for (const auto& field : instance.items()) {
    const auto property = properties.find(field.key());
    const auto rule =
        property != properties.end() ? *property : schema.value("additionalProperties", Json(true));
    if (!WorkerSchemaAccepts(root, rule, field.value(), depth + 1)) return false;
  }
  return true;
}

// In OpenAPI 3.1, a schema's $ref applies alongside local constraints. Inspect every
// layer, including property constraints added beside a reference (not just the final target).
using WorkerSchemaLayers = std::vector<const Json*>;

WorkerSchemaLayers WorkerLayers(const Json& root, const Json& schema) {
  WorkerSchemaLayers layers{&schema};
  while (layers.back()->contains("$ref")) {
    Require(layers.size() < 16, "Worker schema local reference cycle or excessive depth");
    CheckReferenceLayer(*layers.back(), "Worker schema");
    RequireStringDescription(*layers.back(), "Worker schema");
    const auto ref = layers.back()->at("$ref").get<std::string>();
    Require(ref.starts_with("#/"), "Worker schema reference must be local");
    layers.push_back(&root.at(Json::json_pointer(ref.substr(1))));
  }
  RequireStringDescription(*layers.back(), "Worker schema");
  return layers;
}

WorkerSchemaLayers WorkerFieldLayers(const Json& root, const WorkerSchemaLayers& layers,
                                     std::string_view field) {
  WorkerSchemaLayers result;
  for (const auto* layer : layers) {
    if (!layer->contains("properties")) continue;
    const auto& properties = layer->at("properties");
    const auto member = properties.find(std::string(field));
    if (member == properties.end()) continue;
    const auto member_layers = WorkerLayers(root, *member);
    result.insert(result.end(), member_layers.begin(), member_layers.end());
  }
  return result;
}

// Every request constraint is declared here, independent of the schema and of the instances
// below. Only a local $ref and a description may accompany the expected validation keywords.
// Check effective keywords across all layers, including each use-site and property schema.
void CheckRequestLanguage(const Json& root, const WorkerSchemaLayers& layers, const Json& expected,
                          const std::string& label) {
  std::set<std::string> seen;
  for (const auto* layer : layers) {
    if (*layer == true) continue;
    Require(layer->is_object(), label + " has a non-object constraint layer");
    CheckReferenceLayer(*layer, label);
    RequireStringDescription(*layer, label);
    for (const auto& entry : layer->items()) {
      const auto& key = entry.key();
      if (key == "$ref" || key == "description") continue;
      Require(expected.contains(key), label + " has unexpected validation keyword " + key);
      const auto& value = entry.value();
      const auto& wanted = expected.at(key);
      if (key == "properties") {
        for (const auto& property : ObjectKeys(value)) {
          Require(wanted.contains(property), label + " declares unexpected property " + property);
        }
      } else {
        const bool same = key == "required" || key == "enum" ? Strings(value) == Strings(wanted)
                                                             : value == wanted;
        Require(same, label + " has incorrect " + key);
      }
      seen.insert(key);
    }
    if (layer->contains("additionalProperties")) {
      // Closure applies to this layer's properties, not to the union through $ref.
      Require(layer->contains("properties") &&
                  ObjectKeys(layer->at("properties")) == ObjectKeys(expected.at("properties")),
              label + " closes an incorrect local property set");
    }
  }
  Require(seen == ObjectKeys(expected), label + " is missing validation keywords");
  if (!expected.contains("properties")) return;
  for (const auto& property : expected.at("properties").items()) {
    const auto& name = property.key();
    CheckRequestLanguage(root, WorkerFieldLayers(root, layers, name), property.value(),
                         label + "." + name);
  }
}

bool WorkerUnrestricted(const Json& root, const Json& schema) {
  for (const auto* layer : WorkerLayers(root, schema)) {
    if (*layer == true) continue;
    if (!layer->is_object()) return false;
    for (const auto& key : ObjectKeys(*layer)) {
      if (key != "$ref" && key != "description") return false;
    }
  }
  return true;
}

void CheckOpenWorkerObject(const Json& root, const WorkerSchemaLayers& layers,
                           std::initializer_list<std::string_view> known_fields,
                           std::string_view label) {
  bool typed_object = false;
  for (const auto* layer : layers) {
    if (*layer == true) continue;
    CheckReferenceLayer(*layer, label);
    RequireStringDescription(*layer, label);
    Require(layer->is_object() && !layer->contains("const") && !layer->contains("enum") &&
                !layer->contains("maxProperties"),
            std::string(label) + " must allow unrestricted extension members");
    if (layer->contains("type")) {
      Require(layer->at("type") == "object", std::string(label) + " must be an object");
      typed_object = true;
    }
    if (layer->contains("additionalProperties")) {
      Require(WorkerUnrestricted(root, layer->at("additionalProperties")),
              std::string(label) + " must allow unrestricted extension members");
    }
    if (!layer->contains("properties")) continue;
    for (const auto& field : layer->at("properties").items()) {
      if (std::ranges::find(known_fields, field.key()) == known_fields.end()) {
        Require(WorkerUnrestricted(root, field.value()),
                std::string(label) + " must allow unrestricted extension members");
      }
    }
  }
  Require(typed_object, std::string(label) + " must be an object");
}

void CheckWorkerErrorString(const Json& root, const WorkerSchemaLayers& error,
                            std::string_view field) {
  bool typed_string = false;
  const auto label = "Worker error " + std::string(field) + " must be an unrestricted string";
  for (const auto* layer : WorkerFieldLayers(root, error, field)) {
    if (*layer == true) continue;
    CheckReferenceLayer(*layer, label);
    RequireStringDescription(*layer, label);
    for (const auto& key : ObjectKeys(*layer)) {
      Require(key == "$ref" || key == "description" || key == "type", label);
    }
    if (!layer->contains("type")) continue;
    Require(layer->at("type") == "string", label);
    typed_string = true;
  }
  Require(typed_string, label);
}

struct WorkerSchemaVectors {
  std::vector<Json> valid;
  std::vector<Json> invalid;
};

void CheckWorkerInstances(const Json& root, const Json& schema, const WorkerSchemaVectors& vectors,
                          std::string_view label) {
  for (const auto& value : vectors.valid) {
    Require(WorkerSchemaAccepts(root, schema, value),
            std::string(label) + " rejects valid schema instance: " + value.dump());
  }
  for (const auto& value : vectors.invalid) {
    Require(!WorkerSchemaAccepts(root, schema, value),
            std::string(label) + " accepts invalid schema instance: " + value.dump());
  }
}

void CheckOpenApiVersion(const Json& doc) {
  Require(doc.contains("openapi") && doc.at("openapi").is_string() &&
              std::regex_match(doc.at("openapi").get_ref<const std::string&>(),
                               std::regex(R"(^3\.1\.[0-9]+$)")),
          "Worker OpenAPI version must be 3.1.<numeric patch>");
}

void CheckOpenApiRoot(const Json& doc) {
  Require(!doc.contains("security"), "Worker OpenAPI root must not declare security");
  constexpr std::string_view k_dialect = "https://spec.openapis.org/oas/3.1/dialect/base";
  if (doc.contains("jsonSchemaDialect"))
    Require(doc.at("jsonSchemaDialect").is_string() &&
                doc.at("jsonSchemaDialect").get<std::string>() == k_dialect,
            "Worker OpenAPI jsonSchemaDialect is not the expected value");
  std::set<std::string> operation_ids;
  std::size_t operations = 0;
  for (const auto& path : doc.at("paths").items()) {
    Require(path.value().is_object(), "Worker OpenAPI Path Item must be an object");
    for (const auto& operation : path.value().items()) {
      if (!operation.value().is_object() || !operation.value().contains("operationId")) continue;
      ++operations;
      const auto& operation_id = operation.value().at("operationId");
      Require(operation_id.is_string(), "Worker operationId must be a string");
      Require(operation_ids.insert(operation_id.get<std::string>()).second,
              "Worker operationId values must be unique");
    }
  }
  Require(operation_ids.size() == operations && operations == 2,
          "Worker OpenAPI operation inventory is not unique");
}

void OpenApiDescriptionNegativeControls(const Json& root) {
  Json request{{"type", "string"}, {"description", 1}};
  ExpectFailure(
      [&] {
        CheckRequestLanguage(root, WorkerSchemaLayers{&request}, Json{{"type", "string"}},
                             "request schema");
      },
      "request schema description negative control");

  Json envelope{{"type", "object"}, {"description", 1}};
  ExpectFailure(
      [&] { CheckOpenWorkerObject(root, WorkerSchemaLayers{&envelope}, {"error"}, "envelope"); },
      "error envelope description negative control");

  Json error{{"type", "object"},
             {"properties", {{"field", Json{{"type", "string"}, {"description", 1}}}}}};
  ExpectFailure([&] { CheckWorkerErrorString(root, WorkerSchemaLayers{&error}, "field"); },
                "error field description negative control");

  Json details{{"type", "object"}, {"maxProperties", 0}, {"description", 1}};
  ExpectFailure([&] { (void)WorkerLayers(root, details); }, "details description negative control");

  Json acknowledgment{{"type", "boolean"}, {"description", 1}};
  ExpectFailure([&] { (void)WorkerLayers(root, acknowledgment); },
                "acknowledgment field description negative control");

  Json allow{{"type", "string"}, {"description", 1}};
  ExpectFailure([&] { (void)WorkerLayers(root, allow); },
                "Allow schema description negative control");
}

Json ParseOpenApiTextRejectingDuplicates(std::string_view text) {
  return worker::ParseStrictJson(text);
}

Json ReadOpenApiJson(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  Require(static_cast<bool>(input), "cannot open " + Text(path));
  std::ostringstream text;
  text << input.rdbuf();
  return ParseOpenApiTextRejectingDuplicates(text.str());
}

Json ExpectedWorkerOpenApi() {
  constexpr std::string_view k_authority =
      "docs/adr/0017-let-a-worker-report-over-loopback-http-and-repeat-until-acknowledged.md";
  constexpr std::string_view k_worker_url = "http://127.0.0.1:{port}";
  constexpr std::string_view k_server_description =
      "Example authority only. Use the actual bound authority supplied in "
      "SITOMETRON_WORKER_ENDPOINT; IPv6 loopback is also supported.";
  constexpr std::string_view k_port_description =
      "Example only; there is no default Worker listener.";
  constexpr std::string_view k_info_description =
      "The optional Worker listener serves its own unauthenticated loopback HTTP/1.1 endpoint, not "
      "the External REST endpoint. Use SITOMETRON_WORKER_ENDPOINT as the base URL. The ADR is "
      "authoritative. The shared HTTP adapter enforces request syntax and early refusals before "
      "route, method, media type, size, body receive time, strict JSON, and validation. There are "
      "no query parameters. Validate the body before the path identifier. No framing or "
      "Content-Length: 0 means no body and malformed_json; a chunked body, even an empty one, "
      "requires a JSON media type first. The Worker repeats the identical terminal report until it "
      "is acknowledged, it receives a final response (a 4xx other than 408), or a cooperative stop "
      "ends repetition. See ADR-0017 §9 for the retry rules, including after 202, 408, any 5xx, or "
      "no complete final response. A report that needs a writer turn waits for that turn, "
      "including any turns admitted ahead of it. It never waits for capacity, another Job to "
      "finish, or acknowledgment authorization. Responses may add fields; clients ignore "
      "unfamiliar fields and use status for an unfamiliar error code.";

  Json worker_id = Json::object();
  worker_id["type"] = "string";
  worker_id["maxLength"] = 36;
  worker_id["pattern"] = "^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$";
  Json job_id = Json::object();
  job_id["type"] = "string";
  job_id["maxLength"] = 36;
  job_id["pattern"] = "^[0-9a-f]{8}-[0-9a-f]{4}-7[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$";
  Json worker_id_ref = Json::object();
  worker_id_ref["$ref"] = "#/components/schemas/WorkerId";
  Json error_envelope_ref = Json::object();
  error_envelope_ref["$ref"] = "#/components/schemas/ErrorEnvelope";
  Json job_parameter = Json::object();
  job_parameter["name"] = "job_id";
  job_parameter["in"] = "path";
  job_parameter["required"] = true;
  job_parameter["schema"] = job_id;
  Json error_details = Json::object();
  error_details["type"] = "object";
  error_details["maxProperties"] = 0;
  Json error_object = Json::object();
  error_object["type"] = "object";
  error_object["required"] = Json::array({"domain", "code", "message", "details"});
  error_object["properties"] = Json::object();
  error_object["properties"]["domain"] = Json{{"type", "string"}};
  error_object["properties"]["code"] = Json{{"type", "string"}};
  error_object["properties"]["message"] = Json::object();
  error_object["properties"]["message"]["type"] = "string";
  error_object["properties"]["message"]["description"] =
      "Human-readable text. Never a filesystem path, raw OS or library error, Journal record or "
      "secret.";
  error_object["properties"]["details"] = error_details;
  Json error_envelope = Json::object();
  error_envelope["type"] = "object";
  error_envelope["required"] = Json::array({"error"});
  error_envelope["properties"] = Json::object();
  error_envelope["properties"]["error"] = error_object;

  const auto json_content = [](const Json& schema) {
    return Json{{"content", Json{{"application/json", Json{{"schema", schema}}}}}};
  };
  const auto error_response = [&](std::string_view description) {
    auto response = json_content(error_envelope_ref);
    response["description"] = description;
    return response;
  };
  const auto response_ref = [](std::string_view name) {
    return Json{{"$ref", "#/components/responses/" + std::string(name)}};
  };

  Json responses;
  Json acknowledged_schema = Json::object();
  acknowledged_schema["type"] = "object";
  acknowledged_schema["required"] = Json::array({"acknowledged"});
  acknowledged_schema["properties"] = Json::object();
  acknowledged_schema["properties"]["acknowledged"] = Json::object();
  acknowledged_schema["properties"]["acknowledged"]["type"] = "boolean";
  acknowledged_schema["properties"]["acknowledged"]["const"] = true;
  responses["Acknowledged"] = json_content(acknowledged_schema);
  responses["Acknowledged"]["description"] =
      "The Worker may exit promptly. A live binding must have been authorized by the writer; a "
      "restored terminal binding counts after replay. A successfully recorded late report instead "
      "gets one best-effort acknowledgment.";
  Json recorded_schema = acknowledged_schema;
  recorded_schema["properties"]["acknowledged"]["const"] = false;
  responses["Recorded"] = json_content(recorded_schema);
  responses["Recorded"]["description"] =
      "Recorded but not acknowledged. Repeat the identical terminal report.";
  responses["BadRequest"] = error_response(
      "request/malformed_request (HTTP syntax or framing), request/malformed_json (missing body, "
      "or not exactly one strict UTF-8 JSON text; duplicate keys, raw NUL, a leading BOM, and lone "
      "surrogates are rejected), or request/invalid_job_id after a valid body.");
  responses["NotFound"] = error_response(
      "request/route_not_found (unknown route or query) or job/job_not_found (Job not resident).");
  responses["MethodNotAllowed"] = error_response(
      "request/method_not_allowed. HEAD has the same status and headers but has no body.");
  responses["MethodNotAllowed"]["headers"] = Json{
      {"Allow", Json{{"required", true}, {"schema", Json{{"type", "string"}, {"const", "POST"}}}}}};
  responses["Timeout"] = error_response("request/request_timeout while receiving the request.");
  responses["RunningConflict"] = error_response(
      "worker/worker_mismatch or worker/process_exited. Reducer refusals use the job domain and an "
      "ADR-0002 rejection reason such as job/event_not_allowed_in_state.");
  responses["Conflict"] = error_response(
      "worker/worker_mismatch, worker/process_exited, worker/running_not_reported, or "
      "worker/report_conflict. Reducer refusals use the job domain and an ADR-0002 rejection "
      "reason such as job/event_not_allowed_in_state.");
  responses["PayloadTooLarge"] = error_response("request/payload_too_large.");
  responses["TargetTooLong"] = error_response("request/target_too_long.");
  responses["UnsupportedMediaType"] =
      error_response("request/unsupported_media_type; a framed body requires application/json.");
  responses["ValidationFailed"] = error_response(
      "request/validation_failed: unknown or missing fields, wrong types, or values outside the "
      "allowed set.");
  responses["HeadersTooLarge"] = error_response("request/headers_too_large.");
  responses["Internal"] = error_response(
      "service/internal. For the outcome operation only, this error can follow a recorded report "
      "if the post-commit read failed.");
  responses["NotImplemented"] =
      error_response("request/not_implemented for an unsupported transfer coding.");
  responses["Unavailable"] = error_response(
      "worker/launch_not_observed, service/service_failed, service/not_ready, or service/busy. "
      "Retry the same report; no particular next answer is promised. service_failed does not say "
      "whether the report was recorded.");

  const auto request_body = [&](std::string_view schema_name) {
    Json schema = Json::object();
    schema["$ref"] = "#/components/schemas/" + std::string(schema_name);
    Json media = Json::object();
    media["schema"] = schema;
    Json content = Json::object();
    content["application/json"] = media;
    Json body = Json::object();
    body["required"] = true;
    body["content"] = content;
    return body;
  };
  const auto common_errors = [&]() {
    return Json{
        {"400", response_ref("BadRequest")},           {"404", response_ref("NotFound")},
        {"405", response_ref("MethodNotAllowed")},     {"408", response_ref("Timeout")},
        {"413", response_ref("PayloadTooLarge")},      {"414", response_ref("TargetTooLong")},
        {"415", response_ref("UnsupportedMediaType")}, {"422", response_ref("ValidationFailed")},
        {"431", response_ref("HeadersTooLarge")},      {"500", response_ref("Internal")},
        {"501", response_ref("NotImplemented")},       {"503", response_ref("Unavailable")}};
  };
  Json running_responses = common_errors();
  running_responses["204"] =
      Json{{"description",
            "Accepted, including a repetition while the committed Job is still running. No body."}};
  running_responses["409"] = response_ref("RunningConflict");
  Json outcome_responses = common_errors();
  outcome_responses["200"] = response_ref("Acknowledged");
  outcome_responses["202"] = response_ref("Recorded");
  outcome_responses["409"] = response_ref("Conflict");

  Json parameters = Json::array();
  parameters.push_back(Json{{"$ref", "#/components/parameters/JobId"}});
  Json running_operation = Json::object();
  running_operation["operationId"] = "reportWorkerRunning";
  running_operation["summary"] = "Report that the Worker is running";
  running_operation["parameters"] = parameters;
  running_operation["requestBody"] = request_body("RunningReport");
  running_operation["responses"] = running_responses;
  Json outcome_operation = Json::object();
  outcome_operation["operationId"] = "reportWorkerOutcome";
  outcome_operation["summary"] = "Report or repeat the Worker's terminal outcome";
  outcome_operation["description"] =
      "Repeat the same outcome, never its opposite. Report completed only after a 204 running "
      "response. A recorded report is not necessarily acknowledged. A normal committed report can "
      "receive process_exited if exit is confirmed before the answer's snapshot read. The single "
      "successfully normalized late report is answered 200, not established as a new binding.";
  outcome_operation["parameters"] = parameters;
  outcome_operation["requestBody"] = request_body("OutcomeReport");
  outcome_operation["responses"] = outcome_responses;

  Json running_path = Json::object();
  running_path["post"] = running_operation;
  Json outcome_path = Json::object();
  outcome_path["post"] = outcome_operation;
  Json running_report = Json::object();
  running_report["type"] = "object";
  running_report["additionalProperties"] = false;
  running_report["required"] = Json::array({"worker_id"});
  running_report["properties"] = Json::object();
  running_report["properties"]["worker_id"] = worker_id_ref;
  Json outcome_report = running_report;
  outcome_report["required"] = Json::array({"worker_id", "outcome"});
  outcome_report["properties"]["outcome"] = Json::object();
  outcome_report["properties"]["outcome"]["type"] = "string";
  outcome_report["properties"]["outcome"]["enum"] = Json::array({"completed", "failed"});
  Json schemas = Json::object();
  schemas["WorkerId"] = worker_id;
  schemas["RunningReport"] = running_report;
  schemas["OutcomeReport"] = outcome_report;
  schemas["ErrorEnvelope"] = error_envelope;
  Json expected = Json::object();
  expected["openapi"] = "3.1.0";
  expected["info"] = Json{{"title", "Sitometron Worker HTTP v1"},
                          {"version", "1"},
                          {"x-sitometron-status", "normative"},
                          {"x-sitometron-authority", Json::array({k_authority})},
                          {"description", k_info_description}};
  expected["servers"] = Json::array(
      {Json{{"url", k_worker_url},
            {"description", k_server_description},
            {"variables",
             Json{{"port", Json{{"default", "8081"}, {"description", k_port_description}}}}}}});
  expected["paths"] = Json::object();
  expected["paths"]["/worker/v1/jobs/{job_id}/running"] = running_path;
  expected["paths"]["/worker/v1/jobs/{job_id}/outcome"] = outcome_path;
  expected["components"] = Json::object();
  expected["components"]["parameters"]["JobId"] = job_parameter;
  expected["components"]["schemas"] = schemas;
  expected["components"]["responses"] = responses;
  return expected;
}

void OpenApiContract() {
  const auto path =
      std::filesystem::path(SITOMETRON_TEST_SOURCE_DIR) / "schemas/openapi/worker-v1.openapi.json";
  Require(std::filesystem::is_regular_file(path), "Worker HTTP v1 OpenAPI document does not exist");
  const auto doc = ReadOpenApiJson(path);
  const auto expected_document = ExpectedWorkerOpenApi();
  Require(doc == expected_document,
          "Worker OpenAPI document differs from the exact ADR expectation");
  ExpectFailure([&] { (void)ParseOpenApiTextRejectingDuplicates(R"({"nested":{"x":1,"x":2}})"); },
                "duplicate OpenAPI member negative control");
  ExpectFailure(
      [&] {
        (void)ParseOpenApiTextRejectingDuplicates(
            R"({"responses":{"400":{"description":"conflicting"},"400":{"$ref":"#/components/responses/BadRequest"}}})");
      },
      "conflicting duplicate 400 response negative control");
  std::string openapi_trailing_nul = R"({"valid":true})";
  openapi_trailing_nul.push_back('\0');
  openapi_trailing_nul += "junk";
  ExpectFailure([&] { (void)ParseOpenApiTextRejectingDuplicates(openapi_trailing_nul); },
                "OpenAPI raw NUL and trailing junk negative control");
  ExpectFailure(
      [&] {
        (void)ParseOpenApiTextRejectingDuplicates(R"({"acknowledged":true,"acknowledged":false})");
      },
      "duplicate acknowledgment key negative control");
  CheckOpenApiVersion(doc);
  const auto expected_label = std::set<std::string>{"request/malformed_request"};
  for (const auto candidate :
       {"request/malformed_requestV2", "service/EXTENDED", "SERVICE/extended"}) {
    ExpectFailure(
        [&] {
          Require(
              ErrorLabels("request/malformed_request " + std::string(candidate)) == expected_label,
              "OpenAPI error-label candidate was truncated or case-folded");
        },
        std::string("OpenAPI whole-token negative control: ") + candidate);
  }
  for (const auto invalid : {"3.1", "3.1.x", "3.2.0"}) {
    auto mutation = doc;
    mutation["openapi"] = invalid;
    ExpectFailure([&] { CheckOpenApiVersion(mutation); },
                  std::string("OpenAPI version negative control: ") + invalid);
  }
  CheckOpenApiRoot(doc);
  OpenApiDescriptionNegativeControls(doc);
  auto security_mutation = doc;
  security_mutation["security"] = Json::array();
  ExpectFailure([&] { CheckOpenApiRoot(security_mutation); },
                "OpenAPI root security negative control");
  auto dialect_mutation = doc;
  dialect_mutation["jsonSchemaDialect"] = "https://example.invalid/dialect";
  ExpectFailure([&] { CheckOpenApiRoot(dialect_mutation); },
                "OpenAPI root dialect negative control");
  auto operation_mutation = doc;
  operation_mutation["paths"]["/worker/v1/jobs/{job_id}/outcome"]["post"]["operationId"] =
      operation_mutation["paths"]["/worker/v1/jobs/{job_id}/running"]["post"]["operationId"];
  ExpectFailure([&] { CheckOpenApiRoot(operation_mutation); },
                "OpenAPI operationId uniqueness negative control");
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
  const Json job_language{
      {"type", "string"},
      {"maxLength", 36},
      {"pattern", "^[0-9a-f]{8}-[0-9a-f]{4}-7[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$"}};
  const Json worker_language{
      {"type", "string"},
      {"maxLength", 36},
      {"pattern", "^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$"}};
  const Json running_language{{"type", "object"},
                              {"additionalProperties", false},
                              {"required", Json::array({"worker_id"})},
                              {"properties", {{"worker_id", worker_language}}}};
  auto outcome_language = running_language;
  outcome_language["required"].push_back("outcome");
  outcome_language["properties"]["outcome"] = {{"type", "string"},
                                               {"enum", Json::array({"completed", "failed"})}};
  for (const bool terminal : {false, true}) {
    const auto& item = paths.at(terminal ? "/worker/v1/jobs/{job_id}/outcome"
                                         : "/worker/v1/jobs/{job_id}/running");
    // Require inline Path Items so the method and effective-parameter checks cannot
    // miss fields supplied by a reference. Schema Object references remain supported.
    Require(item.is_object() && !item.contains("$ref"),
            "Worker Path Item references are not supported");
    Require(ObjectKeys(item) == std::set<std::string>{"post"},
            "Worker Path Item has an unexpected keyword");
    const auto& operation = item.at("post");
    const auto operation_keys =
        terminal ? std::set<std::string>{"description", "operationId", "parameters",
                                         "requestBody", "responses",   "summary"}
                 : std::set<std::string>{"operationId", "parameters", "requestBody", "responses",
                                         "summary"};
    Require(ObjectKeys(operation) == operation_keys, "Worker operation has an unexpected keyword");
    const auto check_operation_strings = [&](const Json& candidate) {
      for (const auto field : {"summary", "operationId"})
        Require(candidate.at(field).is_string(),
                "Worker operation " + std::string(field) + " must be a string");
      if (terminal)
        Require(candidate.at("description").is_string(),
                "Worker operation description must be a string");
    };
    check_operation_strings(operation);
    for (const auto field : {"summary", "operationId"}) {
      auto mutation = operation;
      mutation[field] = 1;
      ExpectFailure([&] { check_operation_strings(mutation); },
                    std::string("operation string negative control: ") + field);
    }
    if (terminal) {
      auto mutation = operation;
      mutation["description"] = 1;
      ExpectFailure([&] { check_operation_strings(mutation); },
                    "operation string negative control: description");
    }
    const auto path_ref = WorkerPathParameter(doc, item, operation);
    CheckRequestLanguage(doc, WorkerLayers(doc, path_ref), job_language, "job_id");
    CheckWorkerInstances(
        doc, path_ref,
        {{retired::Job(1).value, retired::Job(2).value},
         {retired::Worker(1).value, retired::Job(1).value + "\n",
          "01890F3E-7b00-7abc-8abc-000000000001", "01890f3e-7b00-7abc-7abc-000000000001", 7}},
        "job_id");
    const auto request = Deref(doc, operation.at("requestBody"));
    auto request_reference_mutation = request.at("content").at("application/json").at("schema");
    request_reference_mutation["unexpected"] = true;
    ExpectFailure(
        [&] {
          CheckRequestLanguage(doc, WorkerLayers(doc, request_reference_mutation),
                               terminal ? outcome_language : running_language,
                               "request schema reference layer");
        },
        "request schema reference-layer negative control");
    Require(ObjectKeys(request) == std::set<std::string>{"content", "required"},
            "Worker request body has an unexpected keyword");
    Require(request.at("required") == true, "Worker request must have a body");
    const auto request_ref = JsonContentSchema(request);
    const auto* const request_label = terminal ? "outcome request" : "running request";
    CheckRequestLanguage(doc, WorkerLayers(doc, request_ref),
                         terminal ? outcome_language : running_language, request_label);
    const auto outcome = terminal ? "completed" : "";
    const auto body = Json::parse(Body(outcome));
    auto extra = body;
    extra["extension"] = true;
    WorkerSchemaVectors bodies{{body, Json::parse(Body(outcome, 2))},
                               {Json::array(), Json::object(), extra}};
    for (const Json& invalid_worker :
         {Json(retired::Job(1).value), Json(retired::Worker(1).value + "\n"),
          Json("550E8400-e29b-41d4-a716-000000000001"),
          Json("550e8400-e29b-71d4-a716-000000000001"), Json(4)}) {
      auto bad_worker = body;
      bad_worker["worker_id"] = invalid_worker;
      bodies.invalid.push_back(std::move(bad_worker));
    }
    if (terminal) {
      bodies.valid.push_back(Json::parse(Body("failed")));
      bodies.valid.push_back(Json::parse(Body("failed", 2)));
      bodies.invalid.push_back(Json::parse(Body("succeeded")));
      bodies.invalid.push_back(Json::parse(Body()));
      auto wrong_outcome_type = body;
      wrong_outcome_type["outcome"] = true;
      bodies.invalid.push_back(std::move(wrong_outcome_type));
    } else {
      bodies.invalid.push_back(Json::parse(Body("failed")));
    }
    CheckWorkerInstances(doc, request_ref, bodies, request_label);
    const auto& answers = operation.at("responses");
    std::set<std::string> statuses =
        terminal ? std::set<std::string>{"200", "202"} : std::set<std::string>{"204"};
    for (const auto& error : error_labels) statuses.emplace(error.first);
    Require(ObjectKeys(answers) == statuses, "Worker operation declares an incorrect status set");
    for (const auto status : {"400", "404", "405", "408", "409", "413", "414", "415", "422", "431",
                              "500", "501", "503"}) {
      const auto& answer_entry = answers.at(status);
      if (std::string_view(status) == "400") {
        auto error_reference_mutation = answer_entry;
        error_reference_mutation["content"] = Json::object();
        ExpectFailure(
            [&] { RequireReferenceObject(error_reference_mutation, "Worker error response"); },
            "error response reference-layer negative control");
      }
      if (std::string_view(status) == "405") {
        Require(ObjectKeys(answer_entry) == std::set<std::string>{"$ref"},
                "Worker error response reference has an unexpected sibling");
      } else {
        Require(ObjectKeys(answer_entry) == std::set<std::string>{"$ref"},
                "Worker error response reference has an unexpected sibling");
      }
      const auto answer = Deref(doc, answer_entry);
      const auto answer_keys = std::string_view(status) == "405"
                                   ? std::set<std::string>{"content", "description", "headers"}
                                   : std::set<std::string>{"content", "description"};
      Require(ObjectKeys(answer) == answer_keys, "Worker error response has an unexpected keyword");
      const auto error_ref = JsonContentSchema(answer);
      const auto err = Deref(doc, error_ref);
      const auto contents = Deref(doc, err.at("properties").at("error"));
      Require(Strings(err.at("required")) == std::set<std::string>{"error"} &&
                  Strings(contents.at("required")) ==
                      std::set<std::string>{"code", "details", "domain", "message"},
              "wrong Worker error envelope schema");
      const auto envelope_layers = WorkerLayers(doc, error_ref);
      const auto error_layers = WorkerFieldLayers(doc, envelope_layers, "error");
      CheckOpenWorkerObject(doc, envelope_layers, {"error"}, "Worker error envelope");
      CheckOpenWorkerObject(doc, error_layers, {"code", "details", "domain", "message"},
                            "Worker nested error object");
      for (const auto field : {"domain", "code", "message"})
        CheckWorkerErrorString(doc, error_layers, field);
      const auto& details_ref = contents.at("properties").at("details");
      const auto details_layers = WorkerLayers(doc, details_ref);
      const auto details = details_layers.back();
      Require(details->at("type") == "object" && details->at("maxProperties") == 0 &&
                  ObjectKeys(*details) == std::set<std::string>{"type", "maxProperties"},
              "Worker error details must be pinned to an empty object");
      auto details_pattern_mutation = *details;
      details_pattern_mutation["pattern"] = 7;
      ExpectFailure(
          [&] {
            Require(ObjectKeys(details_pattern_mutation) ==
                        std::set<std::string>{"type", "maxProperties"},
                    "Worker error details accepted an unexpected pattern keyword");
          },
          "ErrorEnvelope.details pattern negative control");
      const auto description = EffectiveDescription(doc, answer_entry);
      const auto documented = ErrorLabels(description);
      std::set<std::string> expected;
      for (const auto& [expected_status, label] : error_labels) {
        const bool terminal_only =
            label == "worker/running_not_reported" || label == "worker/report_conflict";
        if (status == expected_status && (terminal || !terminal_only)) expected.emplace(label);
      }
      if (std::string_view(status) == "400") {
        auto base_mutation = doc;
        base_mutation["components"]["responses"]["BadRequest"]["description"] =
            base_mutation["components"]["responses"]["BadRequest"]["description"]
                .get<std::string>() +
            " service/extended";
        ExpectFailure(
            [&] {
              Require(ErrorLabels(EffectiveDescription(base_mutation, answer_entry)) == expected,
                      "base response description accepted an unexpected error label");
            },
            "base-description negative control");
        auto local_mutation = answer_entry;
        local_mutation["description"] = description + " service/extended";
        ExpectFailure(
            [&] {
              Require(ErrorLabels(EffectiveDescription(doc, local_mutation)) == expected,
                      "local response description accepted an unexpected error label");
            },
            "local-description negative control");
        for (const auto suffix : {".v2", "+v2", "-EXTRA", "/V2"}) {
          auto base_token_mutation = doc;
          base_token_mutation["components"]["responses"]["BadRequest"]["description"] =
              base_token_mutation["components"]["responses"]["BadRequest"]["description"]
                  .get<std::string>() +
              " request/malformed_request" + suffix;
          ExpectFailure(
              [&] {
                Require(ErrorLabels(EffectiveDescription(base_token_mutation, answer_entry)) ==
                            expected,
                        "base response description accepted an extended error label token");
              },
              std::string("base-label-token negative control: ") + suffix);
          auto local_token_mutation = answer_entry;
          local_token_mutation["description"] = description + " request/malformed_request" + suffix;
          ExpectFailure(
              [&] {
                Require(ErrorLabels(EffectiveDescription(doc, local_token_mutation)) == expected,
                        "local response description accepted an extended error label token");
              },
              std::string("local-label-token negative control: ") + suffix);
        }
        for (const auto variant : {"-request/malformed_request", "request/malformed_request+",
                                   "request/malformed_request/", "request/malformed_request//V2"}) {
          auto base_boundary_mutation = doc;
          base_boundary_mutation["components"]["responses"]["BadRequest"]["description"] =
              base_boundary_mutation["components"]["responses"]["BadRequest"]["description"]
                  .get<std::string>() +
              " " + variant;
          ExpectFailure(
              [&] {
                Require(ErrorLabels(EffectiveDescription(base_boundary_mutation, answer_entry)) ==
                            expected,
                        "base response description accepted a boundary-ambiguous label");
              },
              std::string("base-label-boundary negative control: ") + variant);
          auto local_boundary_mutation = answer_entry;
          local_boundary_mutation["description"] = description + " " + variant;
          ExpectFailure(
              [&] {
                Require(ErrorLabels(EffectiveDescription(doc, local_boundary_mutation)) == expected,
                        "local response description accepted a boundary-ambiguous label");
              },
              std::string("local-label-boundary negative control: ") + variant);
        }
      }
      const auto route_status = std::string(terminal ? "outcome " : "running ") + status;
      Require(documented == expected, route_status + " declares an incorrect literal error set");
      const auto& label = *expected.begin();
      const auto delimiter = label.find('/');
      const Json error{{"domain", label.substr(0, delimiter)},
                       {"code", label.substr(delimiter + 1)},
                       {"message", "example"},
                       {"details", Json::object()}};
      const Json envelope{{"error", error}};
      auto nonempty_details = envelope;
      nonempty_details["error"]["details"]["extra"] = true;
      auto details_array = envelope;
      details_array["error"]["details"] = Json::array();
      auto missing_message = envelope;
      missing_message["error"].erase("message");
      auto extended_envelope = envelope;
      extended_envelope["future_top_level"] = Json::object({{"nested", false}});
      extended_envelope["error"]["future_error_field"] = Json::array({1, nullptr});
      WorkerSchemaVectors errors{
          {envelope, extended_envelope},
          {Json::object(), error, nonempty_details, details_array, missing_message}};
      for (const auto field : {"domain", "code", "message"}) {
        auto wrong_type = envelope;
        wrong_type["error"][field] = 1;
        errors.invalid.push_back(std::move(wrong_type));
      }
      CheckWorkerInstances(doc, error_ref, errors, route_status + " error");
      if (std::string_view(status) == "405") {
        const auto& headers = answer.at("headers");
        Require(ObjectKeys(headers) == std::set<std::string>{"Allow"},
                "Worker 405 must declare the Allow header");
        const auto allow = Deref(doc, headers.at("Allow"));
        Require(ObjectKeys(allow) == std::set<std::string>{"required", "schema"},
                "Worker 405 Allow Header Object must contain only required and schema");
        auto allow_mutation = allow;
        allow_mutation["content"] = Json::object();
        ExpectFailure(
            [&] {
              Require(ObjectKeys(allow_mutation) == std::set<std::string>{"required", "schema"},
                      "Worker 405 Allow Header Object must contain only required and schema");
            },
            "Allow Header Object negative control: content");
        allow_mutation = allow;
        allow_mutation["unexpected"] = true;
        ExpectFailure(
            [&] {
              Require(ObjectKeys(allow_mutation) == std::set<std::string>{"required", "schema"},
                      "Worker 405 Allow Header Object must contain only required and schema");
            },
            "Allow Header Object negative control: keyword");
        Require(allow.at("required") == true, "Worker 405 Allow header must be required");
        auto allow_required_mutation = allow;
        allow_required_mutation["required"] = Json::array({1});
        ExpectFailure(
            [&] {
              Require(allow_required_mutation.at("required") == true,
                      "Worker Allow header required must be true");
            },
            "405 Allow required negative control");
        RequireStringDescription(allow, "Worker Allow header");
        auto allow_description_mutation = allow;
        allow_description_mutation["description"] = 1;
        ExpectFailure(
            [&] { RequireStringDescription(allow_description_mutation, "Worker Allow header"); },
            "Allow description negative control");
        const auto allow_ref = allow.at("schema");
        (void)WorkerLayers(doc, allow_ref);
        const auto allow_schema = Deref(doc, allow_ref);
        Require(allow_schema.at("type") == "string" && allow_schema.at("const") == "POST",
                "Worker 405 Allow header must be exactly POST");
        CheckWorkerInstances(doc, allow_ref, {{"POST"}, {"GET", "POST, GET", true}}, "405 Allow");
      }
    }
    if (!terminal) {
      const auto success = Deref(doc, answers.at("204"));
      const auto check_success_description = [](const Json& answer) {
        Require(answer.at("description").is_string(),
                "Worker success response description must be a string");
      };
      Require(ObjectKeys(answers.at("204")) == std::set<std::string>{"description"} &&
                  !success.contains("content") && !answers.contains("200") &&
                  !answers.contains("202"),
              "running success must be a bodyless 204");
      check_success_description(success);
      auto mutation = success;
      mutation["description"] = 1;
      ExpectFailure([&] { check_success_description(mutation); },
                    "204 description negative control");
    } else {
      Require(!answers.contains("204"), "outcome must not advertise 204");
      for (const bool acknowledged : {false, true}) {
        const auto& answer_entry = answers.at(acknowledged ? "200" : "202");
        auto acknowledgment_reference_mutation = answer_entry;
        acknowledgment_reference_mutation["content"] = Json::object();
        ExpectFailure(
            [&] {
              RequireReferenceObject(acknowledgment_reference_mutation, "Worker acknowledgment");
            },
            acknowledged ? "200 response reference-layer negative control"
                         : "202 response reference-layer negative control");
        Require(ObjectKeys(answer_entry) == std::set<std::string>{"$ref"},
                "Worker acknowledgment response reference has an unexpected sibling");
        const auto answer = Deref(doc, answer_entry);
        Require(ObjectKeys(answer) == std::set<std::string>{"content", "description"},
                "Worker acknowledgment response has an unexpected keyword");
        Require(answer.at("description").is_string(),
                "Worker success response description must be a string");
        auto description_mutation = answer;
        description_mutation["description"] = 1;
        ExpectFailure(
            [&] {
              Require(description_mutation.at("description").is_string(),
                      "Worker success response description must be a string");
            },
            acknowledged ? "200 description negative control" : "202 description negative control");
        const auto ack_ref = JsonContentSchema(answer);
        const auto value = Deref(doc, ack_ref);
        const auto& ack_value_ref = value.at("properties").at("acknowledged");
        (void)WorkerLayers(doc, ack_value_ref);
        const auto ack = Deref(doc, ack_value_ref);
        Require(value.at("type") == "object" &&
                    Strings(value.at("required")).contains("acknowledged") &&
                    ack.at("type") == "boolean" &&
                    (ack.value("const", Json()) == acknowledged ||
                     ack.value("enum", Json()) == Json::array({acknowledged})),
                "ACK response code and boolean schema disagree");
        auto ack_required_mutation = value;
        ack_required_mutation["required"] = Json::array({1});
        ExpectFailure(
            [&] {
              Require(Strings(ack_required_mutation.at("required")).contains("acknowledged"),
                      "ACK required must contain acknowledged");
            },
            acknowledged ? "200 ACK required negative control"
                         : "202 ACK required negative control");
        CheckOpenWorkerObject(doc, WorkerLayers(doc, ack_ref), {"acknowledged"},
                              acknowledged ? "Worker 200 ACK" : "Worker 202 ACK");
        const Json plain{{"acknowledged", acknowledged}};
        const Json extended{{"acknowledged", acknowledged}, {"extension", 1}};
        const Json opposite{{"acknowledged", !acknowledged}};
        const Json string_value{{"acknowledged", acknowledged ? "true" : "false"}};
        CheckWorkerInstances(
            doc, ack_ref,
            {{plain, extended}, {Json::object(), Json::array(), opposite, string_value}},
            acknowledged ? "200 acknowledgment" : "202 acknowledgment");
      }
    }
  }
}

#endif
