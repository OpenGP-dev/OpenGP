// SPDX-License-Identifier: GPL-3.0-or-later
//
// The way back from the browser when signing in: OpenGP listens on 127.0.0.1
// for the one request the browser makes when the server sends it back with
// the sign-in's code (RFC 8252, section 7.3). Only programs on this computer
// can reach the listener, so a sign-in link someone else started and sent to
// the player brings its code to the player's computer, not to them; and the
// code is no use without the PKCE verifier OpenGP keeps.
#pragma once

#include <chrono>
#include <functional>
#include <map>
#include <optional>
#include <string>

namespace online::loopback {

class Listener {
 public:
  // Listens on 127.0.0.1, on a port the system picks. ok() says whether it could.
  Listener();
  ~Listener();
  Listener(const Listener&) = delete;
  Listener& operator=(const Listener&) = delete;

  bool ok() const { return ok_; }
  const std::string& error() const { return error_; }
  // Where the browser comes back to: http://127.0.0.1:<port>/callback
  std::string redirect_uri() const;

  // Waits for the browser to come back to /callback with this sign-in's
  // login_id, answers it with a page saying what happens next, and returns
  // its query. Other requests get a 404 and the wait goes on. Gives up with
  // nothing when `stop()` says so (checked promptly) or at `deadline`.
  std::optional<std::map<std::string, std::string>> wait(const std::string& login_id,
                                                          std::chrono::steady_clock::time_point deadline,
                                                          const std::function<bool()>& stop);

 private:
  bool ok_ = false;
#ifdef _WIN32
  bool started_ = false;  // Winsock started (Windows)
#endif
  std::string error_;
  long long socket_ = -1;  // the platform's socket, kept as an integer
  unsigned short port_ = 0;
};

// A query string as a map, with %XX and + decoded (exposed for tests).
std::map<std::string, std::string> parse_query(const std::string& query);

// The request's path and query from its first line, "GET /callback?a=b HTTP/1.1"
// (exposed for tests). Nothing if it isn't a GET.
std::optional<std::pair<std::string, std::string>> parse_request_line(const std::string& request);

}  // namespace online::loopback
