// SPDX-License-Identifier: GPL-3.0-or-later
//
// The online client (runtime/online): its JSON, its requests through curl,
// signing in and sending Ranking Passwords, against a fake server.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "online/client.h"
#include "online/http.h"
#include "online/json.h"
#include "test_temp.h"

namespace fs = std::filesystem;
using namespace online;

namespace {

std::string read(const fs::path& path) {
  std::ifstream f(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

bool contains(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

// A fake OpenGP server: answers each request with `answer(request)`, and
// keeps the requests.
struct FakeServer {
  std::function<http::Response(const http::Request&)> answer;
  std::mutex mutex;
  std::vector<http::Request> requests;

  std::function<http::Response(const http::Request&, http::Cancel*)> transport() {
    return [this](const http::Request& r, http::Cancel*) {
      {
        std::lock_guard lock(mutex);
        requests.push_back(r);
      }
      return answer(r);
    };
  }
  std::vector<http::Request> sent(const std::string& path_end) {
    std::lock_guard lock(mutex);
    std::vector<http::Request> out;
    for (const http::Request& r : requests)
      if (r.url.size() >= path_end.size() && r.url.compare(r.url.size() - path_end.size(), path_end.size(), path_end) == 0)
        out.push_back(r);
    return out;
  }
};

std::string header(const http::Request& r, const std::string& name) {
  for (const std::string& h : r.headers)
    if (h.rfind(name + ": ", 0) == 0) return h.substr(name.size() + 2);
  return {};
}

struct Notices {
  std::mutex mutex;
  std::vector<std::pair<std::string, bool>> list;
  std::function<void(const std::string&, bool)> sink() {
    return [this](const std::string& m, bool problem) {
      std::lock_guard lock(mutex);
      list.emplace_back(m, problem);
    };
  }
  std::vector<std::pair<std::string, bool>> all() {
    std::lock_guard lock(mutex);
    return list;
  }
};

Config config(const fs::path& dir, FakeServer& server, Notices& notices) {
  Config c;
  c.server = "https://opengp.test/";
  c.state_path = (dir / "online.toml").string();
  c.board = "gp2";
  c.client = "OpenGP/1.2.3 (test; GGPE02)";
  c.course_name = [](int course) { return course == 12 ? std::string("Yoshi Park 1") : std::string(); };
  c.notify = notices.sink();
  c.transport = server.transport();
  c.retry_after = std::chrono::hours(1);
  c.poll_scale = 0;
  return c;
}

void write(const fs::path& path, const std::string& text) { std::ofstream(path, std::ios::binary) << text; }

const char* kSignedIn = "[session]\ntoken = \"ogp_secret\"\nname = \"Peach\"\n";

const char* kTaken =
    R"({"created":true,"entry":{"id":"e1","chart":{"game":"gp2","course":12,"direction":"normal","engine_class":1},)"
    R"("character":0,"kart":0,"time_ms":59743,"card_name":"AAAAA"},)"
    R"("standing":{"rank":1,"players":3,"best_time_ms":59743,"personal_best":true}})";

}  // namespace

TEST_CASE("JSON: the server's replies parse") {
  const auto v = json::parse(R"( {"status":"complete","session":{"token":"ogp_x","expires_at":1.8e12},
      "list":[1,-2.5,true,false,null,"a\"b\\c\/\u00e9\ud83d\ude00"],"empty":{},"none":[]} )");
  REQUIRE(v);
  CHECK((*v)["status"].string() == "complete");
  CHECK((*v)["session"]["token"].string() == "ogp_x");
  CHECK((*v)["session"]["expires_at"].number() == doctest::Approx(1.8e12));
  const auto& list = (*v)["list"].array();
  REQUIRE(list.size() == 6);
  CHECK(list[1].number() == -2.5);
  CHECK(list[2].boolean() == true);
  CHECK(list[4].is_null());
  CHECK(list[5].string() == "a\"b\\c/\xC3\xA9\xF0\x9F\x98\x80");
  CHECK((*v)["missing"]["deeper"].string("fallback") == "fallback");
  CHECK((*v)["status"].number(7) == 7);
  CHECK((*v)["empty"].type() == json::Value::Type::Object);
  CHECK((*v)["none"].array().empty());
}

TEST_CASE("JSON: what isn't JSON is refused") {
  for (const char* bad : {"", "{", "{\"a\":}", "[1,]", "{\"a\" 1}", "01x", "\"unterminated", "{\"a\":1} x",
                          "\"\\q\"", "tru", "-", "1.", "\"\x01\""})
    CHECK_MESSAGE(!json::parse(bad), bad);
  std::string deep(100, '[');
  CHECK(!json::parse(deep + std::string(100, ']')));
}

TEST_CASE("JSON: strings are quoted") {
  CHECK(json::quote("a\"b\\c\nd\x01") == "\"a\\\"b\\\\c\\nd\\u0001\"");
  CHECK(json::parse(json::quote("tab\there"))->string() == "tab\there");
}

TEST_CASE("PKCE: the S256 challenge is base64url(SHA-256(verifier))") {
  // From Python: base64.urlsafe_b64encode(hashlib.sha256(verifier).digest()) without the padding.
  CHECK(pkce_challenge("dBjftJeZ4CVP-mJ92K9n2NR-2fCJ7hTI-JC5Pq3UqfY") == "YKH8okO6Boy-1jhUDCmnJVSRFBorZqyIDvROLuegQhU");
  const unsigned char bytes[] = {0xFB, 0xFF, 0x00, 0x01};
  CHECK(base64url(bytes, 1) == "-w");
  CHECK(base64url(bytes, 2) == "-_8");
  CHECK(base64url(bytes, 3) == "-_8A");
  CHECK(base64url(bytes, 4) == "-_8AAQ");
}

TEST_CASE("race times read as the games show them") {
  CHECK(format_time(59743) == "0'59\"743");
  CHECK(format_time(61005) == "1'01\"005");
  CHECK(format_time(0) == "0'00\"000");
}

TEST_CASE("curl gets the request as a config, quoted") {
  http::Request r;
  r.method = "POST";
  r.url = "https://opengp.test/v1/x";
  r.headers = {"Authorization: Bearer ogp_\"quoted\""};
  r.body = "{\"password\":\"a\\\\b\"}";
  const std::string c = http::curl_config(r);
  CHECK(contains(c, "request = \"POST\"\n"));
  CHECK(contains(c, "url = \"https://opengp.test/v1/x\"\n"));
  CHECK(contains(c, "header = \"Authorization: Bearer ogp_\\\"quoted\\\"\"\n"));
  CHECK(contains(c, "data-raw = \"{\\\"password\\\":\\\"a\\\\\\\\b\\\"}\"\n"));
  CHECK(contains(c, "write-out = \"\\n%{http_code}\"\n"));
}

TEST_CASE("curl's output becomes a response") {
  auto r = http::parse_curl_output(0, "{\"a\":1}\n201");
  CHECK(r.status == 201);
  CHECK(r.body == "{\"a\":1}");
  r = http::parse_curl_output(0, "line one\nline two\n404");
  CHECK(r.status == 404);
  CHECK(r.body == "line one\nline two");
  r = http::parse_curl_output(7, "curl: (7) Failed to connect\n000");
  CHECK(r.status == 0);
  CHECK(r.error == "the server can't be reached");
  r = http::parse_curl_output(-1, "");
  CHECK(r.status == 0);
  CHECK(!r.error.empty());
}

TEST_CASE("signing in: start, the browser, then the session on a later poll") {
  const fs::path dir = opengp_test::temp_dir("online_sign_in");
  FakeServer server;
  std::atomic<int> polls{0};
  server.answer = [&](const http::Request& r) -> http::Response {
    if (r.url == "https://opengp.test/v1")
      return {200, R"({"service":"opengp","features":{"sign_in":{"discord":true},"rankings":{"gp2":true}}})", {}};
    if (contains(r.url, "/v1/auth/discord/start"))
      return {201, R"({"login_id":"L1","authorize_url":"https://discord.test/authorize?x","expires_in":600,"poll_interval":2})", {}};
    if (contains(r.url, "/v1/auth/discord/poll")) {
      if (++polls < 3) return {200, R"({"status":"pending"})", {}};
      return {200, R"({"status":"complete","session":{"token":"ogp_new","expires_at":1},"account":{"display_name":"Mario"}})", {}};
    }
    return {404, "{}", {}};
  };
  Notices notices;
  Client client(config(dir, server, notices));
  CHECK(client.view().state == Client::State::SignedOut);
  client.sign_in();
  client.wait_idle();

  CHECK(client.view().state == Client::State::SignedIn);
  CHECK(client.view().name == "Mario");
  CHECK(client.take_browser_url() == "https://discord.test/authorize?x");
  CHECK(client.take_browser_url().empty());

  const auto start = server.sent("/v1/auth/discord/start");
  REQUIRE(start.size() == 1);
  const auto body = json::parse(start[0].body);
  REQUIRE(body);
  const std::string challenge = (*body)["code_challenge"].string();
  CHECK(challenge.size() == 43);
  CHECK((*body)["code_challenge_method"].string() == "S256");
  CHECK((*body)["client"].string() == "game");
  CHECK(header(start[0], "OpenGP-Client") == "OpenGP/1.2.3 (test; GGPE02)");
  CHECK(header(start[0], "Authorization").empty());

  // Every poll proves the sign-in with the verifier behind the challenge.
  const auto poll = server.sent("/v1/auth/discord/poll");
  REQUIRE(poll.size() == 3);
  const auto poll_body = json::parse(poll[0].body);
  CHECK((*poll_body)["login_id"].string() == "L1");
  CHECK(pkce_challenge((*poll_body)["code_verifier"].string()) == challenge);

  const std::string saved = read(dir / "online.toml");
  CHECK(contains(saved, "token = \"ogp_new\""));
  CHECK(contains(saved, "name = \"Mario\""));
#ifndef _WIN32
  struct stat st {};
  REQUIRE(stat((dir / "online.toml").string().c_str(), &st) == 0);
  CHECK((st.st_mode & 0777) == 0600);
#endif
  const auto n = notices.all();
  REQUIRE(n.size() == 1);
  CHECK(n[0].first == "Signed in to the Internet Ranking as Mario");
  CHECK(!n[0].second);
}

TEST_CASE("signing in stops when the server has it switched off, or Discord says no") {
  const fs::path dir = opengp_test::temp_dir("online_sign_in_refused");
  FakeServer server;
  bool open = false;
  server.answer = [&](const http::Request& r) -> http::Response {
    if (r.url == "https://opengp.test/v1")
      return {200, std::string(R"({"features":{"sign_in":{"discord":)") + (open ? "true" : "false") + "}}}", {}};
    if (contains(r.url, "/start")) return {201, R"({"login_id":"L","authorize_url":"u","expires_in":600,"poll_interval":1})", {}};
    return {200, R"({"status":"failed","reason":"cancelled"})", {}};
  };
  Notices notices;
  Client client(config(dir, server, notices));
  client.sign_in();
  client.wait_idle();
  CHECK(client.view().state == Client::State::SignedOut);
  CHECK(server.sent("/start").empty());

  open = true;
  client.sign_in();
  client.wait_idle();
  CHECK(client.view().state == Client::State::SignedOut);
  const auto n = notices.all();
  REQUIRE(n.size() == 2);
  CHECK(n[0].first == "Signing in isn't open on the OpenGP server yet");
  CHECK(n[1].first == "Signing in was cancelled in Discord");
  CHECK(!fs::exists(dir / "online.toml"));
}

TEST_CASE("cancelling while the last poll is on its way signs out, and ends the session it brought") {
  const fs::path dir = opengp_test::temp_dir("online_sign_in_cancelled_late");
  FakeServer server;
  Client* player = nullptr;
  server.answer = [&](const http::Request& r) -> http::Response {
    if (r.url == "https://opengp.test/v1") return {200, R"({"features":{"sign_in":{"discord":true}}})", {}};
    if (contains(r.url, "/start")) return {201, R"({"login_id":"L","authorize_url":"u","expires_in":600,"poll_interval":1})", {}};
    if (contains(r.url, "/poll")) {
      player->cancel_sign_in();  // pressed while this poll is on its way
      return {200, R"({"status":"complete","session":{"token":"ogp_late"},"account":{"display_name":"Mario"}})", {}};
    }
    if (contains(r.url, "/logout")) return {204, "", {}};
    return {404, "{}", {}};
  };
  Notices notices;
  Client client(config(dir, server, notices));
  player = &client;
  client.sign_in();
  client.wait_idle();
  CHECK(client.view().state == Client::State::SignedOut);
  CHECK(client.take_browser_url().empty());
  CHECK(!fs::exists(dir / "online.toml"));
  const auto logout = server.sent("/v1/auth/logout");
  REQUIRE(logout.size() == 1);
  CHECK(header(logout[0], "Authorization") == "Bearer ogp_late");
  CHECK(notices.all().empty());
}

TEST_CASE("a password is sent with the session, and the notice gives the place") {
  const fs::path dir = opengp_test::temp_dir("online_submit");
  write(dir / "online.toml", kSignedIn);
  FakeServer server;
  server.answer = [&](const http::Request&) { return http::Response{201, kTaken, {}}; };
  Notices notices;
  Client client(config(dir, server, notices));
  CHECK(client.view().state == Client::State::SignedIn);
  CHECK(client.view().name == "Peach");
  client.submit("mzkv7zjs48nssuzzujzxt7z66");
  client.wait_idle();

  const auto sent = server.sent("/v1/rankings/gp2/submissions");
  REQUIRE(sent.size() == 1);
  CHECK(sent[0].method == "POST");
  CHECK(header(sent[0], "Authorization") == "Bearer ogp_secret");
  CHECK(header(sent[0], "Content-Type") == "application/json");
  const auto body = json::parse(sent[0].body);
  CHECK((*body)["password"].string() == "mzkv7zjs48nssuzzujzxt7z66");
  CHECK((*body)["source"].string() == "opengp");
  const auto n = notices.all();
  REQUIRE(n.size() == 1);
  CHECK(n[0].first == "Internet Ranking: Yoshi Park 1 in 0'59\"743, 1st of 3 players");
  CHECK(client.view().pending == 0);
  CHECK(!contains(read(dir / "online.toml"), "mzkv7"));
}

TEST_CASE("a time that isn't the player's best says what the best is") {
  const fs::path dir = opengp_test::temp_dir("online_not_best");
  write(dir / "online.toml", kSignedIn);
  FakeServer server;
  server.answer = [&](const http::Request&) {
    return http::Response{201,
                          R"({"created":true,"entry":{"chart":{"course":3,"direction":"reverse"},"time_ms":62000},)"
                          R"("standing":{"rank":12,"players":40,"best_time_ms":61005,"personal_best":false}})",
                          {}};
  };
  Notices notices;
  Client client(config(dir, server, notices));
  client.submit("p1");
  client.wait_idle();
  const auto n = notices.all();
  REQUIRE(n.size() == 1);
  CHECK(n[0].first == "Internet Ranking: 1'02\"000, 12th of 40 players (your best is 1'01\"005)");
}

TEST_CASE("nothing is sent when signed out or with sending off") {
  const fs::path dir = opengp_test::temp_dir("online_not_sent");
  FakeServer server;
  server.answer = [&](const http::Request&) { return http::Response{201, kTaken, {}}; };
  Notices notices;
  {
    Client client(config(dir, server, notices));
    client.submit("p1");
    client.wait_idle();
  }
  write(dir / "online.toml", kSignedIn);
  Client client(config(dir, server, notices));
  client.set_sending(false);
  client.submit("p2");
  client.wait_idle();
  CHECK(server.requests.empty());
  CHECK(client.view().pending == 0);
}

TEST_CASE("a password the server can't take now waits, and goes at the next start") {
  const fs::path dir = opengp_test::temp_dir("online_offline");
  write(dir / "online.toml", kSignedIn);
  FakeServer server;
  server.answer = [&](const http::Request&) { return http::Response{0, {}, "the server can't be reached"}; };
  Notices notices;
  {
    Client client(config(dir, server, notices));
    client.submit("p1");
    client.wait_idle();
    client.submit("p2");
    client.submit("p1");  // the same password again: kept once
    client.wait_idle();
    CHECK(client.view().pending == 2);
  }
  const auto n = notices.all();
  REQUIRE(n.size() == 1);  // told once
  CHECK(n[0].second);
  CHECK(contains(n[0].first, "the server can't be reached"));
  CHECK(contains(read(dir / "online.toml"), "gp2 = [\"p1\", \"p2\"]"));

  server.answer = [&](const http::Request&) { return http::Response{201, kTaken, {}}; };
  Client client(config(dir, server, notices));
  client.wait_idle();
  CHECK(client.view().pending == 0);
  CHECK(server.sent("/submissions").size() == 4);  // p1 twice (offline), then p1 and p2
  CHECK(!contains(read(dir / "online.toml"), "[pending]"));
}

TEST_CASE("an unsent password is tried again after a while") {
  const fs::path dir = opengp_test::temp_dir("online_retry");
  write(dir / "online.toml", kSignedIn);
  FakeServer server;
  std::atomic<int> calls{0};
  server.answer = [&](const http::Request&) {
    return ++calls == 1 ? http::Response{503, R"({"error":{"code":"rankings_unavailable","message":"not yet"}})", {}}
                        : http::Response{201, kTaken, {}};
  };
  Notices notices;
  Config c = config(dir, server, notices);
  c.retry_after = std::chrono::milliseconds(50);
  Client client(c);
  client.submit("p1");
  for (int i = 0; i < 200 && client.view().pending; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  CHECK(client.view().pending == 0);
  CHECK(calls == 2);
}

TEST_CASE("refused passwords are dropped with the server's reason") {
  const fs::path dir = opengp_test::temp_dir("online_refused");
  write(dir / "online.toml", kSignedIn);
  FakeServer server;
  server.answer = [&](const http::Request&) {
    return http::Response{409, R"({"error":{"code":"password_used","message":"That password has already been entered by someone else."}})", {}};
  };
  Notices notices;
  Client client(config(dir, server, notices));
  client.submit("p1");
  client.wait_idle();
  CHECK(client.view().pending == 0);
  const auto n = notices.all();
  REQUIRE(n.size() == 1);
  CHECK(n[0].first == "The Internet Ranking didn't take your time: That password has already been entered by someone else.");
  CHECK(n[0].second);
}

TEST_CASE("a session the server has ended signs the player out, keeping the password") {
  const fs::path dir = opengp_test::temp_dir("online_401");
  write(dir / "online.toml", kSignedIn);
  FakeServer server;
  server.answer = [&](const http::Request&) { return http::Response{401, R"({"error":{"code":"unauthorized"}})", {}}; };
  Notices notices;
  Client client(config(dir, server, notices));
  client.submit("p1");
  client.wait_idle();
  CHECK(client.view().state == Client::State::SignedOut);
  CHECK(client.view().pending == 1);
  const std::string saved = read(dir / "online.toml");
  CHECK(!contains(saved, "ogp_secret"));
  CHECK(contains(saved, "gp2 = [\"p1\"]"));
}

TEST_CASE("signing out ends the session on the server and forgets unsent passwords") {
  const fs::path dir = opengp_test::temp_dir("online_sign_out");
  write(dir / "online.toml", std::string(kSignedIn) + "\n[pending]\ngp2 = [\"p1\"]\ngp1 = [\"other\"]\n");
  FakeServer server;
  server.answer = [&](const http::Request& r) {
    return contains(r.url, "/logout") ? http::Response{204, {}, {}} : http::Response{0, {}, "offline"};
  };
  Notices notices;
  Client client(config(dir, server, notices));
  client.wait_idle();  // p1 tried at start (offline)
  client.sign_out();
  CHECK(client.view().state == Client::State::SignedOut);
  client.wait_idle();
  const auto logout = server.sent("/v1/auth/logout");
  REQUIRE(logout.size() == 1);
  CHECK(header(logout[0], "Authorization") == "Bearer ogp_secret");
  const std::string saved = read(dir / "online.toml");
  CHECK(!contains(saved, "ogp_secret"));
  CHECK(!contains(saved, "\"p1\""));
  CHECK(contains(saved, "gp1 = [\"other\"]"));  // the other game's are left alone
}

// The real thing: curl, given the request on its standard input, against a
// server on this computer.
namespace {

using Socket = decltype(::socket(0, 0, 0));

void close_socket(Socket s) {
#ifdef _WIN32
  ::closesocket(s);
#else
  ::close(s);
#endif
}

class LocalServer {
 public:
  explicit LocalServer(std::string reply) : reply_(std::move(reply)) {
#ifdef _WIN32
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
#endif
    listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof(a);
    REQUIRE(::bind(listener_, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0);
    REQUIRE(::getsockname(listener_, reinterpret_cast<sockaddr*>(&a), &size) == 0);
    REQUIRE(::listen(listener_, 4) == 0);
    port_ = ntohs(a.sin_port);
    thread_ = std::thread([this] { serve(); });
  }
  ~LocalServer() {
    stop_ = true;
    thread_.join();
    close_socket(listener_);
  }
  std::string url(const std::string& path) const { return "http://127.0.0.1:" + std::to_string(port_) + path; }
  std::string request() {
    std::lock_guard lock(mutex_);
    return request_;
  }

 private:
  void serve() {
    while (!stop_) {
      fd_set readable;
      FD_ZERO(&readable);
      FD_SET(listener_, &readable);
      timeval wait{0, 20000};
      if (::select(static_cast<int>(listener_) + 1, &readable, nullptr, nullptr, &wait) <= 0) continue;
      const Socket s = ::accept(listener_, nullptr, nullptr);
      std::string request;
      char buffer[1024];
      std::size_t want = std::string::npos;
      while (want == std::string::npos || request.size() < want) {
        const auto n = ::recv(s, buffer, static_cast<int>(sizeof(buffer)), 0);
        if (n <= 0) break;
        request.append(buffer, static_cast<std::size_t>(n));
        const std::size_t end = request.find("\r\n\r\n");
        if (end != std::string::npos && want == std::string::npos) {
          std::size_t length = 0;
          const std::size_t at = request.find("Content-Length: ");
          if (at != std::string::npos && at < end) length = std::stoul(request.substr(at + 16));
          want = end + 4 + length;
        }
      }
      {
        std::lock_guard lock(mutex_);
        request_ = request;
      }
      ::send(s, reply_.data(), static_cast<int>(reply_.size()), 0);
      close_socket(s);
    }
  }

  std::string reply_;
  Socket listener_;
  unsigned short port_ = 0;
  std::atomic<bool> stop_{false};
  std::mutex mutex_;
  std::string request_;
  std::thread thread_;
};

}  // namespace

TEST_CASE("curl sends the request it's given and reads the answer") {
  const std::string body = R"({"created":true})";
  LocalServer server("HTTP/1.1 201 Created\r\nContent-Type: application/json\r\nContent-Length: " +
                     std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
  http::Request r;
  r.method = "POST";
  r.url = server.url("/v1/rankings/gp2/submissions");
  r.headers = {"Authorization: Bearer ogp_secret", "Content-Type: application/json"};
  r.body = R"({"password":"a\"b"})";
  const http::Response response = http::send(r);
  CHECK(response.error == "");
  CHECK(response.status == 201);
  CHECK(response.body == body);
  const std::string seen = server.request();
  CHECK(contains(seen, "POST /v1/rankings/gp2/submissions HTTP/1.1\r\n"));
  CHECK(contains(seen, "Authorization: Bearer ogp_secret\r\n"));
  CHECK(contains(seen, "\r\n\r\n{\"password\":\"a\\\"b\"}"));
}

TEST_CASE("curl with nothing to connect to gives no answer, and says why") {
  http::Request r;
  {
    LocalServer gone("");
    r.url = gone.url("/v1");
  }
  const http::Response response = http::send(r);
  CHECK(response.status == 0);
  CHECK(response.error == "the server can't be reached");
}

TEST_CASE("a cancelled request doesn't start") {
  http::Cancel cancel;
  cancel.cancel();
  http::Request r;
  r.url = "http://127.0.0.1:9/v1";
  const http::Response response = http::send(r, &cancel);
  CHECK(response.status == 0);
  CHECK(response.error == "cancelled");
}
