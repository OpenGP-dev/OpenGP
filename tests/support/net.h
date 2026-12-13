// SPDX-License-Identifier: GPL-3.0-or-later
//
// The tests' own end of a connection on this computer: a small web server
// for what fetches through curl, and plain sockets for what listens.
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace opengp_test {

// A web server on this computer that answers every request with `reply`,
// all of it whatever the request asks for (as a server or a proxy that
// ignores requests to resume does), and keeps the requests.
//
// The tests that use it need "no_proxy=127.0.0.1" in their environment, so
// that curl doesn't send its requests to a proxy (see tests/CMakeLists.txt).
class HttpServer {
 public:
  explicit HttpServer(std::string reply);
  ~HttpServer();
  HttpServer(const HttpServer&) = delete;
  HttpServer& operator=(const HttpServer&) = delete;

  // The reply for a page found: 200 with `body`.
  static std::string ok(const std::string& body);

  // "http://127.0.0.1:<port><path>". Once the server has gone, nothing
  // answers there.
  std::string url(const std::string& path) const;

  // The requests so far, each with its headers and its body.
  std::vector<std::string> requests();

 private:
  void serve();

  std::string reply_;
  std::intptr_t listener_ = -1;
  unsigned short port_ = 0;
  std::atomic<bool> stop_{false};
  std::mutex mutex_;
  std::vector<std::string> requests_;
  std::thread thread_;
};

// A TCP connection to `port` on this computer, closed when it goes.
class LoopbackConnection {
 public:
  explicit LoopbackConnection(unsigned short port);
  ~LoopbackConnection();
  LoopbackConnection(const LoopbackConnection&) = delete;
  LoopbackConnection& operator=(const LoopbackConnection&) = delete;

  bool connected() const { return connected_; }
  void send(std::string_view bytes);
  // Everything the other end sends until it closes the connection.
  std::string receive();

 private:
  std::intptr_t socket_ = -1;
  bool connected_ = false;
};

// One datagram to `port` on this computer.
void send_datagram(unsigned short port, std::string_view bytes);

// Whether nothing on this computer has `port`, for TCP or for UDP.
bool port_is_free(unsigned short port);

}  // namespace opengp_test
