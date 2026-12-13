// SPDX-License-Identifier: GPL-3.0-or-later

#include "net.h"

#include <stdexcept>
#include <utility>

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
#include <unistd.h>
#endif

namespace opengp_test {

namespace {

using Socket = decltype(::socket(0, 0, 0));

// A new socket. Winsock is started before the first one.
Socket open_socket(int type) {
#ifdef _WIN32
  static const bool started = [] {
    WSADATA data;
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
  }();
  (void)started;
#endif
  return ::socket(AF_INET, type, 0);
}

void close_socket(Socket s) {
#ifdef _WIN32
  ::closesocket(s);
#else
  ::close(s);
#endif
}

sockaddr_in loopback(unsigned short port) {
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  return a;
}

}  // namespace

HttpServer::HttpServer(std::string reply) : reply_(std::move(reply)) {
  const Socket listener = open_socket(SOCK_STREAM);
  sockaddr_in a = loopback(0);
  socklen_t size = sizeof(a);
  if (::bind(listener, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) != 0 ||
      ::getsockname(listener, reinterpret_cast<sockaddr*>(&a), &size) != 0 || ::listen(listener, 4) != 0) {
    close_socket(listener);
    throw std::runtime_error("the test's web server could not listen on this computer");
  }
  listener_ = static_cast<std::intptr_t>(listener);
  port_ = ntohs(a.sin_port);
  thread_ = std::thread([this] { serve(); });
}

HttpServer::~HttpServer() {
  stop_ = true;
  thread_.join();
  close_socket(static_cast<Socket>(listener_));
}

std::string HttpServer::ok(const std::string& body) {
  return "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
}

std::string HttpServer::url(const std::string& path) const { return "http://127.0.0.1:" + std::to_string(port_) + path; }

std::vector<std::string> HttpServer::requests() {
  std::lock_guard<std::mutex> lock(mutex_);
  return requests_;
}

void HttpServer::serve() {
  const Socket listener = static_cast<Socket>(listener_);
  while (!stop_) {
    fd_set readable;
    FD_ZERO(&readable);
    FD_SET(listener, &readable);
    timeval wait{0, 20000};
    if (::select(static_cast<int>(listener) + 1, &readable, nullptr, nullptr, &wait) <= 0) continue;
    const Socket s = ::accept(listener, nullptr, nullptr);
    // The headers, then as much body as Content-Length says.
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
      std::lock_guard<std::mutex> lock(mutex_);
      requests_.push_back(request);
    }
    ::send(s, reply_.data(), static_cast<int>(reply_.size()), 0);
    close_socket(s);
  }
}

LoopbackConnection::LoopbackConnection(unsigned short port) {
  const Socket s = open_socket(SOCK_STREAM);
  const sockaddr_in a = loopback(port);
  socket_ = static_cast<std::intptr_t>(s);
  connected_ = ::connect(s, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0;
}

LoopbackConnection::~LoopbackConnection() { close_socket(static_cast<Socket>(socket_)); }

void LoopbackConnection::send(std::string_view bytes) {
  ::send(static_cast<Socket>(socket_), bytes.data(), static_cast<int>(bytes.size()), 0);
}

std::string LoopbackConnection::receive() {
  std::string bytes;
  char buffer[1024];
  for (;;) {
    const auto n = ::recv(static_cast<Socket>(socket_), buffer, static_cast<int>(sizeof(buffer)), 0);
    if (n <= 0) return bytes;
    bytes.append(buffer, static_cast<std::size_t>(n));
  }
}

void send_datagram(unsigned short port, std::string_view bytes) {
  const Socket s = open_socket(SOCK_DGRAM);
  const sockaddr_in a = loopback(port);
  ::sendto(s, bytes.data(), static_cast<int>(bytes.size()), 0, reinterpret_cast<const sockaddr*>(&a), sizeof(a));
  close_socket(s);
}

bool port_is_free(unsigned short port) {
  bool free = true;
  for (const int type : {SOCK_STREAM, SOCK_DGRAM}) {
    const Socket s = open_socket(type);
    const sockaddr_in a = loopback(port);
    free = free && ::bind(s, reinterpret_cast<const sockaddr*>(&a), sizeof(a)) == 0;
    close_socket(s);
  }
  return free;
}

}  // namespace opengp_test
