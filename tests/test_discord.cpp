// SPDX-License-Identifier: GPL-3.0-or-later
//
// Unit tests for Discord Rich Presence: the local connection's messages
// (runtime/discord/ipc.h), the commands and the client (discord/presence.h)
// against a stand-in for Discord, and what the games' status shows
// (app/rich_presence.h).
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>

#ifndef _WIN32
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#include "app/rich_presence.h"
#include "discord/ipc.h"
#include "discord/presence.h"

using discord::Message;
using discord::Opcode;

namespace {

// Discord, as far as Rich Presence sees it: answers the handshake (or turns
// it down) and records what it is sent.
struct FakeDiscord {
  std::mutex mutex;
  std::vector<Message> received;
  std::atomic<int> connections{0};
  bool accept = true;   // false: closes the handshake, as for an unknown application
  bool hang_up = false;  // closes the current connection

  std::vector<Message> messages() {
    std::lock_guard lock(mutex);
    return received;
  }
  std::vector<std::string> activities() {
    std::vector<std::string> out;
    for (const Message& m : messages())
      if (m.op == Opcode::Frame) out.push_back(m.json);
    return out;
  }
};

class FakeTransport : public discord::Transport {
 public:
  explicit FakeTransport(FakeDiscord& d) : d_(d) {}

  bool connected() const override {
    std::lock_guard lock(d_.mutex);
    return open_ && !d_.hang_up;
  }

  void write(const Message& message) override {
    std::lock_guard lock(d_.mutex);
    d_.received.push_back(message);
    if (message.op == Opcode::Handshake) {
      if (d_.accept) replies_.push_back({Opcode::Frame, R"({"cmd":"DISPATCH","data":{"v":1},"evt":"READY"})"});
      else replies_.push_back({Opcode::Close, R"({"code":4000,"message":"Invalid Client ID"})"});
    }
  }

  std::optional<Message> read(int timeout_ms) override {
    {
      std::lock_guard lock(d_.mutex);
      if (!replies_.empty()) {
        Message m = replies_.front();
        replies_.pop_front();
        if (m.op == Opcode::Close) open_ = false;
        return m;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(std::min(timeout_ms, 5)));
    return std::nullopt;
  }

 private:
  FakeDiscord& d_;
  std::deque<Message> replies_;
  bool open_ = true;
};

discord::Presence::Options fake_options(FakeDiscord& d) {
  discord::Presence::Options o;
  o.connect = [&d]() -> std::unique_ptr<discord::Transport> {
    std::lock_guard lock(d.mutex);
    ++d.connections;
    d.hang_up = false;
    return std::make_unique<FakeTransport>(d);
  };
  o.retry_ms = 50;
  o.min_interval_ms = 300;
  o.log = false;
  return o;
}

// Waits up to two seconds for `done`.
template <typename F>
bool eventually(F done) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (std::chrono::steady_clock::now() < deadline) {
    if (done()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return done();
}

bool contains(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

}  // namespace

TEST_CASE("discord: messages on the connection") {
  const Message m{Opcode::Frame, R"({"a":1})"};
  std::vector<gekko::u8> bytes = discord::encode(m);
  REQUIRE(bytes.size() == 8 + 7);
  CHECK(bytes[0] == 1);  // the opcode and the length, little-endian
  CHECK(bytes[4] == 7);
  // Two messages back to back, arriving a byte at a time.
  const std::vector<gekko::u8> second = discord::encode({Opcode::Ping, "{}"});
  bytes.insert(bytes.end(), second.begin(), second.end());
  std::vector<gekko::u8> in;
  std::vector<Message> out;
  bool bad = false;
  for (const gekko::u8 b : bytes) {
    in.push_back(b);
    while (auto message = discord::decode(in, &bad)) out.push_back(*message);
  }
  CHECK_FALSE(bad);
  REQUIRE(out.size() == 2);
  CHECK(out[0].op == Opcode::Frame);
  CHECK(out[0].json == m.json);
  CHECK(out[1].op == Opcode::Ping);
  CHECK(in.empty());
  // An unknown opcode, or a length past Discord's limit.
  std::vector<gekko::u8> junk = {9, 0, 0, 0, 0, 0, 0, 0};
  CHECK_FALSE(discord::decode(junk, &bad));
  CHECK(bad);
}

TEST_CASE("discord: the commands") {
  CHECK(discord::handshake_json("123") == R"({"v":1,"client_id":"123"})");
  discord::Activity a;
  a.details = "Yoshi Cup · Round 1";
  a.state = "Say \"hi\"\\";
  a.start = 1700000000;
  a.large_image = "cup_yoshi";
  a.small_image = "mario";
  a.small_text = "Mario";
  CHECK(discord::set_activity_json(a, 42, "7") ==
        R"({"cmd":"SET_ACTIVITY","args":{"pid":42,"activity":{"details":"Yoshi Cup · Round 1",)"
        R"("state":"Say \"hi\"\\","timestamps":{"start":1700000000},)"
        R"("assets":{"large_image":"cup_yoshi","small_image":"mario","small_text":"Mario"}}},"nonce":"7"})");
  // No activity clears it; empty fields are left out.
  CHECK(discord::set_activity_json(std::nullopt, 42, "8") == R"({"cmd":"SET_ACTIVITY","args":{"pid":42},"nonce":"8"})");
  discord::Activity plain;
  plain.details = "A\nB";
  CHECK(discord::set_activity_json(plain, 1, "9") ==
        R"({"cmd":"SET_ACTIVITY","args":{"pid":1,"activity":{"details":"A\nB"}},"nonce":"9"})");
}

TEST_CASE("discord: the client shows the latest activity, no faster than allowed") {
  FakeDiscord d;
  discord::Presence p("123", fake_options(d));
  discord::Activity a;
  a.details = "first";
  p.set(a);
  REQUIRE(eventually([&] { return d.activities().size() == 1; }));
  const auto messages = d.messages();
  CHECK(messages[0].op == Opcode::Handshake);
  CHECK(contains(messages[0].json, R"("client_id":"123")"));
  CHECK(contains(d.activities()[0], R"("details":"first")"));
  CHECK(p.connected());

  // Quick changes: only the last is sent, once the interval has passed.
  const auto sent = std::chrono::steady_clock::now();
  a.details = "second";
  p.set(a);
  a.details = "third";
  p.set(a);
  REQUIRE(eventually([&] { return d.activities().size() == 2; }));
  CHECK(std::chrono::steady_clock::now() - sent >= std::chrono::milliseconds(250));
  CHECK(contains(d.activities()[1], R"("details":"third")"));
  // The same activity again sends nothing.
  p.set(a);
  std::this_thread::sleep_for(std::chrono::milliseconds(400));
  CHECK(d.activities().size() == 2);
}

TEST_CASE("discord: the client reconnects and shows the activity again") {
  FakeDiscord d;
  discord::Presence p("123", fake_options(d));
  discord::Activity a;
  a.details = "racing";
  p.set(a);
  REQUIRE(eventually([&] { return d.activities().size() == 1; }));
  {
    std::lock_guard lock(d.mutex);
    d.hang_up = true;  // Discord quits
  }
  REQUIRE(eventually([&] { return d.activities().size() == 2; }));
  CHECK(d.connections == 2);
  CHECK(contains(d.activities()[1], R"("details":"racing")"));
}

TEST_CASE("discord: an application Discord turns down is tried again later") {
  FakeDiscord d;
  d.accept = false;
  discord::Presence p("bad", fake_options(d));
  discord::Activity a;
  a.details = "x";
  p.set(a);
  REQUIRE(eventually([&] { return d.connections >= 2; }));
  CHECK(d.activities().empty());
  CHECK_FALSE(p.connected());
}

TEST_CASE("rich presence: what the games' status shows") {
  using Scene = app::GameStatus::Scene;
  CHECK(app::ordinal(1) == "1st");
  CHECK(app::ordinal(2) == "2nd");
  CHECK(app::ordinal(3) == "3rd");
  CHECK(app::ordinal(4) == "4th");
  CHECK(app::ordinal(11) == "11th");
  CHECK(app::ordinal(22) == "22nd");

  app::GameStatus s;
  s.game_image = "gp2";
  s.scene = Scene::Attract;
  s.character = "Mario";
  s.character_image = "mario";
  discord::Activity a = app::describe(s, "Mario Kart Arcade GP 2", 100, 0);
  CHECK(a.details == "Mario Kart Arcade GP 2");
  CHECK(a.state == "In the attract mode");
  CHECK(a.start == 100);
  CHECK(a.large_image == "gp2");
  CHECK(a.small_image.empty());  // the attract mode's demo racers are nobody's

  s.scene = Scene::Menus;
  s.activity = "Choosing a course";
  a = app::describe(s, "Mario Kart Arcade GP 2", 100, 0);
  CHECK(a.state == "Choosing a course");
  CHECK(a.small_image == "mario");
  CHECK(a.small_text == "Mario");

  s.scene = Scene::Racing;
  s.mode = "Grand Prix";
  s.engine = "100cc";
  s.cup = "Yoshi Cup";
  s.trophy_image = "trophy_yoshi";
  s.course = "Yoshi Park 1";
  s.course_image = "course_yoshi_park_1";
  s.round = 1;
  a = app::describe(s, "Mario Kart Arcade GP 2", 100, 0);
  CHECK(a.details == "Yoshi Cup · Round 1: Yoshi Park 1");
  CHECK(a.state == "Mario");
  CHECK(a.start == 100);
  CHECK(a.large_image == "course_yoshi_park_1");
  CHECK(a.large_text == "Yoshi Cup, 100cc");

  s.started = true;
  s.position = 3;
  s.lap = 2;
  s.laps = 3;
  a = app::describe(s, "Mario Kart Arcade GP 2", 100, 160);
  CHECK(a.state == "Mario · 3rd · Lap 2/3");
  CHECK(a.start == 160);  // the race's time

  s.lap = 4;  // past the finish line
  CHECK(app::describe(s, "", 100, 160).state == "Mario · 3rd · Lap 3/3");

  // The time ran out.
  s.scene = Scene::Finished;
  a = app::describe(s, "Mario Kart Arcade GP 2", 100, 0);
  CHECK(a.details == "Yoshi Cup · Round 1: Yoshi Park 1");
  CHECK(a.state == "Race over");
  CHECK(a.small_image == "mario");

  // Over the finish line: the place, and for a win the cup's trophy.
  s.finished = true;
  a = app::describe(s, "Mario Kart Arcade GP 2", 100, 0);
  CHECK(a.state == "Mario · Finished 3rd");
  CHECK(a.small_image == "mario");
  s.position = 1;
  a = app::describe(s, "Mario Kart Arcade GP 2", 100, 0);
  CHECK(a.state == "Mario · Finished 1st");
  CHECK(a.small_image == "trophy_yoshi");
  CHECK(a.small_text == "Mario, 1st");
  CHECK(a.large_image == "course_yoshi_park_1");

  app::GameStatus tt;
  tt.scene = Scene::Racing;
  tt.mode = "Time Trial";
  tt.course = "Diamond City (reverse)";
  tt.character = "Luigi";
  tt.started = true;
  tt.lap = 1;
  tt.laps = 3;
  a = app::describe(tt, "Mario Kart Arcade GP 2", 100, 200);
  CHECK(a.details == "Time Trial · Diamond City (reverse)");
  CHECK(a.state == "Luigi · Lap 1/3");
  tt.scene = Scene::Finished;
  tt.finished = true;
  CHECK(app::describe(tt, "", 100, 200).state == "Luigi · Finished");
}

TEST_CASE("discord: shutdown does not hang when handshake stalls") {
  class SilentTransport : public discord::Transport {
   public:
    explicit SilentTransport(std::atomic<bool>& got_handshake) : got_handshake_(got_handshake) {}
    bool connected() const override { return !cancelled_.load(); }
    void write(const Message& m) override {
      if (m.op == Opcode::Handshake) got_handshake_.store(true);
    }
    std::optional<Message> read(int timeout_ms) override {
      std::this_thread::sleep_for(std::chrono::milliseconds(std::min(timeout_ms, 50)));
      return std::nullopt;
    }
    void cancel() override { cancelled_.store(true); }

   private:
    std::atomic<bool>& got_handshake_;
    std::atomic<bool> cancelled_{false};
  };

  std::atomic<bool> got_handshake{false};
  discord::Presence::Options opt;
  opt.connect = [&]() -> std::unique_ptr<discord::Transport> { return std::make_unique<SilentTransport>(got_handshake); };
  opt.retry_ms = 50;
  opt.log = false;
  auto p = std::make_unique<discord::Presence>("123", opt);
  REQUIRE(eventually([&] { return got_handshake.load(); }));
  const auto t0 = std::chrono::steady_clock::now();
  p.reset();
  // Previously blocked for ~3000 ms until handshake deadline expired.
  CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(300));
}

#ifndef _WIN32
namespace {

struct EnvGuard {
  std::string xdg, tmpdir, tmp, temp;
  bool had_xdg = false, had_tmpdir = false, had_tmp = false, had_temp = false;
  EnvGuard() {
    auto save = [](const char* k, std::string& out, bool& had) {
      if (const char* v = std::getenv(k)) out = v, had = true;
    };
    save("XDG_RUNTIME_DIR", xdg, had_xdg);
    save("TMPDIR", tmpdir, had_tmpdir);
    save("TMP", tmp, had_tmp);
    save("TEMP", temp, had_temp);
  }
  ~EnvGuard() {
    auto restore = [](const char* k, const std::string& v, bool had) {
      if (had) setenv(k, v.c_str(), 1);
      else unsetenv(k);
    };
    restore("XDG_RUNTIME_DIR", xdg, had_xdg);
    restore("TMPDIR", tmpdir, had_tmpdir);
    restore("TMP", tmp, had_tmp);
    restore("TEMP", temp, had_temp);
  }
};

struct UnixServer {
  std::string dir;
  std::string path;
  int fd = -1;

  explicit UnixServer(const std::string& tag) {
    dir = "/tmp/ogp_dc_" + std::to_string(::getpid()) + "_" + tag;
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    path = dir + "/discord-ipc-0";
    fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    REQUIRE(fd >= 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    REQUIRE(path.size() < sizeof(addr.sun_path));
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    REQUIRE(::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);
    REQUIRE(::listen(fd, 4) == 0);
  }
  ~UnixServer() {
    if (fd >= 0) ::close(fd);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

}  // namespace

TEST_CASE("discord: Unix IPC shutdown is prompt under hanging handshake and frozen full buffer") {
  EnvGuard env;
  unsetenv("TMP");
  unsetenv("TEMP");

  // 1. Hanging handshake over real Unix socket.
  {
    UnixServer srv("hang_hs");
    setenv("XDG_RUNTIME_DIR", srv.dir.c_str(), 1);
    setenv("TMPDIR", srv.dir.c_str(), 1);
    std::atomic<bool> accepted{false}, stop{false};
    std::thread server([&] {
      while (!stop) {
        pollfd p{srv.fd, POLLIN, 0};
        if (::poll(&p, 1, 10) <= 0) continue;
        int c = ::accept(srv.fd, nullptr, nullptr);
        if (c < 0) continue;
        accepted.store(true);
        while (!stop) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        ::close(c);
      }
    });
    discord::Presence::Options opt;
    opt.log = false;
    auto p = std::make_unique<discord::Presence>("123", opt);
    REQUIRE(eventually([&] { return accepted.load(); }));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const auto t0 = std::chrono::steady_clock::now();
    p.reset();
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(300));
    stop = true;
    server.join();
  }

  // 2. Frozen Discord with full socket buffer: previously hung ~Presence() forever.
  {
    UnixServer srv("frozen");
    setenv("XDG_RUNTIME_DIR", srv.dir.c_str(), 1);
    setenv("TMPDIR", srv.dir.c_str(), 1);
    std::atomic<bool> stop{false};
    std::thread server([&] {
      pollfd p{srv.fd, POLLIN, 0};
      if (::poll(&p, 1, 2000) <= 0) return;
      int c = ::accept(srv.fd, nullptr, nullptr);
      if (c < 0) return;
      int small = 4096;
      ::setsockopt(c, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
      char buf[512];
      (void)::recv(c, buf, sizeof(buf), 0);
      auto ready = discord::encode({Opcode::Frame, R"({"cmd":"DISPATCH","data":{"v":1},"evt":"READY"})"});
      (void)::send(c, ready.data(), ready.size(), 0);
      while (!stop) std::this_thread::sleep_for(std::chrono::milliseconds(10));
      ::close(c);
    });
    discord::Presence::Options opt;
    opt.min_interval_ms = 0;
    opt.log = false;
    auto p = std::make_unique<discord::Presence>("123", opt);
    REQUIRE(eventually([&] { return p->connected(); }));
    for (int i = 0; i < 40; ++i) {
      discord::Activity a;
      a.details = std::string(4000, static_cast<char>('A' + (i % 26)));
      a.state = std::to_string(i);
      p->set(a);
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const auto t0 = std::chrono::steady_clock::now();
    p.reset();
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(500));
    stop = true;
    server.join();
  }

  // 3. Burst of 100 framed messages over Unix IPC decodes in exact order.
  {
    UnixServer srv("burst");
    setenv("XDG_RUNTIME_DIR", srv.dir.c_str(), 1);
    setenv("TMPDIR", srv.dir.c_str(), 1);
    std::vector<gekko::u8> wire;
    for (int i = 0; i < 100; ++i) {
      auto frame = discord::encode({Opcode::Frame, "{\"n\":" + std::to_string(i) + "}"});
      wire.insert(wire.end(), frame.begin(), frame.end());
    }
    std::thread server([&] {
      pollfd p{srv.fd, POLLIN, 0};
      if (::poll(&p, 1, 2000) <= 0) return;
      int c = ::accept(srv.fd, nullptr, nullptr);
      if (c < 0) return;
      std::size_t off = 0;
      while (off < wire.size()) {
        const ssize_t n = ::send(c, wire.data() + off, wire.size() - off, 0);
        if (n <= 0) break;
        off += static_cast<std::size_t>(n);
      }
      ::close(c);
    });
    auto transport = discord::connect_local();
    REQUIRE(transport != nullptr);
    for (int i = 0; i < 100; ++i) {
      const auto msg = transport->read(1000);
      REQUIRE(msg.has_value());
      CHECK(msg->op == Opcode::Frame);
      CHECK(msg->json == "{\"n\":" + std::to_string(i) + "}");
    }
    server.join();
  }

  // 4. Missing directories are skipped cleanly by connect_local().
  {
    const std::string missing = "/tmp/ogp_dc_nonexistent_" + std::to_string(::getpid());
    setenv("XDG_RUNTIME_DIR", missing.c_str(), 1);
    setenv("TMPDIR", missing.c_str(), 1);
    CHECK(discord::connect_local() == nullptr);
  }
}
#endif
