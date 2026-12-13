// SPDX-License-Identifier: GPL-3.0-or-later
//
// Linked cabinets (see LinkOptions in network.h), as the media board's
// network uses them: where a cabinet's ports are on the host, the beacons
// with which the cabinets find each other, and the connections from other
// cabinets waiting on one of the game's link ports.
#pragma once

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "triforce/host_socket.h"
#include "triforce/network.h"

namespace triforce {

constexpr u32 kFirstCabinet = 0xC0A81D96;  // 192.168.29.150, cabinet 1
constexpr int kCabinets = 4;
constexpr u16 kGamePort = 5000;
constexpr u16 kGamePorts = 9;            // 5000-5008: a cabinet moves on to the next when it listens again
constexpr u32 kLinkConnectWaitMs = 500;  // a cabinet on the network answers in a few ms
constexpr std::size_t kHelloSize = 16;   // a connection's first bytes: who it is from

// The cabinet at a game address (1-4), or 0, and the address of a cabinet.
inline int cabinet_at(u32 ip) {
  return ip >= kFirstCabinet && ip < kFirstCabinet + kCabinets ? static_cast<int>(ip - kFirstCabinet) + 1 : 0;
}
inline u32 cabinet_address(int cabinet) { return kFirstCabinet + static_cast<u32>(cabinet - 1); }

// The ports the games link on, and one's bit in a set of them (bit k for
// 5000 + k).
inline bool is_game_port(u16 port) { return port >= kGamePort && port < kGamePort + kGamePorts; }
inline u16 game_port_bit(u16 port) { return static_cast<u16>(1u << (port - kGamePort)); }

using GameTag = std::array<u8, 8>;  // the game's ID, padded with zeros

// Finding the other cabinets: the beacons. They run on a thread of their own
// from the moment the game has given itself its number, whatever the game is
// doing, so that the others are known before the game looks for them: it
// does that for a moment only, as it starts (the cabinet's 60-second LINK
// screen is skipped), and then only waits for them to connect.
class Link {
 public:
  using Clock = std::chrono::steady_clock;

  struct Peer {
    u32 ip = 0;  // where it is (host byte order): this computer's loopback when it is here
    u16 listening = 0;
    u32 nonce = 0;  // its random number: the number is its until it leaves or goes quiet
    std::array<u32, 4> addresses{};  // the addresses its beacons came from (its connections must too)
    Clock::time_point seen{};
    bool from(u32 a) const;
  };

  explicit Link(const LinkOptions& options);
  ~Link();

  // Says goodbye to the other cabinets and stops the thread.
  void stop();

  const GameTag& game() const { return game_; }

  // From the game's thread: its number (0 for none yet), the ports it
  // listens on (bit k for 5000 + k) and the cabinets it has connected to and
  // that have connected to it (bit n for cabinet n).
  void set_cabinet(int cabinet);
  void set_state(u16 listening, u8 outgoing, u8 incoming);

  // Whether beacons and connections may come from `ip` (link_allows, with
  // this computer's networks).
  bool allows(u32 ip) const;
  // A cabinet heard from recently.
  bool peer(int cabinet, Peer* out) const;

  LinkStatus status() const;

  // Where on the host cabinet `own` listens for the game's port `game_port`:
  // its host port for it (see LinkOptions), on the loopback interface unless
  // linking on the local network is on.
  Endpoint listen_address(int own, u16 game_port) const;

  // Where on the host cabinet `own`'s connection to `to` (another cabinet's
  // game address and port) goes. False if that cabinet has not said it
  // listens there: a connection is never left waiting for one that is not
  // there.
  bool route(Endpoint to, int own, Endpoint* host) const;

  // Starts a connection cabinet `own` has made to another: its writes go at
  // once, and it begins with the hello that says who it is from. False if
  // the hello could not be sent.
  bool greet(HostSocket connection, int own) const;

 private:
  bool found(int cabinet, Clock::time_point now) const;
  void run();
  void open(int cabinet, Clock::time_point now);
  void receive();
  void send(u16 listening, bool leaving);

  const LinkOptions options_;
  const GameTag game_;
  const u32 nonce_;

  mutable std::mutex mutex_;  // for what follows, up to the thread's own
  std::condition_variable wake_;
  bool stop_ = false;
  int cabinet_ = 0;
  u16 listening_ = 0;
  u8 outgoing_ = 0, incoming_ = 0;
  bool changed_ = false;
  std::array<Peer, kCabinets + 1> peers_{};
  struct Incompatible {
    std::string version;
    Clock::time_point seen;
  };
  std::map<u32, Incompatible> incompatible_;  // by address
  Clock::time_point clash_seen_{};
  std::string error_;
  std::vector<Subnet> networks_;  // this computer's, with linking on the local network

  // The thread's own.
  HostSocket socket_ = kNoSocket;  // bound to this cabinet's beacon port
  int socket_cabinet_ = 0;         // ... for this number
  std::vector<u32> broadcasts_;    // where the beacons go on the local network
  std::set<u32> refused_;          // addresses whose beacons were refused (in the log once)
  Clock::time_point next_beacon_{}, next_open_{}, next_networks_{};
  std::thread thread_;
  std::once_flag stopped_;
};

// The connections from other cabinets waiting on one of the game's link
// ports. Each starts with a hello that names its cabinet and its game; the
// game can take it once the hello has come, from an address that cabinet's
// beacons come from.
class LinkListener {
 public:
  LinkListener() = default;
  ~LinkListener();
  LinkListener(const LinkListener&) = delete;
  LinkListener& operator=(const LinkListener&) = delete;

  // Takes the connections waiting on `listener`, the port's host socket, and
  // reads their hellos. `own` is this cabinet's number.
  void poll(HostSocket listener, const Link& link, int own);

  // Whether a connection is ready for the game.
  bool ready() const;

  // A connection as the game takes it: its host socket, now the game's, the
  // cabinet it is from and the port it came from.
  struct Connection {
    HostSocket host = kNoSocket;
    int cabinet = 0;
    u16 port = 0;
  };
  // The first connection that is ready. False if none is.
  bool take(Connection* out);

 private:
  // A connection whose hello may not all have come yet.
  struct Incoming {
    HostSocket host = kNoSocket;
    Endpoint from;
    std::array<u8, kHelloSize> hello{};
    std::size_t received = 0;
    int cabinet = 0;     // who it says it is, once the hello has come
    bool ready = false;  // ... and it comes from that cabinet's address: the game can take it
    Link::Clock::time_point since;
  };
  std::vector<Incoming> incoming_;
};

}  // namespace triforce
