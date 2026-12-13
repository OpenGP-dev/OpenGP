// SPDX-License-Identifier: GPL-3.0-or-later
//
// Based on the socket commands of Dolphin's DVD/AMMediaboard.cpp (Copyright
// Dolphin Emulator Project, GPL-2.0-or-later).

#include "triforce/network.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "triforce/host_socket.h"
#include "triforce/link.h"
#include "triforce/network_log.h"

namespace triforce {

namespace {

// The host's errors as the board reports them.
u32 status_for(int error) {
  if (would_block(error)) return SSC_EWOULDBLOCK;
  switch (error) {
    case kHostConnRefused: return SSC_ECONNREFUSED;
    case kHostTimedOut: return SSC_ETIMEDOUT;
    case kHostUnreachable:
    case kNetUnreachable: return SSC_EHOSTUNREACH;
    case kHostAddrInUse: return SSC_EADDRINUSE;
    case kHostNotConnected: return SSC_ENOTCONN;
    default: return SSC_EBADF;
  }
}

// ---- The guest's structures ------------------------------------------------------------------------

// sockaddr_in as the board's VxWorks has it: length, family, then the port
// and address in network byte order, and 8 bytes of padding.
constexpr u32 kGuestAddressSize = 16;
constexpr u8 kGuestFamilyInet = 2;

Endpoint read_address(const u8* p) {
  return {(u32{p[4]} << 24) | (u32{p[5]} << 16) | (u32{p[6]} << 8) | p[7], static_cast<u16>((p[2] << 8) | p[3])};
}

void write_address(u8* p, Endpoint e) {
  std::memset(p, 0, kGuestAddressSize);
  p[0] = kGuestAddressSize;
  p[1] = kGuestFamilyInet;
  p[2] = static_cast<u8>(e.port >> 8), p[3] = static_cast<u8>(e.port);
  p[4] = static_cast<u8>(e.ip >> 24), p[5] = static_cast<u8>(e.ip >> 16);
  p[6] = static_cast<u8>(e.ip >> 8), p[7] = static_cast<u8>(e.ip);
}

// fd_set: 256 bits, socket n at bit n % 8 of byte n / 8 (little-endian words).
constexpr u32 kFdSetSize = 32;

u32 le32(const u8* p) { return u32{p[0]} | (u32{p[1]} << 8) | (u32{p[2]} << 16) | (u32{p[3]} << 24); }
void put_le32(u8* p, u32 v) {
  p[0] = static_cast<u8>(v), p[1] = static_cast<u8>(v >> 8), p[2] = static_cast<u8>(v >> 16), p[3] = static_cast<u8>(v >> 24);
}

// Socket types and options: BSD's values.
constexpr u32 kGuestStream = 1, kGuestDatagram = 2;
constexpr u32 kGuestSolSocket = 0xFFFF, kGuestIpprotoTcp = 6;
constexpr u32 kGuestReuseAddr = 0x0004, kGuestKeepAlive = 0x0008, kGuestBroadcast = 0x0020;
constexpr u32 kGuestTcpNoDelay = 0x0001;

// Never block the game for longer than this in one command.
constexpr int kMaxWaitMs = 2000;

constexpr std::size_t kMaxQueued = 1 << 20;  // bytes a stream connection holds for a slow reader

constexpr u32 kError = 0xFFFFFFFF;

}  // namespace

// A guest socket: a host socket until it connects to a service.
struct Network::Socket {
  HostSocket host = kNoSocket;
  std::unique_ptr<ServiceConnection> service;
  u32 type = kGuestStream;
  u32 connect_timeout_ms = 2000;
  Endpoint peer;  // the address the game connected to

  // Linked cabinets.
  bool link_listener = false;  // bound to one of the game's link ports: connections start with a hello
  u16 game_port = 0;           // ... that one
  bool listening = false;
  LinkListener incoming;       // ... and the connections waiting there for the game to take them
  int cabinet = 0;             // the cabinet at the other end of a connection
  bool accepted = false;       // ... which it made
  std::string queued;          // bytes the game sent that the host could not take yet (stream sockets)
  u64 sent = 0, received = 0;  // bytes, for the log

  ~Socket() {
    if (host != kNoSocket) close_host(host);
  }
  // Bytes the service has for the game.
  std::size_t pending() const { return service ? service->out_.size() - service->out_pos_ : 0; }
};

Network::Network(std::function<std::span<u8>(u32)> memory) : memory_(std::move(memory)) { start_host_sockets(); }

Network::~Network() {
  for (auto& s : sockets_) s.reset();
  link_.reset();
  stop_host_sockets();
}

void Network::add_service(Endpoint address, std::shared_ptr<Service> service) { services_[address] = std::move(service); }

void Network::add_route(Endpoint address, Endpoint to) { routes_[address] = to; }

void Network::enable_link(const LinkOptions& options) {
  link_ = std::make_unique<Link>(options);
  link_->set_cabinet(own_cabinet());
}

LinkStatus Network::link_status() const { return link_ ? link_->status() : LinkStatus{}; }

void Network::stop_link() {
  if (link_) link_->stop();
}

int Network::own_cabinet() const { return cabinet_at(own_address_); }

// Tells the link what the game listens on and who it is connected with.
void Network::update_link() {
  if (!link_) return;
  u16 listening = 0;
  u8 outgoing = 0, incoming = 0;
  for (const auto& s : sockets_) {
    if (!s || s->host == kNoSocket) continue;
    if (s->link_listener && s->listening) listening |= game_port_bit(s->game_port);
    if (s->cabinet) (s->accepted ? incoming : outgoing) |= static_cast<u8>(1u << s->cabinet);
  }
  link_->set_state(listening, outgoing, incoming);
}

Network::Socket* Network::find(u32 fd) { return fd < kSockets ? sockets_[fd].get() : nullptr; }

bool Network::sends_without_delay(u32 fd) const {
  const Socket* s = fd < kSockets ? sockets_[fd].get() : nullptr;
  if (!s || s->host == kNoSocket) return false;
  int on = 0;
  socklen_t size = sizeof(on);
  return ::getsockopt(s->host, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<char*>(&on), &size) == 0 && on != 0;
}

u32 Network::fail(u32 error) {
  last_error_ = error;
  return kError;
}

std::string_view Network::string_at(u32 address, std::size_t max_length) {
  const std::span<u8> s = memory_(address);
  const std::size_t n = std::min(max_length, s.size());
  const char* p = reinterpret_cast<const char*>(s.data());
  return {p, p ? strnlen(p, n) : 0};
}

// Socket numbers go round rather than reusing the lowest free one, as in
// Dolphin: a number closed by one side of the game may still be in use by
// another for a moment.
u32 Network::new_socket() {
  for (std::size_t tries = 0; tries < kSockets; ++tries) {
    const u32 fd = next_fd_;
    next_fd_ = next_fd_ + 1 < kSockets ? next_fd_ + 1 : 1;
    if (!sockets_[fd]) return fd;
  }
  return 0;
}

u32 Network::execute(u16 command, std::span<const u32> p) {
  auto param = [&p](std::size_t i) { return i < p.size() ? p[i] : 0u; };
  // These leave the status of the command before them as it was.
  switch (command) {
    case NET_GET_LAST_ERROR: return last_error_;
    case NET_GET_PARAM_BY_DHCP_EXEC: return 0;
    case NET_MODIFY_MY_IP_ADDR: modify_my_ip_addr(param(0)); return 0;
    default: break;
  }
  // Any other command has succeeded unless it says otherwise (fail()), and
  // may have changed what the link tells the other cabinets.
  last_error_ = SSC_SUCCESS;
  const u32 result = run(command, p);
  update_link();
  return result;
}

u32 Network::run(u16 command, std::span<const u32> p) {
  auto param = [&p](std::size_t i) { return i < p.size() ? p[i] : 0u; };
  switch (command) {
    case NET_SOCKET: return socket(param(0), param(1));
    case NET_CLOSESOCKET: return closesocket(param(0));
    case NET_CONNECT: return connect(param(0), param(1), param(2));
    case NET_BIND: return bind(param(0), param(1), param(2));
    case NET_LISTEN: return listen(param(0), param(1));
    case NET_ACCEPT: return accept(param(0), param(1), param(2));
    case NET_SEND: return send(param(0), param(1), param(2));
    case NET_RECV: return recv(param(0), param(1), param(2));
    case NET_SELECT: return select(param(0), param(1), param(2), param(3), param(4));
    case NET_SET_SOCK_OPT: return setsockopt(param(0), param(1), param(2), param(3), param(4));
    case NET_SET_TIMEOUTS: return set_timeouts(param(0), param(1), param(2), param(3));
    case NET_INET_ADDR: return inet_addr(param(0));
    default: net_log("unknown command %04X", command); return fail(SSC_EBADF);
  }
}

u32 Network::socket(u32 domain, u32 type) {
  const int host_type = type == kGuestDatagram ? SOCK_DGRAM : SOCK_STREAM;
  const u32 fd = new_socket();
  if (fd == 0 || domain != kGuestFamilyInet || (type != kGuestStream && type != kGuestDatagram)) {
    net_log("socket(%u, %u): no", domain, type);
    return fail(fd == 0 ? SSC_EMFILE : SSC_EBADF);
  }
  auto s = std::make_unique<Socket>();
  s->type = type;
  s->host = open_host(host_type);
  if (s->host == kNoSocket) {
    net_log("socket(%u, %u): host error %d", domain, type, host_error());
    return fail(SSC_EMFILE);
  }
  sockets_[fd] = std::move(s);
  net_log("socket(%u, %u) = %u", domain, type, fd);
  return fd;
}

u32 Network::closesocket(u32 fd) {
  if (const Socket* s = find(fd); s && (s->sent || s->received))
    net_log("closesocket(%u): %llu bytes sent, %llu received", fd, static_cast<unsigned long long>(s->sent),
            static_cast<unsigned long long>(s->received));
  else
    net_log("closesocket(%u)%s", fd, s ? "" : ": not open");
  if (!find(fd)) return kError;  // without an error: the status stays "success"
  sockets_[fd].reset();
  return 0;
}

u32 Network::connect(u32 fd, u32 address, u32 length) {
  Socket* s = find(fd);
  const std::span<u8> a = memory_(address);
  if (!s) return fail(SSC_EBADF);
  if (length != kGuestAddressSize || a.size() < kGuestAddressSize) return fail(SSC_EFAULT);
  const Endpoint to = read_address(a.data());
  s->peer = to;

  if (auto service = services_.find(to); service != services_.end()) {
    // The service answers: the host socket is not needed.
    if (s->host != kNoSocket) close_host(s->host), s->host = kNoSocket;
    s->service = service->second->accept();
    net_log("connect(%u, %s:%u): service", fd, ipv4_string(to.ip).c_str(), to.port);
    return 0;
  }
  if (s->host == kNoSocket) {
    net_log("connect(%u, %s:%u): refused (socket already used)", fd, ipv4_string(to.ip).c_str(), to.port);
    return fail(SSC_ECONNREFUSED);
  }
  if (const auto route = routes_.find(to); route != routes_.end()) {
    if (const u32 r = host_connect(*s, fd, to, route->second); r != SSC_SUCCESS) return fail(r);
    linked_ = true;
    return 0;
  }

  // Another cabinet: only on a port it has said it listens on.
  if (const int cabinet = cabinet_at(to.ip); link_ && cabinet && is_game_port(to.port)) {
    Endpoint host;
    if (!link_->route(to, own_cabinet(), &host)) {
      net_log("connect(%u, %s:%u): refused (cabinet %d is not listening there)", fd, ipv4_string(to.ip).c_str(),
              to.port, cabinet);
      return fail(SSC_ECONNREFUSED);
    }
    // Whatever the host says, the game hears "refused": after one, it tries
    // again later, but after another error (a network hiccup, or macOS's
    // Local Network permission not given yet) it gives up on that cabinet.
    if (host_connect(*s, fd, to, host, kLinkConnectWaitMs) != SSC_SUCCESS) return fail(SSC_ECONNREFUSED);
    if (!link_->greet(s->host, own_cabinet())) {
      net_log("connect(%u, %s:%u): the hello was not sent", fd, ipv4_string(to.ip).c_str(), to.port);
      return fail(SSC_ENOTCONN);
    }
    s->cabinet = cabinet;
    linked_ = true;
    return 0;
  }

  net_log("connect(%u, %s:%u): refused (no route)", fd, ipv4_string(to.ip).c_str(), to.port);
  return fail(SSC_ECONNREFUSED);
}

// A host connection for the game's connection to `to`: waits for it, up to
// the game's timeout. Returns SSC_SUCCESS or the error.
u32 Network::host_connect(Socket& s, u32 fd, Endpoint to, Endpoint host, u32 max_wait_ms) {
  const sockaddr_in a = host_address(host);
  if (::connect(s.host, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) != 0) {
    const int error = host_error();
    if (!would_block(error)) {
      net_log("connect(%u, %s:%u): host error %d", fd, ipv4_string(to.ip).c_str(), to.port, error);
      return status_for(error);
    }
    PollFd pfd{};
    pfd.fd = s.host;
    pfd.events = POLLOUT;
    // The game's thread waits (holding the hardware), so never for long.
    const int ready = host_poll(&pfd, 1, static_cast<int>(std::min<u32>({s.connect_timeout_ms, static_cast<u32>(kMaxWaitMs), max_wait_ms})));
    if (ready <= 0) {
      net_log("connect(%u, %s:%u): timed out", fd, ipv4_string(to.ip).c_str(), to.port);
      return SSC_ETIMEDOUT;
    }
    int so_error = 0;
    socklen_t len = sizeof(so_error);
    getsockopt(s.host, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_error), &len);
    if (so_error != 0) {
      net_log("connect(%u, %s:%u): host error %d", fd, ipv4_string(to.ip).c_str(), to.port, so_error);
      return status_for(so_error);
    }
  }
  net_log("connect(%u, %s:%u) via %s:%u", fd, ipv4_string(to.ip).c_str(), to.port, ipv4_string(host.ip).c_str(),
          host.port);
  return SSC_SUCCESS;
}

// On the loopback interface, so nothing outside this computer can reach the
// game, except for the link's ports with linking on the local network. A
// link port is this cabinet's host port for it (see LinkOptions).
u32 Network::bind(u32 fd, u32 address, u32 length) {
  Socket* s = find(fd);
  const std::span<u8> a = memory_(address);
  if (!s || s->host == kNoSocket) return fail(SSC_EBADF);
  if (length != kGuestAddressSize || a.size() < kGuestAddressSize) return fail(SSC_EFAULT);
  const Endpoint requested = read_address(a.data());
  Endpoint on{INADDR_LOOPBACK, requested.port};
  if (const int own = own_cabinet(); link_ && own && is_game_port(requested.port)) {
    on = link_->listen_address(own, requested.port);
    s->link_listener = true;
    s->game_port = requested.port;
    reuse_listening_address(s->host);
  }
  const sockaddr_in host = host_address(on);
  const int r = ::bind(s->host, reinterpret_cast<const sockaddr*>(&host), sizeof(host));
  const int error = r == 0 ? 0 : host_error();
  net_log("bind(%u, %s:%u) on %s:%u: %s", fd, ipv4_string(requested.ip).c_str(), requested.port,
          ipv4_string(on.ip).c_str(), on.port, r == 0 ? "ok" : "failed");
  if (r != 0) return fail(status_for(error));
  return 0;
}

u32 Network::listen(u32 fd, u32 backlog) {
  Socket* s = find(fd);
  if (!s || s->host == kNoSocket) return fail(SSC_EBADF);
  const int r = ::listen(s->host, static_cast<int>(std::clamp<u32>(backlog, 1, 16)));
  net_log("listen(%u, %u): %s", fd, backlog, r == 0 ? "ok" : "failed");
  if (r != 0) return fail(status_for(host_error()));
  s->listening = true;  // the link tells the other cabinets
  return 0;
}

u32 Network::accept(u32 fd, u32 address, u32 length_address) {
  Socket* s = find(fd);
  if (!s || s->host == kNoSocket) return fail(SSC_EBADF);
  HostSocket h = kNoSocket;
  Endpoint from;
  int cabinet = 0;
  if (s->link_listener) {
    // Another cabinet, once its hello has come; it is at its game address.
    s->incoming.poll(s->host, *link_, own_cabinet());
    LinkListener::Connection in;
    if (!s->incoming.take(&in)) return fail(SSC_EWOULDBLOCK);
    h = in.host;
    cabinet = in.cabinet;
    from = {cabinet_address(cabinet), in.port};
  } else {
    sockaddr_in a{};
    socklen_t a_len = sizeof(a);
    h = ::accept(s->host, reinterpret_cast<sockaddr*>(&a), &a_len);
    if (h == kNoSocket) return fail(status_for(host_error()));  // usually nobody waiting
    set_nonblocking(h);
    set_no_inherit(h);
    from = {ntohl(a.sin_addr.s_addr), ntohs(a.sin_port)};
  }
  const u32 client = new_socket();
  if (client == 0) {
    close_host(h);
    return fail(SSC_EMFILE);
  }
  auto c = std::make_unique<Socket>();
  c->host = h;
  c->peer = from;
  c->cabinet = cabinet;
  c->accepted = cabinet != 0;
  const std::span<u8> len = memory_(length_address);
  const std::span<u8> a = memory_(address);
  if (len.size() >= 4 && a.size() >= kGuestAddressSize) {
    write_address(a.data(), c->peer);
    put_le32(len.data(), kGuestAddressSize);
  }
  net_log("accept(%u) = %u from %s:%u", fd, client, ipv4_string(c->peer.ip).c_str(), c->peer.port);
  sockets_[client] = std::move(c);
  linked_ = true;
  return client;
}

u32 Network::send(u32 fd, u32 data, u32 length) {
  Socket* s = find(fd);
  const std::span<u8> d = memory_(data);
  if (!s) return fail(SSC_EBADF);
  if (d.size() < length) return fail(SSC_EFAULT);
  if (s->service) {
    if (s->service->closed_) return fail(SSC_ENOTCONN);
    s->service->on_receive(d.first(length));
    return length;
  }
  if (s->type != kGuestStream) {
    const auto r = ::send(s->host, reinterpret_cast<const char*>(d.data()), static_cast<int>(length), kSendFlags);
    if (r < 0) return fail(status_for(host_error()));
    return static_cast<u32>(r);
  }
  // A stream: the game takes any answer as all of it sent (the link's
  // messages would lose their framing), so what the host cannot take now
  // waits here, in order, and goes with the next send, receive or select.
  if (const u32 error = flush(*s); error != SSC_SUCCESS) return fail(error);
  std::size_t done = 0;
  if (s->queued.empty()) {
    const auto r = ::send(s->host, reinterpret_cast<const char*>(d.data()), static_cast<int>(length), kSendFlags);
    if (r < 0 && !would_block(host_error())) return fail(status_for(host_error()));
    done = r > 0 ? static_cast<std::size_t>(r) : 0;
  }
  if (done < length) {
    if (s->queued.size() + (length - done) > kMaxQueued) {
      net_log("send(%u): the other end has not read for too long; closed", fd);
      close_host(s->host);
      s->host = kNoSocket;
      s->queued.clear();
      return fail(SSC_ENOTCONN);
    }
    s->queued.append(reinterpret_cast<const char*>(d.data()) + done, length - done);
  }
  if (s->sent == 0 && length > 0) net_log("send(%u): the first %u bytes", fd, length);
  s->sent += length;
  return length;
}

// Sends what a stream connection still holds, as much as the host takes.
u32 Network::flush(Socket& s) {
  while (!s.queued.empty() && s.host != kNoSocket) {
    const auto r = ::send(s.host, s.queued.data(), static_cast<int>(std::min<std::size_t>(s.queued.size(), 1 << 20)),
                          kSendFlags);
    if (r < 0) return would_block(host_error()) ? SSC_SUCCESS : status_for(host_error());
    s.queued.erase(0, static_cast<std::size_t>(r));
  }
  return SSC_SUCCESS;
}

u32 Network::recv(u32 fd, u32 data, u32 length) {
  Socket* s = find(fd);
  const std::span<u8> d = memory_(data);
  if (!s) return fail(SSC_EBADF);
  if (d.size() < length) return fail(SSC_EFAULT);
  if (s->service) {
    ServiceConnection& c = *s->service;
    const std::size_t n = std::min<std::size_t>(length, s->pending());
    if (n == 0) return c.closed_ ? 0u : fail(SSC_EWOULDBLOCK);  // the end of the stream, or nothing yet
    std::memcpy(d.data(), c.out_.data() + c.out_pos_, n);
    c.out_pos_ += n;
    return static_cast<u32>(n);
  }
  if (s->host == kNoSocket) return fail(SSC_ENOTCONN);
  flush(*s);
  const auto r = ::recv(s->host, reinterpret_cast<char*>(d.data()), static_cast<int>(length), 0);
  if (r < 0) return fail(status_for(host_error()));
  if (s->received == 0 && r > 0) net_log("recv(%u): the first %d bytes", fd, static_cast<int>(r));
  if (r == 0) net_log("recv(%u): closed by the other end", fd);
  s->received += static_cast<u64>(r);
  return static_cast<u32>(r);
}

u32 Network::select(u32 count, u32 read_set, u32 write_set, u32 except_set, u32 timeout) {
  count = std::min<u32>(count, kSockets);  // games may pass 256, the size of an fd_set
  const u32 sets[3] = {read_set, write_set, except_set};
  std::array<u8, kFdSetSize> in[3]{}, out[3]{};
  for (int k = 0; k < 3; ++k) {
    const std::span<u8> m = memory_(sets[k]);
    if (sets[k] && m.size() >= kFdSetSize) std::memcpy(in[k].data(), m.data(), kFdSetSize);
  }
  auto is_set = [](const std::array<u8, kFdSetSize>& set, u32 fd) { return (set[fd / 8] >> (fd % 8)) & 1; };
  auto mark = [](std::array<u8, kFdSetSize>& set, u32 fd) { set[fd / 8] |= static_cast<u8>(1 << (fd % 8)); };

  // Services are ready at once; host sockets are polled.
  u32 ready = 0;
  std::vector<PollFd> polled;
  std::vector<u32> polled_fd;
  for (u32 fd = 1; fd < count; ++fd) {
    const bool r = is_set(in[0], fd), w = is_set(in[1], fd), e = is_set(in[2], fd);
    if (!r && !w && !e) continue;
    Socket* s = find(fd);
    if (!s) continue;
    if (s->service) {
      if (r && (s->pending() || s->service->closed_)) mark(out[0], fd), ++ready;
      if (w && !s->service->closed_) mark(out[1], fd), ++ready;
      continue;
    }
    if (s->link_listener && s->listening) {
      // Ready once a cabinet's hello has come.
      s->incoming.poll(s->host, *link_, own_cabinet());
      if (r && s->incoming.ready()) mark(out[0], fd), ++ready;
      continue;
    }
    if (s->host == kNoSocket) continue;
    flush(*s);
    PollFd p{};
    p.fd = s->host;
    p.events = static_cast<short>((r ? POLLIN : 0) | (w ? POLLOUT : 0) | (e ? kPollPri : 0));
    polled.push_back(p);
    polled_fd.push_back(fd);
  }

  int wait_ms = kMaxWaitMs;  // no timeout: wait (but not for ever)
  if (const std::span<u8> t = memory_(timeout); timeout && t.size() >= 8) {
    const u64 ms = u64{le32(t.data())} * 1000 + le32(t.data() + 4) / 1000;
    wait_ms = static_cast<int>(std::min<u64>(ms, kMaxWaitMs));
  }
  if (ready) wait_ms = 0;
  if (!polled.empty()) {
    if (host_poll(polled.data(), polled.size(), wait_ms) < 0) return fail(status_for(host_error()));
    for (std::size_t i = 0; i < polled.size(); ++i) {
      const short ev = polled[i].revents;
      const u32 fd = polled_fd[i];
      if (is_set(in[0], fd) && (ev & (POLLIN | POLLHUP | POLLERR))) mark(out[0], fd), ++ready;
      if (is_set(in[1], fd) && (ev & (POLLOUT | POLLERR))) mark(out[1], fd), ++ready;
      if (is_set(in[2], fd) && (ev & kPollPri) != 0) mark(out[2], fd), ++ready;
    }
  }

  for (int k = 0; k < 3; ++k) {
    const std::span<u8> m = memory_(sets[k]);
    if (sets[k] && m.size() >= kFdSetSize) std::memcpy(m.data(), out[k].data(), kFdSetSize);
  }
  return ready;
}

u32 Network::setsockopt(u32 fd, u32 level, u32 name, u32 value, u32 length) {
  Socket* s = find(fd);
  if (!s) return fail(SSC_EBADF);
  const std::span<u8> v = memory_(value);
  const bool on = v.size() >= 4 && length >= 4 && le32(v.data()) != 0;
  int host_level = -1, host_name = -1;
  if (level == kGuestSolSocket && name == kGuestReuseAddr) host_level = SOL_SOCKET, host_name = SO_REUSEADDR;
  else if (level == kGuestSolSocket && name == kGuestKeepAlive) host_level = SOL_SOCKET, host_name = SO_KEEPALIVE;
  else if (level == kGuestSolSocket && name == kGuestBroadcast) host_level = SOL_SOCKET, host_name = SO_BROADCAST;
  else if (level == kGuestIpprotoTcp && name == kGuestTcpNoDelay) host_level = IPPROTO_TCP, host_name = TCP_NODELAY;
  net_log("setsockopt(%u, %X, %X, %u)%s", fd, level, name, on, host_name < 0 ? " (ignored)" : "");
  if (host_name >= 0 && s->host != kNoSocket) {
    const int flag = on;
    ::setsockopt(s->host, host_level, host_name, reinterpret_cast<const char*>(&flag), sizeof(flag));
  }
  return 0;
}

// The game's timeouts are milliseconds (Mario Kart GP 2's camera uses 2000,
// its link 6000). Only connecting waits: sends and receives never block.
u32 Network::set_timeouts(u32 fd, u32 connect_ms, u32 send_ms, u32 recv_ms) {
  Socket* s = find(fd);
  net_log("settimeouts(%u, %u, %u, %u)", fd, connect_ms, send_ms, recv_ms);
  if (!s) return fail(SSC_EBADF);
  s->connect_timeout_ms = connect_ms;
  return 0;
}

// The address in network byte order, as the game reads the reply word
// without swapping it (unlike other results).
u32 Network::inet_addr(u32 text) {
  const std::string_view s = string_at(text, 15);
  u32 ip = 0;
  if (!parse_ipv4(s, &ip)) {
    net_log("inet_addr(\"%.*s\"): not an address", static_cast<int>(s.size()), s.data());
    return fail(SSC_EFAULT);
  }
  return (ip >> 24) | ((ip >> 8) & 0xFF00) | ((ip << 8) & 0xFF0000) | (ip << 24);
}

void Network::modify_my_ip_addr(u32 text) {
  const std::string_view s = string_at(text, 15);
  u32 ip = 0;
  if (parse_ipv4(s, &ip)) own_address_ = ip;
  if (link_) link_->set_cabinet(own_cabinet());
  net_log("modifymyipaddr(\"%.*s\")", static_cast<int>(s.size()), s.data());
}

}  // namespace triforce
