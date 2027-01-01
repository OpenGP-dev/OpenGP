// SPDX-License-Identifier: GPL-3.0-or-later
//
// OpenGP's side of the online services (OpenGP-dev/opengp-services): signing
// in with Discord, and sending the Ranking Passwords the game shows after
// Time Attack runs to the Internet Ranking.
//
// Signing in: the server takes Discord's redirect, then sends the browser on
// to OpenGP itself, listening on 127.0.0.1 (online/loopback.h), with a one-time
// code. OpenGP trades the code for the session with a PKCE verifier (RFC 7636)
// proving it started the sign-in. A sign-in link someone else started brings
// its code to the computer that opened it, never to them. The session token is
// kept in user/online.toml, which nothing else reads or backs up, and is never
// logged; nor are the code and the verifier.
//
// Sending: a password the game shows while the player is signed in (and has
// sending on) is kept in user/online.toml until the server has taken it, so
// one made offline goes when the server can be reached: at the next start, the
// next run, or a retry every few minutes. The result is a notice for the
// player ("1st of 12 players").
//
// OpenGP talks to the server only once the player signs in. Everything runs on
// the client's own thread; its methods return at once and are thread-safe.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "online/http.h"

namespace online {

struct Config {
  std::string server;      // the services' address, e.g. "https://api.example.org" (no trailing slash)
  std::string state_path;  // user/online.toml
  std::string board;       // the game's rankings on the server ("gp2"); "" if its passwords aren't captured
  std::string client;      // the OpenGP-Client header: "OpenGP/1.1.0 (windows-x64; GGPE02)"
  // A course's name from its number on the server, for notices ("" if unknown).
  std::function<std::string(int course)> course_name;
  // Shows a message to the player (from the client's thread).
  std::function<void(const std::string& message, bool problem)> notify;
  // Sends a request; http::send unless a test replaces it.
  std::function<http::Response(const http::Request&, http::Cancel*)> transport;
  // How long to wait before trying unsent passwords again.
  std::chrono::milliseconds retry_after = std::chrono::minutes(5);
};

class Client {
 public:
  enum class State { SignedOut, SigningIn, SignedIn };
  struct View {
    State state = State::SignedOut;
    std::string name;         // the display name, when signed in
    std::size_t pending = 0;  // passwords not sent yet
  };

  explicit Client(Config config);
  ~Client();  // stops a request in flight; unsent passwords stay in the file
  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;

  View view() const;

  // Starts signing in: the address to open in the browser comes from
  // take_browser_url(), and a notice says how it went.
  void sign_in();
  void cancel_sign_in();
  // Ends the session (on the server too) and forgets unsent passwords.
  void sign_out();

  // Whether the passwords the game shows are sent (the player's setting).
  void set_sending(bool on);

  // A Ranking Password the game showed after a Time Attack run (from any
  // thread). Sent if signed in with sending on; otherwise ignored.
  void submit(const std::string& password);

  // The sign-in page to open in the browser, once ("" if none is waiting).
  std::string take_browser_url();

  // Waits until the client has nothing left to do now (for tests).
  void wait_idle();

 private:
  enum class Job { SignIn, SignOut, Send };
  struct Snapshot {
    std::uint64_t revision = 0;
    std::string token;
    std::string name;
    std::vector<std::shared_ptr<const std::string>> pending;
  };

  void run();
  void do_sign_in();
  void do_sign_out();
  void do_send();
  http::Request make_request(const std::string& method, const std::string& path, const std::string& body,
                             const std::string& token) const;
  // A request to the server; `token` is the session's, or "" for none.
  http::Response request(const std::string& method, const std::string& path, const std::string& body,
                         const std::string& token);
  void signed_out_by_server(const std::string& expected_token);
  void load();
  Snapshot snapshot_locked() const;  // with mutex_ held
  void persist(const Snapshot& snapshot);  // never with mutex_ held
  void persist_if_dirty();                 // never with mutex_ held
  void notify(const std::string& message, bool problem);

  Config config_;
  bool default_transport_ = false;
  http::Cancel cancel_;

  mutable std::mutex mutex_;
  std::condition_variable wake_, idle_;
  std::deque<Job> jobs_;
  bool stop_ = false;
  bool busy_ = false;
  bool cancel_sign_in_ = false;
  bool sending_ = true;
  State state_ = State::SignedOut;
  std::string token_, name_;
  std::string logout_token_;  // the session sign_out() ended, for the server to end too
  std::deque<std::shared_ptr<const std::string>> pending_;  // this game's unsent passwords, oldest first
  std::unordered_set<std::string> pending_set_;
  std::map<std::string, std::vector<std::string>> other_pending_;  // the other game's, constant after load()
  std::uint64_t revision_ = 0;  // monotonic persisted-state revision (guarded by mutex_)
  bool told_unsent_ = false;  // the player has been told a password is waiting to be sent
  std::string browser_url_;
  std::chrono::steady_clock::time_point retry_at_{};  // when to try unsent passwords again (if any)

  std::mutex save_mutex_;
  std::uint64_t attempted_revision_ = 0;  // guarded by save_mutex_: never write an older snapshot after a newer attempt
  std::atomic<std::uint64_t> saved_revision_{0};
  std::thread thread_;
};

// For tests and the client: base64url without padding, and the PKCE S256
// challenge for a verifier.
std::string base64url(const unsigned char* data, std::size_t size);
std::string pkce_challenge(const std::string& verifier);

// A race time as the games show it: 1'02"345.
std::string format_time(long long ms);

}  // namespace online
