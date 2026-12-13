// SPDX-License-Identifier: GPL-3.0-or-later

#include "triforce/host_socket.h"

#include <algorithm>

#ifdef _WIN32
#include <mstcpip.h>
#include <iphlpapi.h>
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#else
#include <ifaddrs.h>
#include <net/if.h>
#endif

namespace triforce {

#ifdef _WIN32
void start_host_sockets() {
  WSADATA data;
  WSAStartup(MAKEWORD(2, 2), &data);
}
void stop_host_sockets() { WSACleanup(); }
int host_poll(PollFd* fds, std::size_t count, int timeout_ms) {
  return WSAPoll(fds, static_cast<ULONG>(count), timeout_ms);
}
void set_nonblocking(HostSocket s) {
  u_long on = 1;
  ioctlsocket(s, FIONBIO, &on);
}
void set_no_inherit(HostSocket s) { SetHandleInformation(reinterpret_cast<HANDLE>(s), HANDLE_FLAG_INHERIT, 0); }
void reuse_listening_address(HostSocket) {}
void ignore_unreachable_ports(HostSocket s) {
  BOOL report = FALSE;
  DWORD bytes = 0;
  WSAIoctl(s, SIO_UDP_CONNRESET, &report, sizeof(report), nullptr, 0, &bytes, nullptr, nullptr);
}
#else
void start_host_sockets() {}
void stop_host_sockets() {}
int host_poll(PollFd* fds, std::size_t count, int timeout_ms) {
  int r;
  do r = ::poll(fds, static_cast<nfds_t>(count), timeout_ms);
  while (r < 0 && errno == EINTR);
  return r;
}
void set_nonblocking(HostSocket s) { fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK); }
void set_no_inherit(HostSocket s) { fcntl(s, F_SETFD, FD_CLOEXEC); }
void reuse_listening_address(HostSocket s) {
  const int on = 1;
  ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
}
void ignore_unreachable_ports(HostSocket) {}
#endif

HostSocket open_host(int type) {
  const HostSocket s = ::socket(AF_INET, type, 0);
  if (s == kNoSocket) return s;
  set_nonblocking(s);
  set_no_inherit(s);
#if defined(__APPLE__)
  int on = 1;
  setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
  return s;
}

void set_no_delay(HostSocket s) {
  const int on = 1;
  ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&on), sizeof(on));
}

sockaddr_in host_address(Endpoint e) {
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(e.port);
  a.sin_addr.s_addr = htonl(e.ip);
  return a;
}

std::vector<u32> broadcast_addresses(std::vector<Subnet>* subnets) {
  std::vector<u32> out;
  subnets->clear();
#ifdef _WIN32
  ULONG size = 16 * 1024;
  std::vector<u8> buffer(size);
  const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
  auto* first = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
  ULONG r = GetAdaptersAddresses(AF_INET, flags, nullptr, first, &size);
  if (r == ERROR_BUFFER_OVERFLOW) {
    buffer.resize(size);
    first = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
    r = GetAdaptersAddresses(AF_INET, flags, nullptr, first, &size);
  }
  if (r != NO_ERROR) return out;
  for (const IP_ADAPTER_ADDRESSES* a = first; a; a = a->Next) {
    if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
    for (const IP_ADAPTER_UNICAST_ADDRESS* u = a->FirstUnicastAddress; u; u = u->Next) {
      if (u->Address.lpSockaddr->sa_family != AF_INET || u->OnLinkPrefixLength == 0 || u->OnLinkPrefixLength > 30)
        continue;
      const u32 ip = ntohl(reinterpret_cast<const sockaddr_in*>(u->Address.lpSockaddr)->sin_addr.s_addr);
      const u32 host_bits = 0xFFFFFFFFu >> u->OnLinkPrefixLength;
      out.push_back(ip | host_bits);
      subnets->push_back({ip, ~host_bits});
    }
  }
#else
  ifaddrs* list = nullptr;
  if (getifaddrs(&list) != 0) return out;
  for (const ifaddrs* i = list; i; i = i->ifa_next) {
    if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !i->ifa_broadaddr) continue;
    if (!(i->ifa_flags & IFF_UP) || !(i->ifa_flags & IFF_BROADCAST) || (i->ifa_flags & IFF_LOOPBACK)) continue;
    out.push_back(ntohl(reinterpret_cast<const sockaddr_in*>(i->ifa_broadaddr)->sin_addr.s_addr));
    if (i->ifa_netmask)
      subnets->push_back({ntohl(reinterpret_cast<const sockaddr_in*>(i->ifa_addr)->sin_addr.s_addr),
                          ntohl(reinterpret_cast<const sockaddr_in*>(i->ifa_netmask)->sin_addr.s_addr)});
  }
  freeifaddrs(list);
#endif
  out.push_back(INADDR_BROADCAST);
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

}  // namespace triforce
