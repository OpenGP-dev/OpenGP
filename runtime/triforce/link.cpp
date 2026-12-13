// SPDX-License-Identifier: GPL-3.0-or-later

#include "triforce/link.h"

#include <algorithm>
#include <cstring>
#include <random>

#include "triforce/network_log.h"

namespace triforce {

namespace {

constexpr int kPortsPerCabinet = 10;
// 1: OpenGP 0.4.0 and 1.0.0. 2: OpenGP 1.0.1 (TCP_NODELAY; the beacon carries
// OpenGP's version). The first six bytes of the hello and the beacon (magic,
// version, cabinet) stay the same in every version, so that any OpenGP can
// tell another version's.
constexpr u8 kLinkVersion = 2;
constexpr std::size_t kBeaconSize = 40, kBeaconVersionAt = 24, kBeaconVersionSize = 16;
constexpr std::size_t kMaxIncoming = 8;                    // connections waiting on a link listener
constexpr auto kAcceptTimeout = std::chrono::seconds(30);  // ... for the game to take them
constexpr auto kBeaconInterval = std::chrono::milliseconds(500);
constexpr auto kPeerTimeout = std::chrono::seconds(5);  // a cabinet not heard from for this long is gone
constexpr auto kHelloTimeout = std::chrono::seconds(5);
constexpr auto kClashTimeout = std::chrono::seconds(3);

// A cabinet's ports on the host (see LinkOptions): the one for a game port,
// and the one that takes the beacons.
u16 host_port(u16 first, int cabinet, u16 game_port) {
  return static_cast<u16>(first + (cabinet - 1) * kPortsPerCabinet + (game_port - kGamePort));
}
u16 beacon_port(u16 first, int cabinet) { return static_cast<u16>(first + (cabinet - 1) * kPortsPerCabinet + 9); }

GameTag game_tag(const std::string& id) {
  GameTag tag{};
  std::memcpy(tag.data(), id.data(), std::min(id.size(), tag.size()));
  return tag;
}

// A connection's first bytes: "OGPL", the version, the cabinet, 2 bytes of 0,
// the game.
void write_hello(u8* p, int cabinet, const GameTag& game) {
  std::memset(p, 0, kHelloSize);
  std::memcpy(p, "OGPL", 4);
  p[4] = kLinkVersion;
  p[5] = static_cast<u8>(cabinet);
  std::memcpy(p + 8, game.data(), game.size());
}

// The cabinet a hello is from, or 0 if it is not one from the same game.
int read_hello(const u8* p, const GameTag& game) {
  if (std::memcmp(p, "OGPL", 4) != 0 || p[4] != kLinkVersion || std::memcmp(p + 8, game.data(), game.size()) != 0)
    return 0;
  return p[5] >= 1 && p[5] <= kCabinets ? p[5] : 0;
}

// A beacon: "OGPB", the version, the cabinet, the ports it listens on (bit k
// for 5000 + k, big endian), the sender's random number (to tell its own
// beacons and another cabinet with the same number apart), the game, flags
// (bit 0: leaving), 3 bytes of 0, and OpenGP's version (16 bytes, padded with
// zeros).
struct Beacon {
  int cabinet = 0;
  u16 listening = 0;
  u32 nonce = 0;
  bool leaving = false;  // the cabinet is stopping
};

// This computer, and the private, link-local and shared (CGNAT, used by
// virtual LANs such as Tailscale) ranges (see link_allows).
bool is_loopback(u32 ip) { return (ip >> 24) == 127; }
bool is_local_network(u32 ip) {
  return is_loopback(ip) || (ip >> 24) == 10 || (ip >> 20) == (0xAC10u >> 4) || (ip >> 16) == 0xC0A8 ||
         (ip >> 16) == 0xA9FE || (ip >> 22) == (0x6440u >> 6);
}

// A beacon from OpenGP at all (any version, any game): its version byte.
bool beacon_magic(const u8* p, std::size_t size, u8* version) {
  if (size < 6 || std::memcmp(p, "OGPB", 4) != 0) return false;
  *version = p[4];
  return true;
}

void write_beacon(u8* p, const Beacon& b, const GameTag& game, const std::string& version) {
  std::memset(p, 0, kBeaconSize);
  std::memcpy(p + kBeaconVersionAt, version.data(), std::min(version.size(), kBeaconVersionSize));
  std::memcpy(p, "OGPB", 4);
  p[4] = kLinkVersion;
  p[5] = static_cast<u8>(b.cabinet);
  p[6] = static_cast<u8>(b.listening >> 8), p[7] = static_cast<u8>(b.listening);
  p[8] = static_cast<u8>(b.nonce >> 24), p[9] = static_cast<u8>(b.nonce >> 16);
  p[10] = static_cast<u8>(b.nonce >> 8), p[11] = static_cast<u8>(b.nonce);
  std::memcpy(p + 12, game.data(), game.size());
  p[20] = b.leaving ? 1 : 0;
}

bool read_beacon(const u8* p, std::size_t size, const GameTag& game, Beacon* b) {
  if (size < kBeaconSize || std::memcmp(p, "OGPB", 4) != 0 || p[4] != kLinkVersion ||
      std::memcmp(p + 12, game.data(), game.size()) != 0 || p[5] < 1 || p[5] > kCabinets)
    return false;
  b->cabinet = p[5];
  b->listening = static_cast<u16>((p[6] << 8) | p[7]);
  b->nonce = (u32{p[8]} << 24) | (u32{p[9]} << 16) | (u32{p[10]} << 8) | p[11];
  b->leaving = p[20] & 1;
  return true;
}

}  // namespace

bool link_allows(u32 ip, bool lan, std::span<const Subnet> networks) {
  if (is_loopback(ip)) return true;
  if (!lan) return false;
  // One of this computer's networks counts if it is no wider than a /8 (as
  // Radmin VPN's and Hamachi's are), so that an odd netmask never lets the
  // internet in.
  return is_local_network(ip) || std::any_of(networks.begin(), networks.end(), [ip](const Subnet& n) {
           return (n.mask >> 24) == 0xFF && (ip & n.mask) == (n.ip & n.mask);
         });
}

bool Link::Peer::from(u32 a) const { return std::find(addresses.begin(), addresses.end(), a) != addresses.end(); }

Link::Link(const LinkOptions& options)
    : options_(options), game_(game_tag(options.game)), nonce_(std::random_device{}()) {
  thread_ = std::thread([this] { run(); });
}

Link::~Link() { stop(); }

void Link::stop() {
  std::call_once(stopped_, [this] {
    {
      std::lock_guard lock(mutex_);
      stop_ = true;
    }
    wake_.notify_all();
    thread_.join();
  });
}

void Link::set_cabinet(int cabinet) {
  std::lock_guard lock(mutex_);
  cabinet_ = cabinet;
}

void Link::set_state(u16 listening, u8 outgoing, u8 incoming) {
  bool changed = false;
  {
    std::lock_guard lock(mutex_);
    changed = listening != listening_;
    if (changed) changed_ = true;  // tell the others at once
    listening_ = listening;
    outgoing_ = outgoing;
    incoming_ = incoming;
  }
  if (changed) wake_.notify_all();
}

bool Link::allows(u32 ip) const {
  std::lock_guard lock(mutex_);
  return link_allows(ip, options_.lan, networks_);
}

bool Link::peer(int cabinet, Peer* out) const {
  std::lock_guard lock(mutex_);
  if (!found(cabinet, Clock::now())) return false;
  *out = peers_[cabinet];
  return true;
}

LinkStatus Link::status() const {
  std::lock_guard lock(mutex_);
  const Clock::time_point now = Clock::now();
  LinkStatus s;
  s.on = true;
  s.cabinet = cabinet_;
  for (int n = 1; n <= kCabinets; ++n) {
    s.found[n] = n != cabinet_ && found(n, now);
    s.connected[n] = ((outgoing_ | incoming_) >> n) & 1;
    s.linked[n] = ((outgoing_ & incoming_) >> n) & 1;
  }
  s.clash = clash_seen_ != Clock::time_point{} && now - clash_seen_ < kClashTimeout;
  s.error = error_;
  for (const auto& [ip, other] : incompatible_)
    if (now - other.seen < kPeerTimeout) s.incompatible.push_back(ipv4_string(ip) + " (" + other.version + ")");
  return s;
}

Endpoint Link::listen_address(int own, u16 game_port) const {
  return {options_.lan ? INADDR_ANY : INADDR_LOOPBACK, host_port(options_.port, own, game_port)};
}

bool Link::route(Endpoint to, int own, Endpoint* host) const {
  const int cabinet = cabinet_at(to.ip);
  Peer other;
  if (cabinet == own || !peer(cabinet, &other) || !(other.listening & game_port_bit(to.port))) return false;
  *host = {other.ip, host_port(options_.port, cabinet, to.port)};
  return true;
}

bool Link::greet(HostSocket connection, int own) const {
  set_no_delay(connection);
  u8 hello[kHelloSize];
  write_hello(hello, own, game_);
  return ::send(connection, reinterpret_cast<const char*>(hello), static_cast<int>(kHelloSize), kSendFlags) ==
         static_cast<int>(kHelloSize);
}

bool Link::found(int cabinet, Clock::time_point now) const {
  return peers_[cabinet].seen != Clock::time_point{} && now - peers_[cabinet].seen < kPeerTimeout;
}

void Link::run() {
  std::unique_lock lock(mutex_);
  while (!stop_) {
    const Clock::time_point now = Clock::now();
    const int cabinet = cabinet_;
    const u16 listening = listening_;
    const bool changed = changed_;
    changed_ = false;
    lock.unlock();
    if (cabinet && socket_cabinet_ != cabinet && now >= next_open_) open(cabinet, now);
    if (socket_ != kNoSocket) {
      if (options_.lan && now >= next_networks_) {
        std::vector<Subnet> networks;
        broadcasts_ = broadcast_addresses(&networks);  // networks come and go
        next_networks_ = now + std::chrono::seconds(10);
        std::lock_guard network_lock(mutex_);
        networks_ = std::move(networks);
      }
      receive();
      if (changed || now >= next_beacon_) {
        send(listening, false);
        next_beacon_ = now + kBeaconInterval;
      }
    }
    lock.lock();
    wake_.wait_for(lock, std::chrono::milliseconds(20), [this] { return stop_ || changed_; });
  }
  lock.unlock();
  if (socket_ != kNoSocket) {
    send(0, true);  // so the others know at once
    close_host(socket_);
  }
}

void Link::open(int cabinet, Clock::time_point now) {
  if (socket_ != kNoSocket) close_host(socket_), socket_ = kNoSocket;
  socket_cabinet_ = 0;
  const u16 port = beacon_port(options_.port, cabinet);
  const HostSocket b = open_host(SOCK_DGRAM);
  if (b == kNoSocket) return;
  const int on = 1;
  if (options_.lan) ::setsockopt(b, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&on), sizeof(on));
  ignore_unreachable_ports(b);  // a beacon sent to a cabinet that is not there
  const sockaddr_in a = host_address({options_.lan ? INADDR_ANY : INADDR_LOOPBACK, port});
  std::string error;
  if (::bind(b, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0) {
    socket_ = b;
    socket_cabinet_ = cabinet;
    net_log("link: cabinet %d, beacons on port %u%s", cabinet, port, options_.lan ? " (local network)" : "");
  } else {
    close_host(b);
    error = "Port " + std::to_string(port) + " is in use: is another OpenGP playing cabinet " +
            std::to_string(cabinet) + "?";
    net_log("link: %s", error.c_str());
    next_open_ = now + std::chrono::seconds(2);
  }
  std::lock_guard lock(mutex_);
  error_ = std::move(error);
}

void Link::receive() {
  for (int i = 0; i < 64; ++i) {
    u8 data[128];
    sockaddr_in from{};
    socklen_t from_len = sizeof(from);
    const auto r = ::recvfrom(socket_, reinterpret_cast<char*>(data), sizeof(data), 0,
                              reinterpret_cast<sockaddr*>(&from), &from_len);
    if (r < 0) {
      if (would_block(host_error())) break;
      continue;
    }
    const Clock::time_point now = Clock::now();
    const u32 ip = ntohl(from.sin_addr.s_addr);
    u8 version = 0;
    if (!beacon_magic(data, static_cast<std::size_t>(r), &version)) continue;
    // Only from this computer, or with linking on the local network, from
    // an address on one: never from the internet. The log says so once for
    // each address (the first 16), so a cabinet never found has a reason.
    if (!allows(ip)) {
      if (refused_.size() < 16 && refused_.insert(ip).second)
        net_log("link: a beacon from %s is not from a local network; ignored", ipv4_string(ip).c_str());
      continue;
    }
    if (version != kLinkVersion) {
      // Another version of OpenGP: it cannot link with this one, but the
      // player should know it is there.
      std::string name = "an older OpenGP";
      if (version > kLinkVersion) name = "a newer OpenGP";
      if (version >= 2 && static_cast<std::size_t>(r) >= kBeaconVersionAt + kBeaconVersionSize) {
        const char* v = reinterpret_cast<const char*>(data + kBeaconVersionAt);
        name = "OpenGP " + std::string(v, strnlen(v, kBeaconVersionSize));
      }
      std::lock_guard lock(mutex_);
      if (!incompatible_.count(ip)) net_log("link: %s at %s cannot link with this one", name.c_str(), ipv4_string(ip).c_str());
      if (incompatible_.size() < 16 || incompatible_.count(ip)) incompatible_[ip] = {name, now};
      continue;
    }
    Beacon b;
    if (!read_beacon(data, static_cast<std::size_t>(r), game_, &b) || b.nonce == nonce_) continue;
    std::lock_guard lock(mutex_);
    if (b.cabinet == socket_cabinet_) {
      if (!b.leaving) clash_seen_ = now;
      continue;
    }
    Peer& p = peers_[b.cabinet];
    const bool known = found(b.cabinet, now);
    // A number belongs to the cabinet that has it until that one leaves or
    // goes quiet, so a second cabinet given the same number by mistake
    // cannot take it over or send it away. This is no guard against a
    // hostile computer on the network, which sees the random number in
    // every beacon: linked cabinets trust their network.
    if (known && p.nonce != b.nonce) continue;
    if (b.leaving) {
      if (known) net_log("link: cabinet %d left", b.cabinet);
      p = {};
      continue;
    }
    if (!known) {
      net_log("link: found cabinet %d at %s", b.cabinet, ipv4_string(ip).c_str());
      p = {};
      p.nonce = b.nonce;
    }
    // A cabinet on this computer is heard both on the loopback interface
    // and by broadcast: connect to it on the loopback interface.
    if (!known || !is_loopback(p.ip) || is_loopback(ip)) p.ip = ip;
    if (!p.from(ip)) {
      const auto slot = std::find(p.addresses.begin(), p.addresses.end(), 0u);
      if (slot != p.addresses.end()) *slot = ip;
    }
    p.listening = b.listening;
    p.seen = now;
  }
}

// To the other cabinets on this computer, and with linking on the local
// network to every cabinet's port there (this one's too: a cabinet with
// the same number answers), by broadcast and to each cabinet found there
// (broadcasts get lost, on Wi-Fi especially).
void Link::send(u16 listening, bool leaving) {
  u8 data[kBeaconSize];
  write_beacon(data, {socket_cabinet_, listening, nonce_, leaving}, game_, options_.version);
  auto send_to = [&](u32 ip, u16 port) {
    const sockaddr_in to = host_address({ip, port});
    ::sendto(socket_, reinterpret_cast<const char*>(data), sizeof(data), 0, reinterpret_cast<const sockaddr*>(&to),
             sizeof(to));
  };
  const Clock::time_point now = Clock::now();
  std::array<u32, kCabinets + 1> found_at{};
  {
    std::lock_guard lock(mutex_);
    for (int n = 1; n <= kCabinets; ++n)
      if (found(n, now)) found_at[n] = peers_[n].ip;
  }
  for (int n = 1; n <= kCabinets; ++n) {
    const u16 port = beacon_port(options_.port, n);
    if (n != socket_cabinet_) send_to(INADDR_LOOPBACK, port);
    if (!options_.lan) continue;
    for (const u32 broadcast : broadcasts_) send_to(broadcast, port);
    if (found_at[n] && (found_at[n] >> 24) != 127) send_to(found_at[n], port);
  }
}

LinkListener::~LinkListener() {
  for (const Incoming& in : incoming_) close_host(in.host);
}

void LinkListener::poll(HostSocket listener, const Link& link, int own) {
  const Link::Clock::time_point now = Link::Clock::now();
  for (int i = 0; i < 4; ++i) {
    sockaddr_in from{};
    socklen_t from_len = sizeof(from);
    const HostSocket h = ::accept(listener, reinterpret_cast<sockaddr*>(&from), &from_len);
    if (h == kNoSocket) break;
    // Only from an address the beacons are taken from (Link::allows), so that
    // nothing else holds a place a cabinet needs.
    if (const u32 ip = ntohl(from.sin_addr.s_addr); !link.allows(ip)) {
      net_log("link: a connection from %s is not from a local network; closed", ipv4_string(ip).c_str());
      close_host(h);
      continue;
    }
    // A few cabinets connect at a time: anything past that is turned away.
    if (incoming_.size() >= kMaxIncoming) {
      net_log("link: too many connections waiting; one from %s closed", ipv4_string(ntohl(from.sin_addr.s_addr)).c_str());
      close_host(h);
      continue;
    }
    set_nonblocking(h);
    set_no_inherit(h);
    set_no_delay(h);
    Incoming in;
    in.host = h;
    in.from = {ntohl(from.sin_addr.s_addr), ntohs(from.sin_port)};
    in.since = now;
    incoming_.push_back(in);
  }
  for (auto it = incoming_.begin(); it != incoming_.end();) {
    Incoming& in = *it;
    bool drop = false;
    if (!in.cabinet) {
      const auto r = ::recv(in.host, reinterpret_cast<char*>(in.hello.data() + in.received),
                            static_cast<int>(kHelloSize - in.received), 0);
      if (r > 0) in.received += static_cast<std::size_t>(r);
      else if (r == 0 || !would_block(host_error())) drop = true;
      if (in.received == kHelloSize) {
        in.cabinet = read_hello(in.hello.data(), link.game());
        if (!in.cabinet || in.cabinet == own) {
          net_log("link: a connection from %s is not another cabinet of this game", ipv4_string(in.from.ip).c_str());
          drop = true;
        }
      } else if (!drop && now - in.since > kHelloTimeout) {
        drop = true;
      }
    }
    if (!drop && in.cabinet && !in.ready) {
      // The cabinet it says it is must be one whose beacons came from that
      // address (or one on this computer); until it is known, it waits.
      Link::Peer peer;
      if (link.peer(in.cabinet, &peer)) {
        in.ready = peer.from(in.from.ip) || is_loopback(in.from.ip);
        if (!in.ready) {
          net_log("link: a connection from %s says it is cabinet %d, which is elsewhere", ipv4_string(in.from.ip).c_str(),
                  in.cabinet);
          drop = true;
        }
      } else if (now - in.since > kHelloTimeout) {
        drop = true;
      }
    }
    if (!drop && in.ready && now - in.since > kAcceptTimeout) drop = true;  // the game never took it
    if (drop) {
      close_host(in.host);
      it = incoming_.erase(it);
    } else {
      ++it;
    }
  }
}

bool LinkListener::ready() const {
  return std::any_of(incoming_.begin(), incoming_.end(), [](const Incoming& in) { return in.ready; });
}

bool LinkListener::take(Connection* out) {
  const auto in = std::find_if(incoming_.begin(), incoming_.end(), [](const Incoming& i) { return i.ready; });
  if (in == incoming_.end()) return false;
  *out = {in->host, in->cabinet, in->from.port};
  incoming_.erase(in);
  return true;
}

}  // namespace triforce
