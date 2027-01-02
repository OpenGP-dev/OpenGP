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
#include "online/loopback.h"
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
  return c;
}

void write(const fs::path& path, const std::string& text) { std::ofstream(path, std::ios::binary) << text; }

const char* kSignedIn = "[session]\ntoken = \"ogp_secret\"\nname = \"Peach\"\n";

const char* kTaken =
    R"({"created":true,"entry":{"id":"e1","chart":{"game":"gp2","course":12,"direction":"normal","engine_class":1},)"
    R"("character":0,"kart":0,"time_ms":59743,"card_name":"AAAAA"},)"
    R"("standing":{"rank":1,"players":3,"best_time_ms":59743,"personal_best":true}})";

// The server's answer to /v1 with Discord sign-in open.
const char* kOpen = R"({"service":"opengp","features":{"sign_in":{"discord":true},"rankings":{"gp2":true}}})";

// The redirect_uri a sign-in's start sent.
std::string redirect_of(const http::Request& r) {
  const auto body = json::parse(r.body);
  return body ? (*body)["redirect_uri"].string() : std::string();
}

// "http://127.0.0.1:<port>" from a redirect_uri.
std::string origin_of(const std::string& url) { return url.substr(0, url.find('/', std::string("http://").size())); }

// The player's browser coming back to OpenGP's listener: a GET to `url`
// (http://127.0.0.1:<port>/...), giving the whole answer ("" if nothing
// listens there).
std::string browse(const std::string& url) {
  const std::string rest = url.substr(std::string("http://127.0.0.1:").size());
  const std::size_t slash = rest.find('/');
  const int port = std::stoi(rest.substr(0, slash));
  const std::string target = rest.substr(slash);
#ifdef _WIN32
  WSADATA data;
  WSAStartup(MAKEWORD(2, 2), &data);
#endif
  const auto s = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(static_cast<unsigned short>(port));
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  std::string answer;
  if (::connect(s, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0) {
    const std::string request = "GET " + target + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    ::send(s, request.data(), static_cast<int>(request.size()), 0);
    char buffer[1024];
    for (;;) {
      const auto n = ::recv(s, buffer, static_cast<int>(sizeof(buffer)), 0);
      if (n <= 0) break;
      answer.append(buffer, static_cast<std::size_t>(n));
    }
  }
#ifdef _WIN32
  ::closesocket(s);
#else
  ::close(s);
#endif
  return answer;
}

// Work on other threads during a test (the browser, a player pressing
// Cancel), joined by finish() or at the end.
struct Helpers {
  std::vector<std::thread> threads;
  std::mutex mutex;
  std::vector<std::string> answers;  // the browser's, in order

  void browse(std::vector<std::string> urls) {
    threads.emplace_back([this, urls] {
      for (const std::string& url : urls) {
        std::string answer = ::browse(url);
        std::lock_guard lock(mutex);
        answers.push_back(std::move(answer));
      }
    });
  }
  void later(std::chrono::milliseconds delay, std::function<void()> f) {
    threads.emplace_back([delay, f] {
      std::this_thread::sleep_for(delay);
      f();
    });
  }
  void finish() {
    for (std::thread& t : threads) t.join();
    threads.clear();
  }
  ~Helpers() { finish(); }
};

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

TEST_CASE("signing in: the browser comes back to OpenGP with a code, which becomes the session") {
  const fs::path dir = opengp_test::temp_dir("online_sign_in");
  FakeServer server;
  Helpers helpers;
  server.answer = [&](const http::Request& r) -> http::Response {
    if (r.url == "https://opengp.test/v1") return {200, kOpen, {}};
    if (contains(r.url, "/v1/auth/discord/start")) {
      helpers.browse({redirect_of(r) + "?code=C0DE-c0de_123&login_id=L1"});  // the player approves in Discord
      return {201, R"({"login_id":"L1","authorize_url":"https://discord.test/authorize?x","expires_in":600})", {}};
    }
    if (contains(r.url, "/v1/auth/token"))
      return {200, R"({"session":{"token":"ogp_new","expires_at":1},"account":{"display_name":"Mario"},"new_account":false})", {}};
    return {404, "{}", {}};
  };
  Notices notices;
  Client client(config(dir, server, notices));
  CHECK(client.view().state == Client::State::SignedOut);
  client.sign_in();
  client.wait_idle();
  helpers.finish();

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
  const std::string redirect = (*body)["redirect_uri"].string();
  CHECK(redirect.rfind("http://127.0.0.1:", 0) == 0);
  CHECK(redirect.size() > std::string("http://127.0.0.1:/callback").size());
  CHECK(redirect.compare(redirect.size() - 9, 9, "/callback") == 0);
  CHECK(header(start[0], "OpenGP-Client") == "OpenGP/1.2.3 (test; GGPE02)");
  CHECK(header(start[0], "Authorization").empty());

  // The browser was told it can close the tab.
  REQUIRE(helpers.answers.size() == 1);
  CHECK(helpers.answers[0].rfind("HTTP/1.1 200 OK\r\n", 0) == 0);
  CHECK(contains(helpers.answers[0], "You can close this tab"));

  // The code is traded with the verifier behind the challenge; nothing polls.
  const auto token = server.sent("/v1/auth/token");
  REQUIRE(token.size() == 1);
  const auto token_body = json::parse(token[0].body);
  REQUIRE(token_body);
  CHECK((*token_body)["code"].string() == "C0DE-c0de_123");
  CHECK(pkce_challenge((*token_body)["code_verifier"].string()) == challenge);
  CHECK(header(token[0], "Authorization").empty());
  CHECK(server.sent("/poll").empty());

  const std::string saved = read(dir / "online.toml");
  CHECK(contains(saved, "token = \"ogp_new\""));
  CHECK(contains(saved, "name = \"Mario\""));
  CHECK(!contains(saved, "C0DE"));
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
  Helpers helpers;
  bool open = false;
  server.answer = [&](const http::Request& r) -> http::Response {
    if (r.url == "https://opengp.test/v1")
      return {200, std::string(R"({"features":{"sign_in":{"discord":)") + (open ? "true" : "false") + "}}}", {}};
    if (contains(r.url, "/start")) {
      helpers.browse({redirect_of(r) + "?error=cancelled&login_id=L"});
      return {201, R"({"login_id":"L","authorize_url":"u","expires_in":600})", {}};
    }
    return {404, "{}", {}};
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
  helpers.finish();
  CHECK(client.view().state == Client::State::SignedOut);
  CHECK(server.sent("/token").empty());
  REQUIRE(helpers.answers.size() == 1);
  CHECK(contains(helpers.answers[0], "Sign-in cancelled"));
  const auto n = notices.all();
  REQUIRE(n.size() == 2);
  CHECK(n[0].first == "Signing in isn't open on the OpenGP server yet");
  CHECK(n[1].first == "Signing in was cancelled in Discord");
  CHECK(!fs::exists(dir / "online.toml"));
}

TEST_CASE("OpenGP's listener takes only this sign-in's way back") {
  const fs::path dir = opengp_test::temp_dir("online_sign_in_listener");
  FakeServer server;
  Helpers helpers;
  server.answer = [&](const http::Request& r) -> http::Response {
    if (r.url == "https://opengp.test/v1") return {200, kOpen, {}};
    if (contains(r.url, "/start")) {
      const std::string redirect = redirect_of(r);
      helpers.browse({origin_of(redirect) + "/favicon.ico", redirect + "?code=WRONG&login_id=SOMEONE_ELSES",
                      redirect + "?code=RIGHT&login_id=L1"});
      return {201, R"({"login_id":"L1","authorize_url":"u","expires_in":600})", {}};
    }
    if (contains(r.url, "/token")) return {200, R"({"session":{"token":"ogp_t"},"account":{"display_name":"Luigi"}})", {}};
    return {404, "{}", {}};
  };
  Notices notices;
  Client client(config(dir, server, notices));
  client.sign_in();
  client.wait_idle();
  helpers.finish();

  CHECK(client.view().state == Client::State::SignedIn);
  REQUIRE(helpers.answers.size() == 3);
  CHECK(helpers.answers[0].rfind("HTTP/1.1 404", 0) == 0);
  CHECK(helpers.answers[1].rfind("HTTP/1.1 400", 0) == 0);
  CHECK(helpers.answers[2].rfind("HTTP/1.1 200", 0) == 0);
  const auto token = server.sent("/token");
  REQUIRE(token.size() == 1);
  CHECK((*json::parse(token[0].body))["code"].string() == "RIGHT");
}

TEST_CASE("cancelling while OpenGP waits for the browser stops listening") {
  const fs::path dir = opengp_test::temp_dir("online_sign_in_cancelled");
  FakeServer server;
  Helpers helpers;
  Client* player = nullptr;
  std::string redirect;
  server.answer = [&](const http::Request& r) -> http::Response {
    if (r.url == "https://opengp.test/v1") return {200, kOpen, {}};
    if (contains(r.url, "/start")) {
      redirect = redirect_of(r);
      helpers.later(std::chrono::milliseconds(150), [&] { player->cancel_sign_in(); });
      return {201, R"({"login_id":"L","authorize_url":"u","expires_in":600})", {}};
    }
    return {404, "{}", {}};
  };
  Notices notices;
  Client client(config(dir, server, notices));
  player = &client;
  client.sign_in();
  client.wait_idle();
  helpers.finish();
  CHECK(client.view().state == Client::State::SignedOut);
  CHECK(client.take_browser_url().empty());
  CHECK(server.sent("/token").empty());
  CHECK(notices.all().empty());
  REQUIRE(!redirect.empty());
  CHECK(browse(redirect + "?code=late&login_id=L").empty());  // nothing listens any more
}

TEST_CASE("cancelling while the code is traded signs out, and ends the session it brought") {
  const fs::path dir = opengp_test::temp_dir("online_sign_in_cancelled_late");
  FakeServer server;
  Helpers helpers;
  Client* player = nullptr;
  server.answer = [&](const http::Request& r) -> http::Response {
    if (r.url == "https://opengp.test/v1") return {200, kOpen, {}};
    if (contains(r.url, "/start")) {
      helpers.browse({redirect_of(r) + "?code=C&login_id=L"});
      return {201, R"({"login_id":"L","authorize_url":"u","expires_in":600})", {}};
    }
    if (contains(r.url, "/token")) {
      player->cancel_sign_in();  // pressed while the code is on its way
      return {200, R"({"session":{"token":"ogp_late"},"account":{"display_name":"Mario"}})", {}};
    }
    if (contains(r.url, "/logout")) return {204, "", {}};
    return {404, "{}", {}};
  };
  Notices notices;
  Client client(config(dir, server, notices));
  player = &client;
  client.sign_in();
  client.wait_idle();
  helpers.finish();
  CHECK(client.view().state == Client::State::SignedOut);
  CHECK(client.take_browser_url().empty());
  CHECK(!fs::exists(dir / "online.toml"));
  const auto logout = server.sent("/v1/auth/logout");
  REQUIRE(logout.size() == 1);
  CHECK(header(logout[0], "Authorization") == "Bearer ogp_late");
  CHECK(notices.all().empty());
}

TEST_CASE("a sign-in nobody finishes in the browser runs out of time") {
  const fs::path dir = opengp_test::temp_dir("online_sign_in_expired");
  FakeServer server;
  server.answer = [&](const http::Request& r) -> http::Response {
    if (r.url == "https://opengp.test/v1") return {200, kOpen, {}};
    if (contains(r.url, "/start")) return {201, R"({"login_id":"L","authorize_url":"u","expires_in":0.2})", {}};
    return {404, "{}", {}};
  };
  Notices notices;
  Client client(config(dir, server, notices));
  client.sign_in();
  client.wait_idle();
  CHECK(client.view().state == Client::State::SignedOut);
  const auto n = notices.all();
  REQUIRE(n.size() == 1);
  CHECK(n[0].first == "Signing in took too long: try again from the menu");
}

TEST_CASE("the listener reads the browser's request") {
  const auto q = loopback::parse_query("code=a%2Bb+c&login_id=L1&empty=&flag&%zz=bad%2");
  CHECK(q.at("code") == "a+b c");
  CHECK(q.at("login_id") == "L1");
  CHECK(q.at("empty").empty());
  CHECK(q.at("flag").empty());
  CHECK(q.at("%zz") == "bad%2");

  CHECK(loopback::parse_request_line("GET /callback?x=1 HTTP/1.1\r\nHost: a\r\n\r\n") ==
        std::make_pair(std::string("/callback"), std::string("x=1")));
  CHECK(loopback::parse_request_line("GET /x HTTP/1.1\r\n") == std::make_pair(std::string("/x"), std::string()));
  CHECK(!loopback::parse_request_line("POST /callback HTTP/1.1\r\n"));
  CHECK(!loopback::parse_request_line(""));
}

TEST_CASE("the listener is on 127.0.0.1, and gives up when told to or at its deadline") {
  loopback::Listener listener;
  REQUIRE(listener.ok());
  CHECK(listener.redirect_uri().rfind("http://127.0.0.1:", 0) == 0);
  CHECK(!listener.wait("L", std::chrono::steady_clock::now() + std::chrono::seconds(30), [] { return true; }));
  const auto before = std::chrono::steady_clock::now();
  CHECK(!listener.wait("L", before + std::chrono::milliseconds(150), [] { return false; }));
  CHECK(std::chrono::steady_clock::now() - before < std::chrono::seconds(2));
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

TEST_CASE("batch curl output parses cleanly, resists delimiter spoofing, and handles mid-batch failures") {
  const std::string m = "__M__";
  const auto ok = http::parse_curl_batch_output(0, "{\"a\":1}\n" + m + "201:7\n{\"b\":2}\n" + m + "200:7\n", m, 2);
  REQUIRE(ok.size() == 2);
  CHECK(ok[0].status == 201);
  CHECK(ok[0].body == "{\"a\":1}");
  CHECK(ok[1].status == 200);
  CHECK(ok[1].body == "{\"b\":2}");

  // Hostile body containing the exact marker, fake trailers, binary NUL bytes,
  // empty body, and no trailing newline: right-to-left size_download framing
  // skips inside bodies without scanning them, so spoofing is impossible.
  const std::string hostile = std::string("a\0b\n", 4) + m + "201:1\nfake\n" + m + "999:0\n";
  const std::string wire = hostile + "\n" + m + "200:" + std::to_string(hostile.size()) + "\n" +
                           "\n" + m + "204:0\n" +
                           "no_nl\n" + m + "201:5\n";
  const auto parsed = http::parse_curl_batch_output(0, wire, m, 3);
  REQUIRE(parsed.size() == 3);
  CHECK(parsed[0].status == 200);
  CHECK(parsed[0].body == hostile);
  CHECK(parsed[1].status == 204);
  CHECK(parsed[1].body.empty());
  CHECK(parsed[2].status == 201);
  CHECK(parsed[2].body == "no_nl");

  // With fail-early, a partial body on the 3rd transfer keeps transfers 0..1 intact
  // and marks transfer 2 as failed.
  const auto partial =
      http::parse_curl_batch_output(18, "{\"a\":1}\n" + m + "201:7\n{\"b\":2}\n" + m + "201:7\npart\n" + m + "200:4\n", m, 5);
  REQUIRE(partial.size() == 3);
  CHECK(partial[0].status == 201);
  CHECK(partial[1].status == 201);
  CHECK(partial[2].status == 0);
  CHECK(!partial[2].error.empty());

  // Malformed or truncated trailer fails the whole chunk safely rather than returning misaligned data.
  const auto bad_len = http::parse_curl_batch_output(0, "abc\n" + m + "200:999\n", m, 1);
  REQUIRE(bad_len.size() == 1);
  CHECK(bad_len[0].status == 0);

  const auto bad_garbage = http::parse_curl_batch_output(0, "garbage without trailer", m, 1);
  REQUIRE(bad_garbage.size() == 1);
  CHECK(bad_garbage[0].status == 0);

  const auto failed_first = http::parse_curl_batch_output(7, "", m, 3);
  REQUIRE(failed_first.size() == 1);
  CHECK(failed_first[0].status == 0);
  CHECK(failed_first[0].error == "the server can't be reached");
}

TEST_CASE("http rejects header/config injection and NUL bytes") {
  auto check_rejected = [](http::Request r) {
    const http::Response resp = http::send(r);
    CHECK(resp.status == 0);
    CHECK(resp.error == "invalid request");
    const auto batch = http::send_batch({r, r});
    REQUIRE(batch.size() == 1);
    CHECK(batch[0].status == 0);
    CHECK(batch[0].error == "invalid request");
  };

  {
    http::Request r;
    r.method = "POST\r\n";
    r.url = "http://127.0.0.1:9/v1";
    check_rejected(r);
  }
  {
    http::Request r;
    r.url = "http://127.0.0.1:9/v1\r\nnext\r\nurl = \"http://evil\"";
    check_rejected(r);
  }
  {
    http::Request r;
    r.url = "http://127.0.0.1:9/v1";
    r.headers = {"Authorization: Bearer ok\r\nX-Injected: bad"};
    check_rejected(r);
  }
  {
    http::Request r;
    r.url = "http://127.0.0.1:9/v1";
    r.body = std::string("a\0b", 3);
    check_rejected(r);
  }
  {
    http::Request r;
    r.url = std::string("http://127.0.0.1:9/\0x", 21);
    check_rejected(r);
  }
}

TEST_CASE("draining a huge pending queue doesn't stall UI view() polling") {
  const fs::path dir = opengp_test::temp_dir("online_huge_queue");
  constexpr int kCount = 500;
  {
    std::ofstream f(dir / "online.toml", std::ios::binary);
    f << kSignedIn << "\n[pending]\ngp2 = [";
    for (int i = 0; i < kCount; ++i) f << (i ? ", " : "") << "\"pw_" << i << "\"";
    f << "]\n";
  }
  FakeServer server;
  server.answer = [&](const http::Request&) { return http::Response{201, kTaken, {}}; };
  Notices notices;
  Client client(config(dir, server, notices));

  std::atomic<bool> done{false};
  std::chrono::microseconds max_wait{0};
  int polls = 0;
  std::thread ui([&] {
    while (!done.load(std::memory_order_relaxed)) {
      const auto t0 = std::chrono::steady_clock::now();
      const auto v = client.view();
      const auto dt = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0);
      if (dt > max_wait) max_wait = dt;
      ++polls;
      (void)v;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });
  client.wait_idle();
  done.store(true, std::memory_order_relaxed);
  ui.join();

  CHECK(client.view().pending == 0);
  CHECK(server.sent("/submissions").size() == kCount);
  CHECK(!contains(read(dir / "online.toml"), "[pending]"));
  CHECK(polls > 0);
  // Previously blocked on F_FULLFSYNC (15-50+ ms); now lock-free with respect to disk I/O.
  CHECK(max_wait < std::chrono::milliseconds(20));
}

TEST_CASE("a transient error mid-drain flushes remaining unsent passwords to disk") {
  const fs::path dir = opengp_test::temp_dir("online_partial_drain");
  constexpr int kCount = 50;
  {
    std::ofstream f(dir / "online.toml", std::ios::binary);
    f << kSignedIn << "\n[pending]\ngp2 = [";
    for (int i = 0; i < kCount; ++i) f << (i ? ", " : "") << "\"p" << i << "\"";
    f << "]\n";
  }
  FakeServer server;
  std::atomic<int> calls{0};
  server.answer = [&](const http::Request&) {
    if (++calls <= 40) return http::Response{201, kTaken, {}};
    return http::Response{503, R"({"error":{"message":"busy"}})", {}};
  };
  Notices notices;
  Client client(config(dir, server, notices));
  client.wait_idle();

  CHECK(client.view().pending == 10);
  const std::string saved = read(dir / "online.toml");
  CHECK(!contains(saved, "\"p39\""));
  CHECK(contains(saved, "\"p40\""));
  CHECK(contains(saved, "\"p49\""));
}

TEST_CASE("sign_out during an active drain never lets a stale snapshot restore the token") {
  const fs::path dir = opengp_test::temp_dir("online_sign_out_race");
  {
    std::ofstream f(dir / "online.toml", std::ios::binary);
    f << kSignedIn << "\n[pending]\ngp2 = [";
    for (int i = 0; i < 80; ++i) f << (i ? ", " : "") << "\"r" << i << "\"";
    f << "]\n";
  }
  FakeServer server;
  std::atomic<int> calls{0};
  server.answer = [&](const http::Request& r) {
    if (contains(r.url, "/logout")) return http::Response{204, {}, {}};
    if (++calls == 10) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    return http::Response{201, kTaken, {}};
  };
  Notices notices;
  Client client(config(dir, server, notices));
  for (int i = 0; i < 200 && calls.load() < 10; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  client.sign_out();
  client.wait_idle();

  CHECK(client.view().state == Client::State::SignedOut);
  CHECK(client.view().pending == 0);
  const std::string saved = read(dir / "online.toml");
  CHECK(!contains(saved, "ogp_secret"));
  CHECK(!contains(saved, "[pending]"));
}

TEST_CASE("loopback listener cancels promptly with a silent speculative socket, and still takes real callbacks") {
  loopback::Listener listener;
  REQUIRE(listener.ok());
  const std::string uri = listener.redirect_uri();
  const std::string rest = uri.substr(std::string("http://127.0.0.1:").size());
  const int port = std::stoi(rest.substr(0, rest.find('/')));

  auto open_silent = [&] {
#ifdef _WIN32
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
#endif
    const Socket s = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(static_cast<unsigned short>(port));
    REQUIRE(::connect(s, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0);
    return s;
  };

  // Silent socket connected + cancel: must NOT hang for 2 seconds.
  {
    const Socket silent = open_silent();
    std::atomic<bool> stop{false};
    std::chrono::steady_clock::time_point cancelled_at;
    std::thread stopper([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
      cancelled_at = std::chrono::steady_clock::now();
      stop.store(true, std::memory_order_release);
    });
    const auto res = listener.wait("L1", std::chrono::steady_clock::now() + std::chrono::seconds(10),
                                   [&] { return stop.load(std::memory_order_acquire); });
    const auto elapsed = std::chrono::steady_clock::now() - cancelled_at;
    stopper.join();
    close_socket(silent);
    CHECK_FALSE(res.has_value());
    CHECK(elapsed < std::chrono::milliseconds(400));
  }

  // Silent speculative socket + real browser callback on a second connection: must NOT wait 2 seconds.
  {
    const Socket silent = open_silent();
    std::string browser_answer;
    std::thread browser([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
      browser_answer = browse(uri + "?code=FAST_OK&login_id=L2");
    });
    const auto t0 = std::chrono::steady_clock::now();
    const auto res =
        listener.wait("L2", t0 + std::chrono::seconds(10), [] { return false; });
    const auto elapsed = std::chrono::steady_clock::now() - t0;
    browser.join();
    close_socket(silent);
    REQUIRE(res.has_value());
    CHECK(res->at("code") == "FAST_OK");
    CHECK(contains(browser_answer, "200 OK"));
    CHECK(elapsed < std::chrono::milliseconds(800));
  }
}

namespace {

class BadConditionServer {
 public:
  enum class Mode { KeepAlive, Slow, DropMidBody, DropOnThird, Hang };

  explicit BadConditionServer(Mode mode) : mode_(mode) {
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
    REQUIRE(::listen(listener_, 8) == 0);
    port_ = ntohs(a.sin_port);
    thread_ = std::thread([this] { serve(); });
  }
  ~BadConditionServer() {
    stop_ = true;
    thread_.join();
    close_socket(listener_);
  }
  std::string url(const std::string& path) const { return "http://127.0.0.1:" + std::to_string(port_) + path; }
  int connections() const { return connections_.load(); }
  int requests() const { return requests_.load(); }

 private:
  void serve() {
    while (!stop_) {
      fd_set readable;
      FD_ZERO(&readable);
      FD_SET(listener_, &readable);
      timeval wait{0, 10000};
      if (::select(static_cast<int>(listener_) + 1, &readable, nullptr, nullptr, &wait) <= 0) continue;
      const Socket s = ::accept(listener_, nullptr, nullptr);
      ++connections_;
      if (mode_ == Mode::Hang) {
        while (!stop_) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        close_socket(s);
        continue;
      }
      int req_on_conn = 0;
      while (!stop_) {
        std::string req;
        char buf[1024];
        std::size_t want = std::string::npos;
        bool closed = false;
        while (want == std::string::npos || req.size() < want) {
          fd_set rfds;
          FD_ZERO(&rfds);
          FD_SET(s, &rfds);
          timeval rw{0, 100000};
          if (::select(static_cast<int>(s) + 1, &rfds, nullptr, nullptr, &rw) <= 0) {
            closed = true;
            break;
          }
          const auto n = ::recv(s, buf, static_cast<int>(sizeof(buf)), 0);
          if (n <= 0) {
            closed = true;
            break;
          }
          req.append(buf, static_cast<std::size_t>(n));
          const std::size_t end = req.find("\r\n\r\n");
          if (end != std::string::npos && want == std::string::npos) {
            std::size_t length = 0;
            std::size_t at = req.find("Content-Length: ");
            if (at == std::string::npos) at = req.find("content-length: ");
            if (at != std::string::npos && at < end) length = std::stoul(req.substr(at + 16));
            want = end + 4 + length;
          }
        }
        if (closed) break;
        ++requests_;
        ++req_on_conn;
        if (mode_ == Mode::Slow) {
          std::this_thread::sleep_for(std::chrono::milliseconds(200));
          const std::string body = R"({"slow":true})";
          const std::string resp = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) +
                                   "\r\nConnection: close\r\n\r\n" + body;
          ::send(s, resp.data(), static_cast<int>(resp.size()), 0);
          break;
        }
        if (mode_ == Mode::DropMidBody || (mode_ == Mode::DropOnThird && req_on_conn == 3)) {
          const std::string resp = "HTTP/1.1 200 OK\r\nContent-Length: 1000\r\nConnection: close\r\n\r\npartial_only";
          ::send(s, resp.data(), static_cast<int>(resp.size()), 0);
          break;
        }
        const std::string body = kTaken;
        const std::string resp = "HTTP/1.1 201 Created\r\nContent-Type: application/json\r\nContent-Length: " +
                                 std::to_string(body.size()) + "\r\nConnection: keep-alive\r\n\r\n" + body;
        ::send(s, resp.data(), static_cast<int>(resp.size()), 0);
      }
      close_socket(s);
    }
  }

  Mode mode_;
  Socket listener_;
  unsigned short port_ = 0;
  std::atomic<bool> stop_{false};
  std::atomic<int> connections_{0};
  std::atomic<int> requests_{0};
  std::thread thread_;
};

}  // namespace

TEST_CASE("http handles slow, dropped mid-body, hanging+cancelled, and keep-alive batch servers") {
  // Slow server succeeds.
  {
    BadConditionServer srv(BadConditionServer::Mode::Slow);
    http::Request r;
    r.url = srv.url("/slow");
    const http::Response resp = http::send(r);
    CHECK(resp.status == 200);
    CHECK(resp.body == R"({"slow":true})");
  }
  // Dropped mid-body fails cleanly.
  {
    BadConditionServer srv(BadConditionServer::Mode::DropMidBody);
    http::Request r;
    r.url = srv.url("/drop");
    const http::Response resp = http::send(r);
    CHECK(resp.status == 0);
    CHECK(!resp.error.empty());
  }
  // Hanging server cancels promptly.
  {
    BadConditionServer srv(BadConditionServer::Mode::Hang);
    http::Request r;
    r.url = srv.url("/hang");
    http::Cancel cancel;
    std::chrono::steady_clock::time_point cancelled_at;
    std::thread stopper([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      cancelled_at = std::chrono::steady_clock::now();
      cancel.cancel();
    });
    const http::Response resp = http::send(r, &cancel);
    const auto elapsed = std::chrono::steady_clock::now() - cancelled_at;
    stopper.join();
    CHECK(resp.status == 0);
    CHECK(resp.error == "cancelled");
    CHECK(elapsed < std::chrono::milliseconds(500));
  }
  // Batch keep-alive reuses one TCP connection across 10 requests.
  {
    BadConditionServer srv(BadConditionServer::Mode::KeepAlive);
    std::vector<http::Request> reqs;
    for (int i = 0; i < 10; ++i) {
      http::Request r;
      r.method = "POST";
      r.url = srv.url("/v1/rankings/gp2/submissions");
      r.headers = {"Authorization: Bearer ogp_secret", "Content-Type: application/json"};
      r.body = "{\"password\":\"b" + std::to_string(i) + "\",\"source\":\"opengp\"}";
      reqs.push_back(std::move(r));
    }
    const auto responses = http::send_batch(reqs);
    REQUIRE(responses.size() == 10);
    for (const auto& resp : responses) CHECK(resp.status == 201);
    CHECK(srv.connections() == 1);
  }
  // Batch mid-body drop on #3 preserves #1 and #2 and fails #3 cleanly.
  {
    BadConditionServer srv(BadConditionServer::Mode::DropOnThird);
    std::vector<http::Request> reqs;
    for (int i = 0; i < 5; ++i) {
      http::Request r;
      r.method = "POST";
      r.url = srv.url("/v1/rankings/gp2/submissions");
      r.body = "{\"password\":\"d" + std::to_string(i) + "\"}";
      reqs.push_back(std::move(r));
    }
    const auto responses = http::send_batch(reqs);
    REQUIRE(responses.size() == 3);
    CHECK(responses[0].status == 201);
    CHECK(responses[1].status == 201);
    CHECK(responses[2].status == 0);
    CHECK(!responses[2].error.empty());
  }
  // End-to-end online::Client draining 40 queued passwords over real curl keep-alive.
  {
    const fs::path dir = opengp_test::temp_dir("online_real_http_batch");
    BadConditionServer srv(BadConditionServer::Mode::KeepAlive);
    {
      std::ofstream f(dir / "online.toml", std::ios::binary);
      f << kSignedIn << "\n[pending]\ngp2 = [";
      for (int i = 0; i < 40; ++i) f << (i ? ", " : "") << "\"real_" << i << "\"";
      f << "]\n";
    }
    Notices notices;
    Config c;
    c.server = srv.url("");
    c.state_path = (dir / "online.toml").string();
    c.board = "gp2";
    c.client = "OpenGP/test";
    c.notify = notices.sink();
    Client client(c);
    client.wait_idle();
    CHECK(client.view().pending == 0);
    CHECK(srv.requests() == 40);
    CHECK(srv.connections() <= 4);  // probe + batched keep-alive, not 40 connections
    CHECK(!contains(read(dir / "online.toml"), "[pending]"));
  }
}

namespace {

// A scripted keep-alive HTTP server: returns a sequence of raw HTTP responses
// (or drops the connection when an entry is empty).
class ScriptedServer {
 public:
  explicit ScriptedServer(std::vector<std::string> responses) : responses_(std::move(responses)) {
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
    REQUIRE(::listen(listener_, 8) == 0);
    port_ = ntohs(a.sin_port);
    thread_ = std::thread([this] { serve(); });
  }
  ~ScriptedServer() {
    stop_ = true;
    thread_.join();
    close_socket(listener_);
  }
  std::string url(const std::string& path) const { return "http://127.0.0.1:" + std::to_string(port_) + path; }

 private:
  void serve() {
    std::size_t idx = 0;
    while (!stop_) {
      fd_set readable;
      FD_ZERO(&readable);
      FD_SET(listener_, &readable);
      timeval wait{0, 10000};
      if (::select(static_cast<int>(listener_) + 1, &readable, nullptr, nullptr, &wait) <= 0) continue;
      const Socket s = ::accept(listener_, nullptr, nullptr);
      while (!stop_ && idx < responses_.size()) {
        std::string req;
        char buf[1024];
        std::size_t want = std::string::npos;
        bool closed = false;
        while (want == std::string::npos || req.size() < want) {
          fd_set rfds;
          FD_ZERO(&rfds);
          FD_SET(s, &rfds);
          timeval rw{0, 100000};
          if (::select(static_cast<int>(s) + 1, &rfds, nullptr, nullptr, &rw) <= 0) {
            closed = true;
            break;
          }
          const auto n = ::recv(s, buf, static_cast<int>(sizeof(buf)), 0);
          if (n <= 0) {
            closed = true;
            break;
          }
          req.append(buf, static_cast<std::size_t>(n));
          const std::size_t end = req.find("\r\n\r\n");
          if (end != std::string::npos && want == std::string::npos) {
            std::size_t length = 0;
            std::size_t at = req.find("Content-Length: ");
            if (at == std::string::npos) at = req.find("content-length: ");
            if (at != std::string::npos && at < end) length = std::stoul(req.substr(at + 16));
            want = end + 4 + length;
          }
        }
        if (closed) break;
        const std::string& resp = responses_[idx++];
        if (resp.empty()) break;  // immediate EOF / crash mid-batch
        std::size_t sent = 0;
        while (sent < resp.size()) {
          const auto n = ::send(s, resp.data() + sent, static_cast<int>(resp.size() - sent), 0);
          if (n <= 0) break;
          sent += static_cast<std::size_t>(n);
        }
      }
      close_socket(s);
    }
  }

  std::vector<std::string> responses_;
  Socket listener_;
  unsigned short port_ = 0;
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

std::string http_reply(int code, const std::string& body, bool close = false) {
  return "HTTP/1.1 " + std::to_string(code) + " X\r\nContent-Length: " + std::to_string(body.size()) +
         "\r\nConnection: " + (close ? "close" : "keep-alive") + "\r\n\r\n" + body;
}

}  // namespace

TEST_CASE("http enforces oversized response cap and parses chunked/empty/binary batch responses") {
  // Oversized single response (> 1 MiB) is terminated cleanly without OOM.
  {
    const std::string huge(1200 * 1024, 'X');
    ScriptedServer srv({http_reply(200, huge, true)});
    http::Request r;
    r.url = srv.url("/huge");
    const http::Response resp = http::send(r);
    CHECK(resp.status == 0);
    CHECK(resp.error == "the server's answer is too large");
  }

  // Batch with empty 204, chunked binary+marker-like payload, and normal 201.
  {
    const std::string bin_body = std::string("a\0b\n__OGP_fake__201:0\nend", 25);
    std::string chunked = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n";
    char hex_len[16];
    std::snprintf(hex_len, sizeof(hex_len), "%zx\r\n", bin_body.size());
    chunked += hex_len;
    chunked += bin_body;
    chunked += "\r\n0\r\n\r\n";

    ScriptedServer srv({
        "HTTP/1.1 204 No Content\r\nConnection: keep-alive\r\n\r\n",
        chunked,
        http_reply(201, "{\"ok\":true}", true),
    });
    std::vector<http::Request> reqs(3);
    for (int i = 0; i < 3; ++i) reqs[i].url = srv.url("/r" + std::to_string(i));
    const auto res = http::send_batch(reqs);
    REQUIRE(res.size() == 3);
    CHECK(res[0].status == 204);
    CHECK(res[0].body.empty());
    CHECK(res[1].status == 200);
    CHECK(res[1].body == bin_body);
    CHECK(res[2].status == 201);
    CHECK(res[2].body == "{\"ok\":true}");
  }
}

TEST_CASE("real-HTTP batched Client preserves exact queue state across mid-batch 401, 429, 500, and server crash") {
  auto run_scenario = [](const std::string& tag, std::vector<std::string> replies, int total_items,
                         Client::State expected_state, std::size_t expected_pending,
                         const std::string& must_be_gone, const std::string& must_remain) {
    const fs::path dir = opengp_test::temp_dir(tag);
    {
      std::ofstream f(dir / "online.toml", std::ios::binary);
      f << kSignedIn << "\n[pending]\ngp2 = [";
      for (int i = 0; i < total_items; ++i) f << (i ? ", " : "") << "\"q" << i << "\"";
      f << "]\n";
    }
    ScriptedServer srv(std::move(replies));
    Notices notices;
    Config c;
    c.server = srv.url("");
    c.state_path = (dir / "online.toml").string();
    c.board = "gp2";
    c.client = "OpenGP/test";
    c.notify = notices.sink();
    c.retry_after = std::chrono::hours(1);
    Client client(c);
    client.wait_idle();
    CHECK(client.view().state == expected_state);
    CHECK(client.view().pending == expected_pending);
    const std::string saved = read(dir / "online.toml");
    if (!must_be_gone.empty()) CHECK(!contains(saved, must_be_gone));
    if (!must_remain.empty()) CHECK(contains(saved, must_remain));
  };

  // Probe q0=201, batch [q1=201, q2=409 refused, q3=401 unauthorized, q4=401]:
  // q0, q1, q2 popped; signed out on q3; q3 & q4 preserved on disk, token removed.
  run_scenario("online_batch_401",
               {http_reply(201, kTaken), http_reply(201, kTaken), http_reply(409, R"({"error":{"message":"used"}})"),
                http_reply(401, R"({"error":{"code":"unauthorized"}})"), http_reply(401, "{}")},
               5, Client::State::SignedOut, 2, "\"q2\"", "\"q3\"");

  // Probe q0=201, batch [q1=201, q2=429 rate-limited, q3=201]:
  // q0 & q1 popped; stops at q2; q2 & q3 preserved for retry.
  run_scenario("online_batch_429",
               {http_reply(201, kTaken), http_reply(201, kTaken), http_reply(429, R"({"error":{"message":"slow"}})"),
                http_reply(201, kTaken)},
               4, Client::State::SignedIn, 2, "\"q1\"", "\"q2\"");

  // Probe q0=201, batch [q1=201, q2=500 server error, q3=201]:
  // q0 & q1 popped; stops at q2; q2 & q3 preserved for retry.
  run_scenario("online_batch_500",
               {http_reply(201, kTaken), http_reply(201, kTaken), http_reply(500, "err"), http_reply(201, kTaken)},
               4, Client::State::SignedIn, 2, "\"q1\"", "\"q2\"");

  // Probe q0=201, batch [q1=201, q2=server crashes / immediate EOF]:
  // q0 & q1 popped; q2..q4 preserved on disk with zero drops.
  run_scenario("online_batch_eof", {http_reply(201, kTaken), http_reply(201, kTaken), ""}, 5, Client::State::SignedIn,
               3, "\"q1\"", "\"q2\"");
}

TEST_CASE("concurrent submit, view, and sign_out during active drain stays consistent") {
  const fs::path dir = opengp_test::temp_dir("online_concurrent_stress");
  write(dir / "online.toml", kSignedIn);
  FakeServer server;
  server.answer = [&](const http::Request& r) {
    if (contains(r.url, "/logout")) return http::Response{204, {}, {}};
    return http::Response{201, kTaken, {}};
  };
  Notices notices;
  Client client(config(dir, server, notices));

  std::atomic<bool> stop_ui{false};
  std::thread ui([&] {
    while (!stop_ui.load(std::memory_order_relaxed)) {
      const auto v = client.view();
      (void)v;
      std::this_thread::yield();
    }
  });
  std::thread submitter([&] {
    for (int i = 0; i < 40; ++i) client.submit("conc_" + std::to_string(i));
  });
  submitter.join();
  client.sign_out();
  client.wait_idle();
  stop_ui.store(true, std::memory_order_relaxed);
  ui.join();

  CHECK(client.view().state == Client::State::SignedOut);
  CHECK(client.view().pending == 0);
  const std::string saved = read(dir / "online.toml");
  CHECK(!contains(saved, "ogp_secret"));
  CHECK(!contains(saved, "[pending]"));
}
