// SPDX-License-Identifier: GPL-3.0-or-later
//
// The host's sockets, the same on Windows (Winsock) and everywhere else
// (BSD sockets): what differs between them is here, so the media board's
// network (network.cpp) and the link (link.cpp) call the socket functions
// themselves and need no conditions of their own.
#pragma once

#include <cstddef>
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
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#endif

#include "triforce/ipv4.h"

namespace triforce {

#ifdef _WIN32
using HostSocket = SOCKET;
constexpr HostSocket kNoSocket = INVALID_SOCKET;
using PollFd = WSAPOLLFD;
inline int close_host(HostSocket s) { return ::closesocket(s); }
inline int host_error() { return WSAGetLastError(); }
inline bool would_block(int error) { return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS; }
constexpr int kSendFlags = 0;
constexpr short kPollPri = 0;  // Winsock refuses POLLPRI (WSAEINVAL)
// The errors the board tells apart (see status_for in network.cpp).
constexpr int kHostConnRefused = WSAECONNREFUSED, kHostTimedOut = WSAETIMEDOUT, kHostUnreachable = WSAEHOSTUNREACH,
              kNetUnreachable = WSAENETUNREACH, kHostAddrInUse = WSAEADDRINUSE, kHostNotConnected = WSAENOTCONN;
#else
using HostSocket = int;
constexpr HostSocket kNoSocket = -1;
using PollFd = pollfd;
inline int close_host(HostSocket s) { return ::close(s); }
inline int host_error() { return errno; }
inline bool would_block(int error) { return error == EWOULDBLOCK || error == EAGAIN || error == EINPROGRESS; }
constexpr short kPollPri = POLLPRI;
#if defined(__linux__)
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif
constexpr int kHostConnRefused = ECONNREFUSED, kHostTimedOut = ETIMEDOUT, kHostUnreachable = EHOSTUNREACH,
              kNetUnreachable = ENETUNREACH, kHostAddrInUse = EADDRINUSE, kHostNotConnected = ENOTCONN;
#endif

// Winsock must be started before the first socket and stopped after the
// last; elsewhere these do nothing.
void start_host_sockets();
void stop_host_sockets();

// poll(), started again if a signal interrupts it.
int host_poll(PollFd* fds, std::size_t count, int timeout_ms);

void set_nonblocking(HostSocket s);
// Not inherited by the process a reboot starts (it would keep the link's
// ports bound and the other cabinets' connections open).
void set_no_inherit(HostSocket s);

// A new host socket for the guest (SOCK_STREAM or SOCK_DGRAM): non-blocking,
// never raising SIGPIPE, and not inherited.
HostSocket open_host(int type);

// Sends each of the game's writes at once (no Nagle's algorithm). A link
// connection carries messages one way only, one a frame, so with Nagle a
// message waits for the acknowledgement of the one before, which the other
// computer may delay (up to 200 ms on Windows): over a network, a cabinet's
// messages then come in bursts. The games never ask for TCP_NODELAY.
void set_no_delay(HostSocket s);

// Before binding a listening socket: a game started again at once can listen
// there while the last run's connections wait out their close. (Not on
// Windows, where it would let two listen.)
void reuse_listening_address(HostSocket s);

// For a datagram socket: Windows reports a datagram sent to a port nobody
// has open as an error on the socket's next receive. Not on this one.
void ignore_unreachable_ports(HostSocket s);

sockaddr_in host_address(Endpoint e);

// The broadcast addresses of the computer's networks (host byte order), so
// that the link's beacons reach the local network whichever one it is (a
// broadcast to 255.255.255.255 leaves by one network only, which may be a
// VPN's or a virtual machine's). Each network's address and netmask go in
// `subnets` (see link_allows).
std::vector<u32> broadcast_addresses(std::vector<Subnet>* subnets);

}  // namespace triforce
