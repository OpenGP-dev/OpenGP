// SPDX-License-Identifier: GPL-3.0-or-later

#include "online/loopback.h"

#include <algorithm>
#include <cstring>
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
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#endif

namespace online::loopback {

namespace {

using Clock = std::chrono::steady_clock;
constexpr int kPollMs = 5;
constexpr std::size_t kMaxPending = 8;

#ifdef _WIN32
using Socket = SOCKET;
using PollFd = WSAPOLLFD;
const Socket kNoSocket = INVALID_SOCKET;
constexpr short kPollRead = POLLRDNORM;
constexpr short kPollWrite = POLLWRNORM;
void close_socket(Socket s) { ::closesocket(s); }
void configure_socket(Socket s) {
  u_long on = 1;
  ioctlsocket(s, FIONBIO, &on);
  SetHandleInformation(reinterpret_cast<HANDLE>(s), HANDLE_FLAG_INHERIT, 0);
}
bool would_block() { return WSAGetLastError() == WSAEWOULDBLOCK; }
int poll_sockets(PollFd* fds, std::size_t count, int timeout_ms) {
  return WSAPoll(fds, static_cast<ULONG>(count), timeout_ms);
}
#else
using Socket = int;
using PollFd = pollfd;
const Socket kNoSocket = -1;
constexpr short kPollRead = POLLIN;
constexpr short kPollWrite = POLLOUT;
void close_socket(Socket s) { ::close(s); }
void configure_socket(Socket s) {
  fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
  fcntl(s, F_SETFD, FD_CLOEXEC);
#if defined(SO_NOSIGPIPE)
  const int on = 1;
  ::setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
}
bool would_block() { return errno == EAGAIN || errno == EWOULDBLOCK; }
int poll_sockets(PollFd* fds, std::size_t count, int timeout_ms) {
  int r;
  do r = ::poll(fds, static_cast<nfds_t>(count), timeout_ms);
  while (r < 0 && errno == EINTR);
  return r;
}
#endif

#if defined(MSG_NOSIGNAL)
constexpr int kSendFlags = MSG_NOSIGNAL;  // a browser that left early mustn't raise SIGPIPE
#else
constexpr int kSendFlags = 0;
#endif

void send_all(Socket s, const std::string& data, const std::function<bool()>& stop) {
  const auto until = Clock::now() + std::chrono::milliseconds(500);
  std::size_t sent = 0;
  while (sent < data.size()) {
    if (stop && stop()) return;
    const auto n = ::send(s, data.data() + sent, static_cast<int>(data.size() - sent), kSendFlags);
    if (n > 0) {
      sent += static_cast<std::size_t>(n);
      continue;
    }
    if (n == 0) return;
#ifndef _WIN32
    if (errno == EINTR) continue;
#endif
    if (!would_block()) return;
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - Clock::now()).count();
    if (left <= 0) return;
    PollFd p{};
    p.fd = s;
    p.events = kPollWrite;
    const int r = poll_sockets(&p, 1, static_cast<int>(std::min<long long>(left, kPollMs)));
    if (r < 0 || (r > 0 && (p.revents & (POLLERR | POLLHUP | POLLNVAL)))) return;
  }
}

// The page the browser shows once it's back. Titles and text are OpenGP's own.
std::string page(int status, const std::string& title, const std::string& text) {
  const std::string html =
      "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\">"
      "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\"><title>" +
      title +
      " - OpenGP</title><style>body{font-family:system-ui,sans-serif;background:#111;color:#eee;display:grid;"
      "place-items:center;min-height:100vh;margin:0;padding:16px;box-sizing:border-box}main{max-width:28rem;"
      "text-align:center}h1{font-size:1.4rem}</style></head><body><main><h1>" +
      title + "</h1><p>" + text + "</p></main></body></html>";
  const char* reason = status == 200 ? "OK" : status == 404 ? "Not Found" : "Bad Request";
  return "HTTP/1.1 " + std::to_string(status) + " " + reason +
         "\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: " + std::to_string(html.size()) +
         "\r\nCache-Control: no-store\r\nReferrer-Policy: no-referrer\r\nConnection: close\r\n\r\n" + html;
}

int hex_digit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

std::string decode(const std::string& s) {
  std::string out;
  for (std::size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '+') {
      out += ' ';
    } else if (s[i] == '%' && i + 2 < s.size() && hex_digit(s[i + 1]) >= 0 && hex_digit(s[i + 2]) >= 0) {
      out += static_cast<char>(hex_digit(s[i + 1]) * 16 + hex_digit(s[i + 2]));
      i += 2;
    } else {
      out += s[i];
    }
  }
  return out;
}

}  // namespace

std::map<std::string, std::string> parse_query(const std::string& query) {
  std::map<std::string, std::string> out;
  std::size_t at = 0;
  while (at <= query.size()) {
    std::size_t end = query.find('&', at);
    if (end == std::string::npos) end = query.size();
    const std::string pair = query.substr(at, end - at);
    if (!pair.empty()) {
      const std::size_t eq = pair.find('=');
      out[decode(pair.substr(0, eq))] = eq == std::string::npos ? std::string() : decode(pair.substr(eq + 1));
    }
    at = end + 1;
  }
  return out;
}

std::optional<std::pair<std::string, std::string>> parse_request_line(const std::string& request) {
  const std::string line = request.substr(0, request.find("\r\n"));
  if (line.rfind("GET ", 0) != 0) return std::nullopt;
  const std::size_t target_end = line.find(' ', 4);
  if (target_end == std::string::npos) return std::nullopt;
  const std::string target = line.substr(4, target_end - 4);
  const std::size_t q = target.find('?');
  if (q == std::string::npos) return std::make_pair(target, std::string());
  return std::make_pair(target.substr(0, q), target.substr(q + 1));
}

Listener::Listener() {
#ifdef _WIN32
  WSADATA data;
  if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
    error_ = "the network couldn't be started";
    return;
  }
  started_ = true;
#endif
  const Socket s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == kNoSocket) {
    error_ = "OpenGP couldn't listen for the browser";
    return;
  }
#ifdef _WIN32
  // No other program may take the port over while OpenGP listens on it.
  const BOOL exclusive = TRUE;
  ::setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
#endif
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;  // the system picks
  socklen_t size = sizeof(address);
  if (::bind(s, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 || ::listen(s, 8) != 0 ||
      ::getsockname(s, reinterpret_cast<sockaddr*>(&address), &size) != 0) {
    close_socket(s);
    error_ = "OpenGP couldn't listen for the browser on 127.0.0.1";
    return;
  }
  configure_socket(s);
  port_ = ntohs(address.sin_port);
  socket_ = static_cast<long long>(s);
  ok_ = true;
}

Listener::~Listener() {
  if (socket_ != -1) close_socket(static_cast<Socket>(socket_));
#ifdef _WIN32
  if (started_) WSACleanup();
#endif
}

std::string Listener::redirect_uri() const { return "http://127.0.0.1:" + std::to_string(port_) + "/callback"; }

std::optional<std::map<std::string, std::string>> Listener::wait(const std::string& login_id, Clock::time_point deadline,
                                                                   const std::function<bool()>& stop) {
  if (!ok_) return std::nullopt;
  const Socket listener = static_cast<Socket>(socket_);

  struct Pending {
    Socket s = kNoSocket;
    std::string request;
    Clock::time_point until;
  };
  std::vector<Pending> pending;
  std::vector<PollFd> fds;
  fds.reserve(1 + kMaxPending);
  auto close_all = [&] {
    for (Pending& p : pending) close_socket(p.s);
    pending.clear();
  };
  auto stopped = [&] { return stop && stop(); };

  for (;;) {
    const auto now = Clock::now();
    if (stopped() || now >= deadline) {
      close_all();
      return std::nullopt;
    }

    // Expire stalled speculative connections so they never hold slots.
    for (auto it = pending.begin(); it != pending.end();) {
      if (now >= it->until) {
        if (!it->request.empty())
          send_all(it->s, page(404, "Nothing here", "This is OpenGP waiting for you to finish signing in."), stop);
        close_socket(it->s);
        it = pending.erase(it);
      } else {
        ++it;
      }
    }

    // Poll the listener and every accepted connection together in short steps
    // so stop() cancels promptly and a silent speculative socket never blocks
    // a real callback on another connection.
    fds.clear();
    if (pending.size() < kMaxPending) {
      PollFd lp{};
      lp.fd = listener;
      lp.events = kPollRead;
      fds.push_back(lp);
    }
    const std::size_t pending_start = fds.size();
    for (const Pending& p : pending) {
      PollFd cp{};
      cp.fd = p.s;
      cp.events = kPollRead;
      fds.push_back(cp);
    }

    auto wake_at = deadline;
    for (const Pending& p : pending)
      if (p.until < wake_at) wake_at = p.until;
    const auto left_ms = std::chrono::duration_cast<std::chrono::milliseconds>(wake_at - now).count();
    const int step_ms = static_cast<int>(std::clamp<long long>(left_ms, 1, kPollMs));
    const int ready = poll_sockets(fds.data(), fds.size(), step_ms);
    if (ready <= 0) continue;

    if (pending_start == 1) {
      if (fds[0].revents & (POLLERR | POLLNVAL)) {
        close_all();
        return std::nullopt;
      }
      if (fds[0].revents & kPollRead) {
        while (pending.size() < kMaxPending) {
          const Socket s = ::accept(listener, nullptr, nullptr);
          if (s == kNoSocket) {
#ifndef _WIN32
            if (errno == EINTR) continue;
#endif
            break;
          }
          configure_socket(s);
          pending.push_back({s, {}, std::min(Clock::now() + std::chrono::seconds(2), deadline)});
        }
      }
    }

    for (std::size_t i = 0; i + pending_start < fds.size();) {
      const short revents = fds[pending_start + i].revents;
      if (!(revents & (kPollRead | POLLHUP | POLLERR | POLLNVAL))) {
        ++i;
        continue;
      }
      Pending& p = pending[i];
      bool done_reading = false;
      for (;;) {
        char buffer[1024];
        const auto n = ::recv(p.s, buffer, static_cast<int>(sizeof(buffer)), 0);
        if (n > 0) {
          p.request.append(buffer, static_cast<std::size_t>(n));
          if (p.request.find("\r\n\r\n") != std::string::npos || p.request.size() >= 8192) {
            done_reading = true;
            break;
          }
          continue;
        }
        if (n == 0) {
          done_reading = true;
          break;
        }
#ifndef _WIN32
        if (errno == EINTR) continue;
#endif
        if (!would_block()) done_reading = true;
        break;
      }

      if (!done_reading) {
        ++i;
        continue;
      }

      if (p.request.empty()) {
        close_socket(p.s);
        pending.erase(pending.begin() + static_cast<std::ptrdiff_t>(i));
        fds.erase(fds.begin() + static_cast<std::ptrdiff_t>(pending_start + i));
        continue;
      }

      const auto line = parse_request_line(p.request);
      if (!line || line->first != "/callback") {
        send_all(p.s, page(404, "Nothing here", "This is OpenGP waiting for you to finish signing in."), stop);
        close_socket(p.s);
        pending.erase(pending.begin() + static_cast<std::ptrdiff_t>(i));
        fds.erase(fds.begin() + static_cast<std::ptrdiff_t>(pending_start + i));
        continue;
      }
      std::map<std::string, std::string> query = parse_query(line->second);
      const auto id = query.find("login_id");
      if (id == query.end() || id->second != login_id) {
        send_all(p.s,
                 page(400, "Not this sign-in",
                      "OpenGP is waiting for a different sign-in. Close this tab and try again from OpenGP."),
                 stop);
        close_socket(p.s);
        pending.erase(pending.begin() + static_cast<std::ptrdiff_t>(i));
        fds.erase(fds.begin() + static_cast<std::ptrdiff_t>(pending_start + i));
        continue;
      }
      const auto error = query.find("error");
      if (query.count("code") != 0)
        send_all(p.s, page(200, "Back to OpenGP", "You can close this tab: OpenGP is finishing signing you in."), stop);
      else if (error != query.end() && error->second == "cancelled")
        send_all(p.s, page(200, "Sign-in cancelled", "Nothing was shared. You can close this tab."), stop);
      else
        send_all(p.s, page(200, "Signing in didn't work", "Close this tab and try again from OpenGP."), stop);
      close_all();
      return query;
    }
  }
}

}  // namespace online::loopback
