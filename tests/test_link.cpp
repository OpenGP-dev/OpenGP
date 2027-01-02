// SPDX-License-Identifier: GPL-3.0-or-later
//
// Linked cabinets (triforce/network.h, LinkOptions): cabinets on one computer
// find each other, connect on the ports they listen on, and know who
// connected.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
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
#include <process.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "disc/disc.h"
#include "hw/hardware.h"
#include "ppc/memory.h"
#include "test_temp.h"
#include "triforce/mediaboard.h"
#include "triforce/network.h"

using namespace gekko;

namespace {

constexpr u32 kError = 0xFFFFFFFF;

void close_socket(decltype(::socket(0, 0, 0)) s) {
#ifdef _WIN32
  ::closesocket(s);
#else
  ::close(s);
#endif
}

// The tests' first host port: a base from 28000 to 29479 whose 40 ports
// (four cabinets, ten each) are free on this computer, so another program
// holding 28000 doesn't fail the tests. The search starts at a place picked
// by the process ID, so two test runs started together (two builds' ctest)
// choose different bases. No system gives these ports to outgoing connections
// (Linux does from 32768, Windows and macOS from 49152): one that another test
// opened could take a port after the search, and keep it for a minute.
u16 pick_port() {
#ifdef _WIN32
  WSADATA data;
  WSAStartup(MAKEWORD(2, 2), &data);
  const u32 pid = static_cast<u32>(_getpid());
#else
  const u32 pid = static_cast<u32>(::getpid());
#endif
  constexpr u32 kBases = 37;  // 28000 + 37 * 40 = 29480
  for (u32 i = 0; i < kBases; ++i) {
    const u32 base = 28000 + (pid + i) % kBases * 40;
    bool free = true;
    for (u32 port = base; port < base + 40 && free; ++port) {
      for (const int type : {SOCK_STREAM, SOCK_DGRAM}) {
        const auto s = ::socket(AF_INET, type, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(static_cast<u16>(port));
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        free = free && ::bind(s, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0;
        close_socket(s);
      }
    }
    if (free) return static_cast<u16>(base);
  }
  return 28000;
}

const u16 kPort = pick_port();

// A cabinet: media board memory at 0x1000 and its network, linked.
struct Cabinet {
  std::vector<u8> memory = std::vector<u8>(0x10000);
  triforce::Network net{[this](u32 a) {
    return a >= 0x1000 && a < 0x1000 + memory.size() ? std::span<u8>(memory).subspan(a - 0x1000) : std::span<u8>();
  }};

  Cabinet(int number, const char* game = "GGPE02") {
    net.enable_link({game, kPort, false, "test"});
    CHECK(net.link_status().error == "");
    const std::string address = "192.168.29." + std::to_string(149 + number);
    std::memcpy(at(0x1F00), address.c_str(), address.size() + 1);
    run(triforce::NET_MODIFY_MY_IP_ADDR, {0x1F00});
  }
  u8* at(u32 a) { return &memory[a - 0x1000]; }
  u32 run(u16 command, std::initializer_list<u32> params) {
    const std::vector<u32> p(params);
    return net.execute(command, p);
  }
  void put_address(u32 a, u32 ip, u16 port) {
    u8* p = at(a);
    std::memset(p, 0, 16);
    p[0] = 16, p[1] = 2, p[2] = static_cast<u8>(port >> 8), p[3] = static_cast<u8>(port);
    p[4] = static_cast<u8>(ip >> 24), p[5] = static_cast<u8>(ip >> 16), p[6] = static_cast<u8>(ip >> 8), p[7] = static_cast<u8>(ip);
  }
  // A socket listening on the game's port `port`.
  u32 listen(u16 port) {
    const u32 fd = run(triforce::NET_SOCKET, {2, 1, 0});
    put_address(0x1000, 0, port);
    REQUIRE(run(triforce::NET_BIND, {fd, 0x1000, 16}) == 0);
    REQUIRE(run(triforce::NET_LISTEN, {fd, 5}) == 0);
    return fd;
  }
  // Connects to cabinet `number`'s port `port`: the socket, or kError.
  u32 connect(int number, u16 port) {
    const u32 fd = run(triforce::NET_SOCKET, {2, 1, 0});
    run(triforce::NET_SET_TIMEOUTS, {fd, 2000, 2000, 2000});
    put_address(0x1000, 0xC0A81D96 + static_cast<u32>(number - 1), port);
    if (run(triforce::NET_CONNECT, {fd, 0x1000, 16}) == 0) return fd;
    run(triforce::NET_CLOSESOCKET, {fd});
    return kError;
  }
  // Whether `fd` is readable (select with no wait).
  bool readable(u32 fd) {
    std::memset(at(0x1100), 0, 32);
    at(0x1100)[fd / 8] = static_cast<u8>(1 << (fd % 8));
    std::memset(at(0x1200), 0, 8);
    return run(triforce::NET_SELECT, {64, 0x1100, 0, 0, 0x1200}) == 1;
  }
};

// Runs the cabinets' networks (as the games do, each frame) until `done`.
bool run_until(std::initializer_list<Cabinet*> cabinets, const std::function<bool()>& done, int ms = 3000) {
  for (int i = 0; i < ms / 10; ++i) {
    for (Cabinet* c : cabinets) c->run(triforce::NET_GET_LAST_ERROR, {});
    if (done()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

}  // namespace

TEST_CASE("two cabinets on one computer link") {
  Cabinet one(1), two(2);
  CHECK(one.connect(2, 5000) == kError);  // two is not listening yet
  const u32 listener = two.listen(5000);
  REQUIRE(run_until({&one, &two}, [&] { return one.net.link_status().found[2] && two.net.link_status().found[1]; }));
  CHECK(one.net.link_status().cabinet == 1);
  CHECK(two.net.link_status().cabinet == 2);
  CHECK(one.connect(2, 5001) == kError);  // not a port two listens on
  CHECK(one.connect(3, 5000) == kError);  // no cabinet 3
  CHECK_FALSE(one.net.linked());

  const u32 client = one.connect(2, 5000);
  REQUIRE(client != kError);
  CHECK(one.net.linked());

  // Two accepts it once the hello has come, as a connection from cabinet 1.
  u32 accepted = kError;
  REQUIRE(run_until({&one, &two}, [&] {
    if (!two.readable(listener)) return false;
    std::memset(two.at(0x1410), 0, 4);
    accepted = two.run(triforce::NET_ACCEPT, {listener, 0x1400, 0x1410});
    return accepted != kError;
  }));
  CHECK(two.net.linked());
  CHECK(two.at(0x1404)[0] == 192);
  CHECK(two.at(0x1404)[1] == 168);
  CHECK(two.at(0x1404)[2] == 29);
  CHECK(two.at(0x1404)[3] == 150);

  // Both ends send each message at once: with Nagle's algorithm, a cabinet's
  // messages to another computer would wait for acknowledgements and come
  // in bursts (loopback hides it, so check the setting itself).
  CHECK(one.net.sends_without_delay(client));
  CHECK(two.net.sends_without_delay(accepted));
  CHECK_FALSE(two.net.sends_without_delay(listener));

  // The game's data, without the hello, both ways.
  std::memcpy(one.at(0x2000), "lap 3", 5);
  CHECK(one.run(triforce::NET_SEND, {client, 0x2000, 5}) == 5);
  u32 n = kError;
  REQUIRE(run_until({&two}, [&] { return two.readable(accepted) && (n = two.run(triforce::NET_RECV, {accepted, 0x3000, 64})) != kError; }));
  CHECK(n == 5);
  CHECK(std::memcmp(two.at(0x3000), "lap 3", 5) == 0);
  std::memcpy(two.at(0x2000), "1st", 3);
  CHECK(two.run(triforce::NET_SEND, {accepted, 0x2000, 3}) == 3);
  REQUIRE(run_until({&one}, [&] { return one.readable(client) && (n = one.run(triforce::NET_RECV, {client, 0x3000, 64})) != kError; }));
  CHECK(n == 3);
  CHECK(std::memcmp(one.at(0x3000), "1st", 3) == 0);

  REQUIRE(run_until({&one, &two}, [&] { return one.net.link_status().connected[2] && two.net.link_status().connected[1]; }));
  CHECK(one.run(triforce::NET_CLOSESOCKET, {client}) == 0);
  REQUIRE(run_until({&one}, [&] { return !one.net.link_status().connected[2]; }));
}

TEST_CASE("only cabinets playing the same game link") {
  Cabinet one(1), other(3, "GGPE01");
  other.listen(5000);
  run_until({&one, &other}, [] { return false; }, 1200);  // a few beacons go round
  CHECK_FALSE(one.net.link_status().found[3]);
  CHECK(one.connect(3, 5000) == kError);
}

TEST_CASE("a connection without a hello is not accepted") {
  Cabinet two(2);
  const u32 listener = two.listen(5000);
  // Something else connects to two's host port for 5000, and says nothing.
  const auto s = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(kPort + 10);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  REQUIRE(::connect(s, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0);
  ::send(s, "GET / HTTP/1.0\r\n\r\n", 18, 0);
  CHECK_FALSE(run_until({&two}, [&] { return two.readable(listener); }, 1000));
  CHECK(two.run(triforce::NET_ACCEPT, {listener, 0x1400, 0x1410}) == kError);
  CHECK_FALSE(two.net.linked());
#ifdef _WIN32
  ::closesocket(s);
#else
  ::close(s);
#endif
}

namespace {

// A beacon as OpenGP sends it (see network.cpp), from a socket of the test's
// own, to cabinet `to`'s beacon port on this computer.
void send_beacon(int to, u8 version, int cabinet, u32 nonce, bool leaving, const char* game = "GGPE02") {
  u8 b[40] = {};
  std::memcpy(b, "OGPB", 4);
  b[4] = version;
  b[5] = static_cast<u8>(cabinet);
  b[8] = static_cast<u8>(nonce >> 24), b[9] = static_cast<u8>(nonce >> 16);
  b[10] = static_cast<u8>(nonce >> 8), b[11] = static_cast<u8>(nonce);
  std::memcpy(b + 12, game, std::strlen(game));
  b[20] = leaving ? 1 : 0;
  std::memcpy(b + 24, "9.9.9", 5);
  const auto s = ::socket(AF_INET, SOCK_DGRAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(static_cast<u16>(kPort + (to - 1) * 10 + 9));
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ::sendto(s, reinterpret_cast<const char*>(b), version >= 2 ? 40 : 24, 0, reinterpret_cast<const sockaddr*>(&a),
           sizeof(a));
#ifdef _WIN32
  ::closesocket(s);
#else
  ::close(s);
#endif
}

}  // namespace

TEST_CASE("another version of OpenGP is named, not linked") {
  Cabinet one(1);
  REQUIRE(run_until({&one}, [&] { return one.net.link_status().cabinet == 1; }));
  bool named = false;
  run_until({&one}, [&] {
    send_beacon(1, 1, 2, 0x1234, false);
    for (const std::string& s : one.net.link_status().incompatible) named |= s.find("older OpenGP") != std::string::npos;
    return named;
  });
  CHECK(named);
  CHECK_FALSE(one.net.link_status().found[2]);
  named = false;
  run_until({&one}, [&] {
    send_beacon(1, 9, 3, 0x5678, false);
    for (const std::string& s : one.net.link_status().incompatible) named |= s.find("OpenGP 9.9.9") != std::string::npos;
    return named;
  });
  CHECK(named);
}

TEST_CASE("a cabinet's number stays with the cabinet that has it") {
  Cabinet one(1);
  REQUIRE(run_until({&one}, [&] { return one.net.link_status().cabinet == 1; }));
  // A cabinet 3 is found...
  REQUIRE(run_until({&one}, [&] {
    send_beacon(1, 2, 3, 0xAAAA, false);
    return one.net.link_status().found[3];
  }));
  // ... and a second cabinet given number 3 by mistake cannot send it away.
  send_beacon(1, 2, 3, 0xBBBB, true);
  run_until({&one}, [] { return false; }, 300);
  CHECK(one.net.link_status().found[3]);
  // Its own goodbye does.
  send_beacon(1, 2, 3, 0xAAAA, true);
  CHECK(run_until({&one}, [&] { return !one.net.link_status().found[3]; }, 1000));
}

TEST_CASE("a hello for another game is not taken") {
  Cabinet two(2);
  const u32 listener = two.listen(5000);
  const auto s = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(kPort + 10);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  REQUIRE(::connect(s, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0);
  u8 hello[16] = {'O', 'G', 'P', 'L', 2, 1};
  std::memcpy(hello + 8, "GGPE01", 6);
  ::send(s, reinterpret_cast<const char*>(hello), 16, 0);
  CHECK_FALSE(run_until({&two}, [&] { return two.readable(listener); }, 1000));
  CHECK(two.run(triforce::NET_ACCEPT, {listener, 0x1400, 0x1410}) == kError);
#ifdef _WIN32
  ::closesocket(s);
#else
  ::close(s);
#endif
}

TEST_CASE("two cabinets with the same number on one computer") {
  Cabinet first(1), other(2);
  // Once another cabinet hears the first, its beacons are running.
  REQUIRE(run_until({&first, &other}, [&] { return other.net.link_status().found[1]; }));
  CHECK(first.net.link_status().error.empty());
  Cabinet second(1);
  REQUIRE(run_until({&second}, [&] { return !second.net.link_status().error.empty(); }));
  CHECK(second.net.link_status().error.find("cabinet 1") != std::string::npos);
}

TEST_CASE("cabinets find each other while the game is busy, and see one stop") {
  Cabinet one(1);
  auto wait = [](const std::function<bool()>& done, int ms) {
    for (int i = 0; i < ms / 10 && !done(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    return done();
  };
  {
    Cabinet two(2);
    // No board commands: the beacons go round by themselves.
    REQUIRE(wait([&] { return one.net.link_status().found[2] && two.net.link_status().found[1]; }, 3000));
  }
  // Two says goodbye as it stops, so one knows at once (well before the
  // beacons' timeout).
  CHECK(wait([&] { return !one.net.link_status().found[2]; }, 1000));
}

TEST_CASE("enabling link before cabinet assignment wakes immediately once assigned") {
  auto wait_ms = [](const std::function<bool()>& done, int limit_ms) {
    const auto start = std::chrono::steady_clock::now();
    while (!done()) {
      if (std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(limit_ms)) return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
  };

  // Stopping while idle before any cabinet number is assigned returns promptly.
  {
    std::vector<u8> memory(0x10000);
    triforce::Network idle_net([&](u32 a) {
      return a >= 0x1000 && a < 0x1000 + memory.size() ? std::span<u8>(memory).subspan(a - 0x1000) : std::span<u8>();
    });
    idle_net.enable_link({"GGPE02", kPort, false, "test"});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(idle_net.link_status().cabinet == 0);
    const auto t0 = std::chrono::steady_clock::now();
    idle_net.stop_link();
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(100));
  }

  // Assigning a cabinet number after enable_link wakes Link immediately.
  Cabinet two(2);
  std::vector<u8> memory(0x10000);
  triforce::Network one([&](u32 a) {
    return a >= 0x1000 && a < 0x1000 + memory.size() ? std::span<u8>(memory).subspan(a - 0x1000) : std::span<u8>();
  });
  one.enable_link({"GGPE02", kPort, false, "test"});
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  CHECK(one.link_status().cabinet == 0);
  CHECK_FALSE(two.net.link_status().found[1]);

  const char* ip = "192.168.29.150";
  std::memcpy(&memory[0x0F00], ip, std::strlen(ip) + 1);
  const std::vector<u32> params = {0x1F00};
  const auto t0 = std::chrono::steady_clock::now();
  one.execute(triforce::NET_MODIFY_MY_IP_ADDR, params);
  REQUIRE(wait_ms([&] { return one.link_status().cabinet == 1 && two.net.link_status().found[1]; }, 1000));
  CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(250));
}

TEST_CASE("beacon discovery and goodbye propagate immediately on UDP receipt") {
  auto wait_ms = [](const std::function<bool()>& done, int limit_ms) {
    const auto start = std::chrono::steady_clock::now();
    while (!done()) {
      if (std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(limit_ms)) return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
  };

  Cabinet one(1);
  // Confirm one's beacon socket is open before timing.
  REQUIRE(run_until({&one}, [&] {
    send_beacon(1, 2, 4, 0x4001, false);
    return one.net.link_status().found[4];
  }));
  send_beacon(1, 2, 4, 0x4001, true);
  REQUIRE(wait_ms([&] { return !one.net.link_status().found[4]; }, 1000));

  // Wait until Link is sleeping inside its 500 ms beacon interval, then inject a beacon.
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  const auto t0 = std::chrono::steady_clock::now();
  send_beacon(1, 2, 2, 0x2002, false);
  REQUIRE(wait_ms([&] { return one.net.link_status().found[2]; }, 1000));
  CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(200));

  // Sleep again, then inject goodbye: must clear well before the 500 ms beacon interval.
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  const auto t1 = std::chrono::steady_clock::now();
  send_beacon(1, 2, 2, 0x2002, true);
  REQUIRE(wait_ms([&] { return !one.net.link_status().found[2]; }, 1000));
  CHECK(std::chrono::steady_clock::now() - t1 < std::chrono::milliseconds(200));
}

TEST_CASE("listening state changes emit beacons immediately while unchanged updates preserve status") {
  auto wait_ms = [](const std::function<bool()>& done, int limit_ms) {
    const auto start = std::chrono::steady_clock::now();
    while (!done()) {
      if (std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(limit_ms)) return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
  };

  Cabinet one(1), two(2);
  REQUIRE(run_until({&one, &two}, [&] { return one.net.link_status().found[2] && two.net.link_status().found[1]; }));
  // Wait so both cabinets are mid-interval (next periodic beacon is ~440 ms away).
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  CHECK(two.connect(1, 5000) == kError);

  const auto t0 = std::chrono::steady_clock::now();
  const u32 listener1 = one.listen(5000);
  u32 client1 = kError;
  REQUIRE(wait_ms([&] {
    client1 = two.connect(1, 5000);
    return client1 != kError;
  }, 1000));
  CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(250));

  // Accept so connected status is tracked on both sides.
  u32 accepted = kError;
  REQUIRE(run_until({&one, &two}, [&] {
    if (!one.readable(listener1)) return false;
    std::memset(one.at(0x1410), 0, 4);
    accepted = one.run(triforce::NET_ACCEPT, {listener1, 0x1400, 0x1410});
    return accepted != kError;
  }));
  REQUIRE(run_until({&one, &two}, [&] { return one.net.link_status().connected[2] && two.net.link_status().connected[1]; }));

  // Drive many unchanged update_link() -> set_state() calls by opening and closing non-link sockets.
  for (int i = 0; i < 200; ++i) {
    const u32 tmp = one.run(triforce::NET_SOCKET, {2, 2, 0});
    REQUIRE(tmp != kError);
    REQUIRE(one.run(triforce::NET_CLOSESOCKET, {tmp}) == 0);
  }
  const triforce::LinkStatus st = one.net.link_status();
  CHECK(st.cabinet == 1);
  CHECK(st.found[2]);
  CHECK(st.connected[2]);
  CHECK(st.error.empty());

  // A subsequent listening change still wakes and propagates immediately.
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  const auto t1 = std::chrono::steady_clock::now();
  one.listen(5001);
  u32 client2 = kError;
  REQUIRE(wait_ms([&] {
    client2 = two.connect(1, 5001);
    return client2 != kError;
  }, 1000));
  CHECK(std::chrono::steady_clock::now() - t1 < std::chrono::milliseconds(250));
  two.run(triforce::NET_CLOSESOCKET, {client1});
  two.run(triforce::NET_CLOSESOCKET, {client2});
}

TEST_CASE("port in use reports error, interrupts retry on stop, and recovers when freed") {
  auto wait_ms = [](const std::function<bool()>& done, int limit_ms) {
    const auto start = std::chrono::steady_clock::now();
    while (!done()) {
      if (std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(limit_ms)) return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
  };

  struct SocketGuard {
    decltype(::socket(0, 0, 0)) fd;
    bool open = true;
    void close() {
      if (open) close_socket(fd), open = false;
    }
    ~SocketGuard() { close(); }
  };

  SocketGuard blocker{::socket(AF_INET, SOCK_DGRAM, 0)};
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(static_cast<u16>(kPort + 9));
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  REQUIRE(::bind(blocker.fd, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0);

  // stop() interrupts the 2 s retry sleep promptly (< 100 ms).
  {
    Cabinet blocked(1);
    REQUIRE(wait_ms([&] { return !blocked.net.link_status().error.empty(); }, 1000));
    CHECK(blocked.net.link_status().error.find("cabinet 1") != std::string::npos);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const auto t0 = std::chrono::steady_clock::now();
    blocked.net.stop_link();
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(100));
  }

  // Once the port is freed, the retry loop recovers cleanly and receives beacons immediately.
  Cabinet recovering(1);
  REQUIRE(wait_ms([&] { return !recovering.net.link_status().error.empty(); }, 1000));
  blocker.close();
  REQUIRE(wait_ms([&] { return recovering.net.link_status().error.empty(); }, 3500));
  const auto t0 = std::chrono::steady_clock::now();
  send_beacon(1, 2, 2, 0x3003, false);
  REQUIRE(wait_ms([&] { return recovering.net.link_status().found[2]; }, 1000));
  CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(250));
}

TEST_CASE("UDP burst exceeding 64 packets drains immediately without starving stop") {
  auto wait_ms = [](const std::function<bool()>& done, int limit_ms) {
    const auto start = std::chrono::steady_clock::now();
    while (!done()) {
      if (std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(limit_ms)) return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
  };

  Cabinet one(1);
  REQUIRE(run_until({&one}, [&] {
    send_beacon(1, 2, 4, 0x5001, false);
    return one.net.link_status().found[4];
  }));
  send_beacon(1, 2, 4, 0x5001, true);
  REQUIRE(wait_ms([&] { return !one.net.link_status().found[4]; }, 1000));

  // Sleep into the 500 ms poll interval, then send 96 junk packets + 1 valid beacon (> 64 batch).
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  const auto s = ::socket(AF_INET, SOCK_DGRAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(static_cast<u16>(kPort + 9));
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  const char junk[8] = {'J', 'U', 'N', 'K', '0', '0', '0', '1'};
  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < 96; ++i)
    ::sendto(s, junk, sizeof(junk), 0, reinterpret_cast<const sockaddr*>(&a), sizeof(a));
  send_beacon(1, 2, 2, 0x5002, false);
  REQUIRE(wait_ms([&] { return one.net.link_status().found[2]; }, 1000));
  CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(250));

  // Burst traffic must not starve stop().
  for (int i = 0; i < 200; ++i)
    ::sendto(s, junk, sizeof(junk), 0, reinterpret_cast<const sockaddr*>(&a), sizeof(a));
  const auto t1 = std::chrono::steady_clock::now();
  one.net.stop_link();
  CHECK(std::chrono::steady_clock::now() - t1 < std::chrono::milliseconds(200));
  close_socket(s);
}

namespace {

u32 ipv4(const char* text) {
  u32 ip = 0;
  CHECK(triforce::parse_ipv4(text, &ip));
  return ip;
}

}  // namespace

TEST_CASE("the link takes beacons and connections from local networks only") {
  using triforce::link_allows;
  const std::vector<triforce::Subnet> none;
  // This computer, always; nothing else without linking on the local network.
  CHECK(link_allows(ipv4("127.0.0.1"), false, none));
  CHECK_FALSE(link_allows(ipv4("192.168.1.20"), false, none));
  // With it, private, link-local and shared (CGNAT) addresses, but not the
  // internet.
  for (const char* a : {"127.0.0.1", "10.1.2.3", "172.16.0.5", "172.31.255.1", "192.168.1.20", "169.254.3.4",
                        "100.64.0.1", "100.127.255.254"})
    CHECK_MESSAGE(link_allows(ipv4(a), true, none), a);
  for (const char* a : {"8.8.8.8", "172.32.0.1", "100.128.0.1", "26.1.2.3", "25.1.2.3", "203.0.113.200"})
    CHECK_MESSAGE(!link_allows(ipv4(a), true, none), a);

  // A network this computer is on counts too: a virtual LAN on public
  // addresses (Radmin VPN's 26/8, Hamachi's 25/8), or a LAN on a public range.
  const std::vector<triforce::Subnet> own = {
      {ipv4("26.10.20.30"), 0xFF000000}, {ipv4("25.1.1.1"), 0xFF000000}, {ipv4("203.0.113.7"), 0xFFFFFF00}};
  for (const char* a : {"26.99.1.2", "25.200.3.4", "203.0.113.200", "192.168.1.20"})
    CHECK_MESSAGE(link_allows(ipv4(a), true, own), a);
  for (const char* a : {"8.8.8.8", "27.1.2.3", "203.0.114.1"}) CHECK_MESSAGE(!link_allows(ipv4(a), true, own), a);
  CHECK_FALSE(link_allows(ipv4("26.99.1.2"), false, own));

  // A network wider than a /8 (an odd netmask) never lets the internet in.
  const std::vector<triforce::Subnet> wide = {{ipv4("26.10.20.30"), 0}, {ipv4("26.10.20.30"), 0xFE000000}};
  for (const char* a : {"8.8.8.8", "27.1.2.3"}) CHECK_MESSAGE(!link_allows(ipv4(a), true, wide), a);
}

TEST_CASE("MediaBoard 128-byte NETWORK_BUFFER writes do not touch trinetcfg.bin, while NETWORK_COMMAND does") {
  ppc::GuestMemory mem;
  std::string err;
  REQUIRE(mem.init(24 * 1024 * 1024, &err));
  hw::Hardware hw(mem.base(), mem.mem1_size());
  disc::Image disc;
  disc.set_game_id("GGPE02");
  const auto dir = opengp_test::temp_dir("mediaboard_netcfg");
  triforce::MediaBoard mb(hw, disc, dir.string());

  std::memset(hw.ram(0x80000000, 12), 0, 12);
  u8* src = hw.ram(0x80001000, 0x100);
  u8* dst = hw.ram(0x80002000, 0x100);

  // 128-byte payload writes to ALL FIVE NETWORK_BUFFER ranges and ALLNET ranges
  // must NOT touch trinetcfg.bin, while reading NETWORK_BUFFER returns the payload.
  for (u32 i = 0; i < 0x80; ++i) src[i] = static_cast<u8>(0x50 + (i & 0x3F));
  for (const u32 buf_addr : {0x1FA00000u, 0x1FD00000u, 0x89100000u, 0x89180000u, 0x1FB00000u, 0x1EFF8000u, 0x89010000u}) {
    std::array<u32, 3> cmd = {0x000000AAu, buf_addr >> 2, 0x80u};  // DI_WRITE
    u32 imm = 0;
    CHECK(mb.execute(cmd, imm, 0x80001000u, 0x80u));
  }
  const auto cfg_path = dir / "trinetcfg.bin";
  CHECK(std::filesystem::file_size(cfg_path) == 0);
  {
    std::memset(dst, 0, 0x80);
    std::array<u32, 3> cmd = {0x000000A8u, 0x89100000u >> 2, 0x80u};  // DI_READ
    u32 imm = 0;
    CHECK(mb.execute(cmd, imm, 0x80002000u, 0x80u));
    CHECK(std::memcmp(dst, src, 0x80) == 0);
  }

  // Legitimate 128-byte netcfg writes (offset 0, NETWORK_COMMAND_ADDRESS1, and
  // NETWORK_COMMAND_ADDRESS2) MUST all persist to trinetcfg.bin.
  u8 tag = 1;
  for (const u32 cfg_addr : {0x00000000u, 0x1F800200u, 0x89040200u}) {
    for (u32 i = 0; i < 0x80; ++i) src[i] = static_cast<u8>(tag + (i & 0x1F));
    std::array<u32, 3> cmd = {0x000000AAu, cfg_addr >> 2, 0x80u};  // DI_WRITE
    u32 imm = 0;
    CHECK(mb.execute(cmd, imm, 0x80001000u, 0x80u));
    CHECK(std::filesystem::file_size(cfg_path) == 0x80);
    std::ifstream f(cfg_path, std::ios::binary);
    u8 on_disk[0x80]{};
    f.read(reinterpret_cast<char*>(on_disk), sizeof(on_disk));
    CHECK(std::memcmp(on_disk, src, 0x80) == 0);
    ++tag;
  }
}

TEST_CASE("slow-peer stream backpressure preserves exact byte order across Socket::queued") {
  std::vector<u8> memory(0x40000, 0);
  triforce::Network net([&](u32 a) {
    return a >= 0x1000 && a < 0x1000 + memory.size() ? std::span<u8>(memory).subspan(a - 0x1000) : std::span<u8>();
  });
  auto at = [&](u32 a) -> u8* { return &memory[a - 0x1000]; };
  auto run = [&](u16 cmd, std::initializer_list<u32> params) {
    const std::vector<u32> p(params);
    return net.execute(cmd, p);
  };
  auto put_addr = [&](u32 a, u32 ip, u16 port) {
    u8* p = at(a);
    std::memset(p, 0, 16);
    p[0] = 16, p[1] = 2, p[2] = static_cast<u8>(port >> 8), p[3] = static_cast<u8>(port);
    p[4] = static_cast<u8>(ip >> 24), p[5] = static_cast<u8>(ip >> 16), p[6] = static_cast<u8>(ip >> 8),
        p[7] = static_cast<u8>(ip);
  };

  const auto lfd = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in sa{};
  sa.sin_family = AF_INET;
  sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t ssz = sizeof(sa);
  REQUIRE(::bind(lfd, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) == 0);
  REQUIRE(::getsockname(lfd, reinterpret_cast<sockaddr*>(&sa), &ssz) == 0);
  REQUIRE(::listen(lfd, 4) == 0);
  const u16 port = ntohs(sa.sin_port);

  net.add_route({0xC0A81D97, 5000}, {0x7F000001, port});
  const u32 cfd = run(triforce::NET_SOCKET, {2, 1, 0});
  REQUIRE(cfd != kError);
  put_addr(0x1000, 0xC0A81D97, 5000);
  REQUIRE(run(triforce::NET_CONNECT, {cfd, 0x1000, 16}) == 0);

  const auto pfd = ::accept(lfd, nullptr, nullptr);
  int small = 4096;
  ::setsockopt(pfd, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&small), sizeof(small));
  // Disable Nagle so small slow-peer drains don't hit Linux's 40 ms delayed-ACK stall.
  std::memset(at(0x1300), 0, 4);
  at(0x1300)[0] = 1;
  REQUIRE(run(triforce::NET_SET_SOCK_OPT, {cfd, 6, 1, 0x1300, 4}) == 0);

  // Stream 512 KiB of deterministic bytes while draining in 2 KiB chunks
  // so Socket::queued buffers, advances queued_offset, and compacts repeatedly.
  constexpr std::size_t kTotal = 512 * 1024;
  constexpr u32 kChunk = 16384;
  std::vector<u8> expected(kTotal);
  for (std::size_t i = 0; i < kTotal; ++i) expected[i] = static_cast<u8>((i * 31 + 7) & 0xFF);

  std::vector<u8> received;
  received.reserve(kTotal);
  std::size_t sent = 0;
  std::memset(at(0x1200), 0, 8);  // 0ms timeout
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
  while (received.size() < kTotal && std::chrono::steady_clock::now() < deadline) {
    if (sent < kTotal && sent - received.size() < 256 * 1024) {
      const u32 n = static_cast<u32>(std::min<std::size_t>(kChunk, kTotal - sent));
      std::memcpy(at(0x2000), expected.data() + sent, n);
      REQUIRE(run(triforce::NET_SEND, {cfd, 0x2000, n}) == n);
      sent += n;
    }
    std::memset(at(0x1100), 0, 32);
    at(0x1100)[cfd / 8] = static_cast<u8>(1 << (cfd % 8));
    (void)run(triforce::NET_SELECT, {64, 0x1100, 0, 0, 0x1200});

    char rbuf[2048];
#ifdef _WIN32
    WSAPOLLFD rp{pfd, POLLRDNORM, 0};
    if (WSAPoll(&rp, 1, 5) > 0) {
#else
    pollfd rp{pfd, POLLIN, 0};
    if (::poll(&rp, 1, 5) > 0) {
#endif
      const auto r = ::recv(pfd, rbuf, static_cast<int>(sizeof(rbuf)), 0);
      REQUIRE(r > 0);
      received.insert(received.end(), reinterpret_cast<const u8*>(rbuf), reinterpret_cast<const u8*>(rbuf) + r);
    }
  }
  REQUIRE(received.size() == kTotal);
  CHECK(received == expected);

  CHECK(run(triforce::NET_CLOSESOCKET, {cfd}) == 0);
  close_socket(pfd);
  close_socket(lfd);
}

TEST_CASE("Network::stop_link cancels a blocking select() promptly") {
  std::vector<u8> memory(0x4000, 0);
  triforce::Network net([&](u32 a) {
    return a >= 0x1000 && a < 0x1000 + memory.size() ? std::span<u8>(memory).subspan(a - 0x1000) : std::span<u8>();
  });
  auto at = [&](u32 a) -> u8* { return &memory[a - 0x1000]; };
  auto run = [&](u16 cmd, std::initializer_list<u32> params) {
    const std::vector<u32> p(params);
    return net.execute(cmd, p);
  };

  const u32 fd = run(triforce::NET_SOCKET, {2, 1, 0});
  REQUIRE(fd != kError);
  u8* addr = at(0x1000);
  std::memset(addr, 0, 16);
  addr[0] = 16, addr[1] = 2;  // AF_INET, port 0 (ephemeral)
  REQUIRE(run(triforce::NET_BIND, {fd, 0x1000, 16}) == 0);
  REQUIRE(run(triforce::NET_LISTEN, {fd, 1}) == 0);
  std::memset(at(0x1100), 0, 32);
  at(0x1100)[fd / 8] = static_cast<u8>(1 << (fd % 8));
  // 2-second timeout (little-endian seconds = 2, usec = 0)
  std::memset(at(0x1200), 0, 8);
  at(0x1200)[0] = 2;

  std::chrono::steady_clock::time_point stopped_at;
  std::thread stopper([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    stopped_at = std::chrono::steady_clock::now();
    net.stop_link();
  });
  CHECK(run(triforce::NET_SELECT, {64, 0x1100, 0, 0, 0x1200}) == 0);
  const auto elapsed = std::chrono::steady_clock::now() - stopped_at;
  stopper.join();
  CHECK(elapsed < std::chrono::milliseconds(300));
}
