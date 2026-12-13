// SPDX-License-Identifier: GPL-3.0-or-later
//
// The online client (runtime/online): its JSON, its requests through curl,
// signing in and sending Ranking Passwords, against a fake server.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#endif

#include "online/client.h"
#include "online/http.h"
#include "online/loopback.h"
#include "os/json.h"
#include "support/files.h"
#include "support/net.h"
#include "support/wait.h"
#include "test_temp.h"

namespace fs = std::filesystem;
using namespace online;
using namespace std::chrono_literals;
namespace json = os::json;
using opengp_test::read_text;
using opengp_test::write_text;

namespace {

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
  opengp_test::LoopbackConnection browser(static_cast<unsigned short>(port));
  if (!browser.connected()) return {};
  browser.send("GET " + rest.substr(slash) + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
  return browser.receive();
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

  const std::string saved = read_text(dir / "online.toml");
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
  write_text(dir / "online.toml", kSignedIn);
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
  CHECK(!contains(read_text(dir / "online.toml"), "mzkv7"));
}

TEST_CASE("a time that isn't the player's best says what the best is") {
  const fs::path dir = opengp_test::temp_dir("online_not_best");
  write_text(dir / "online.toml", kSignedIn);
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
  write_text(dir / "online.toml", kSignedIn);
  Client client(config(dir, server, notices));
  client.set_sending(false);
  client.submit("p2");
  client.wait_idle();
  CHECK(server.requests.empty());
  CHECK(client.view().pending == 0);
}

TEST_CASE("a password the server can't take now waits, and goes at the next start") {
  const fs::path dir = opengp_test::temp_dir("online_offline");
  write_text(dir / "online.toml", kSignedIn);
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
  CHECK(contains(read_text(dir / "online.toml"), "gp2 = [\"p1\", \"p2\"]"));

  server.answer = [&](const http::Request&) { return http::Response{201, kTaken, {}}; };
  Client client(config(dir, server, notices));
  client.wait_idle();
  CHECK(client.view().pending == 0);
  CHECK(server.sent("/submissions").size() == 4);  // p1 twice (offline), then p1 and p2
  CHECK(!contains(read_text(dir / "online.toml"), "[pending]"));
}

TEST_CASE("an unsent password is tried again after a while") {
  const fs::path dir = opengp_test::temp_dir("online_retry");
  write_text(dir / "online.toml", kSignedIn);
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
  opengp_test::eventually([&] { return !client.view().pending; }, 2s);
  CHECK(client.view().pending == 0);
  CHECK(calls == 2);
}

TEST_CASE("refused passwords are dropped with the server's reason") {
  const fs::path dir = opengp_test::temp_dir("online_refused");
  write_text(dir / "online.toml", kSignedIn);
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
  write_text(dir / "online.toml", kSignedIn);
  FakeServer server;
  server.answer = [&](const http::Request&) { return http::Response{401, R"({"error":{"code":"unauthorized"}})", {}}; };
  Notices notices;
  Client client(config(dir, server, notices));
  client.submit("p1");
  client.wait_idle();
  CHECK(client.view().state == Client::State::SignedOut);
  CHECK(client.view().pending == 1);
  const std::string saved = read_text(dir / "online.toml");
  CHECK(!contains(saved, "ogp_secret"));
  CHECK(contains(saved, "gp2 = [\"p1\"]"));
}

TEST_CASE("signing out ends the session on the server and forgets unsent passwords") {
  const fs::path dir = opengp_test::temp_dir("online_sign_out");
  write_text(dir / "online.toml", std::string(kSignedIn) + "\n[pending]\ngp2 = [\"p1\"]\ngp1 = [\"other\"]\n");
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
  const std::string saved = read_text(dir / "online.toml");
  CHECK(!contains(saved, "ogp_secret"));
  CHECK(!contains(saved, "\"p1\""));
  CHECK(contains(saved, "gp1 = [\"other\"]"));  // the other game's are left alone
}

// The real thing: curl, given the request on its standard input, against a
// server on this computer.
TEST_CASE("curl sends the request it's given and reads the answer") {
  const std::string body = R"({"created":true})";
  opengp_test::HttpServer server("HTTP/1.1 201 Created\r\nContent-Type: application/json\r\nContent-Length: " +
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
  const std::vector<std::string> requests = server.requests();
  REQUIRE(requests.size() == 1);
  const std::string& seen = requests[0];
  CHECK(contains(seen, "POST /v1/rankings/gp2/submissions HTTP/1.1\r\n"));
  CHECK(contains(seen, "Authorization: Bearer ogp_secret\r\n"));
  CHECK(contains(seen, "\r\n\r\n{\"password\":\"a\\\"b\"}"));
}

TEST_CASE("curl with nothing to connect to gives no answer, and says why") {
  http::Request r;
  {
    opengp_test::HttpServer gone("");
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
