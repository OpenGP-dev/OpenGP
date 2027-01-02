// SPDX-License-Identifier: GPL-3.0-or-later

#include "online/client.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <map>
#include <optional>
#include <random>

#include "installer/sha256.h"
#include "online/json.h"
#include "online/loopback.h"
#include "os/atomic_file.h"
#include "os/utf8.h"

#define TOML_EXCEPTIONS 0
#include <toml.hpp>

namespace online {

namespace {

using Clock = std::chrono::steady_clock;

// Coalescing limits while draining a backlog of queued passwords.
constexpr std::size_t kSaveBatchSize = 32;
constexpr auto kSaveBatchInterval = std::chrono::seconds(1);

// Appends a TOML basic string directly to `out`.
void append_toml_string(std::string& out, const std::string& s) {
  out += '"';
  for (const char c : s) {
    if (c == '"' || c == '\\') out += '\\';
    if (static_cast<unsigned char>(c) < 0x20) continue;
    out += c;
  }
  out += '"';
}

std::string ordinal(long long n) {
  const long long tens = n % 100;
  const char* suffix = "th";
  if (tens < 11 || tens > 13) {
    if (n % 10 == 1) suffix = "st";
    else if (n % 10 == 2) suffix = "nd";
    else if (n % 10 == 3) suffix = "rd";
  }
  return std::to_string(n) + suffix;
}

// The server's message from an error reply, if it sent one.
std::string error_message(const http::Response& r) {
  if (!r.error.empty()) return r.error;
  if (const auto reply = json::parse(r.body)) {
    const std::string message = (*reply)["error"]["message"].string();
    if (!message.empty()) return message;
  }
  return "the server answered " + std::to_string(r.status);
}

std::string random_verifier() {
  std::random_device device;
  unsigned char bytes[32];
  for (unsigned char& b : bytes) b = static_cast<unsigned char>(device() & 0xFF);
  return base64url(bytes, sizeof(bytes));
}

}  // namespace

std::string base64url(const unsigned char* data, std::size_t size) {
  static constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  std::string out;
  std::size_t i = 0;
  for (; i + 2 < size; i += 3) {
    const unsigned v = (data[i] << 16) | (data[i + 1] << 8) | data[i + 2];
    out += kAlphabet[(v >> 18) & 63];
    out += kAlphabet[(v >> 12) & 63];
    out += kAlphabet[(v >> 6) & 63];
    out += kAlphabet[v & 63];
  }
  if (size - i == 1) {
    const unsigned v = data[i] << 16;
    out += kAlphabet[(v >> 18) & 63];
    out += kAlphabet[(v >> 12) & 63];
  } else if (size - i == 2) {
    const unsigned v = (data[i] << 16) | (data[i + 1] << 8);
    out += kAlphabet[(v >> 18) & 63];
    out += kAlphabet[(v >> 12) & 63];
    out += kAlphabet[(v >> 6) & 63];
  }
  return out;
}

std::string pkce_challenge(const std::string& verifier) {
  installer::Sha256 sha;
  sha.update(verifier.data(), verifier.size());
  const std::string hex = sha.hex();
  unsigned char digest[32];
  for (std::size_t i = 0; i < 32; ++i)
    digest[i] = static_cast<unsigned char>(std::stoi(hex.substr(i * 2, 2), nullptr, 16));
  return base64url(digest, sizeof(digest));
}

std::string format_time(long long ms) {
  if (ms < 0) ms = 0;
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%lld'%02lld\"%03lld", ms / 60000, ms / 1000 % 60, ms % 1000);
  return buf;
}

Client::Client(Config config) : config_(std::move(config)) {
  default_transport_ = !config_.transport;
  if (!config_.transport) config_.transport = [](const http::Request& r, http::Cancel* c) { return http::send(r, c); };
  while (!config_.server.empty() && config_.server.back() == '/') config_.server.pop_back();
  load();
  if (state_ == State::SignedIn && !pending_.empty()) jobs_.push_back(Job::Send);
  thread_ = std::thread([this] { run(); });
}

Client::~Client() {
  {
    std::lock_guard lock(mutex_);
    stop_ = true;
  }
  cancel_.cancel();
  wake_.notify_all();
  thread_.join();
  persist_if_dirty();
}

Client::View Client::view() const {
  std::lock_guard lock(mutex_);
  return {state_, name_, pending_.size()};
}

void Client::sign_in() {
  std::lock_guard lock(mutex_);
  if (state_ != State::SignedOut) return;
  state_ = State::SigningIn;
  cancel_sign_in_ = false;
  jobs_.push_back(Job::SignIn);
  wake_.notify_all();
}

void Client::cancel_sign_in() {
  std::lock_guard lock(mutex_);
  if (state_ != State::SigningIn) return;
  cancel_sign_in_ = true;
  wake_.notify_all();
}

void Client::sign_out() {
  std::optional<Snapshot> snap;
  {
    std::lock_guard lock(mutex_);
    if (state_ == State::SigningIn) {
      cancel_sign_in_ = true;
      wake_.notify_all();
      return;
    }
    if (state_ != State::SignedIn) return;
    // Signed out at once here; the server is told on the client's thread.
    logout_token_ = token_;
    token_.clear();
    name_.clear();
    pending_.clear();
    pending_set_.clear();
    state_ = State::SignedOut;
    ++revision_;
    snap = snapshot_locked();
    jobs_.push_back(Job::SignOut);
    wake_.notify_all();
  }
  if (snap) persist(*snap);
}

void Client::set_sending(bool on) {
  std::lock_guard lock(mutex_);
  if (sending_ == on) return;
  sending_ = on;
  if (on && state_ == State::SignedIn && !pending_.empty()) {
    jobs_.push_back(Job::Send);
    wake_.notify_all();
  }
}

void Client::submit(const std::string& password) {
  std::optional<Snapshot> snap;
  {
    std::lock_guard lock(mutex_);
    if (config_.board.empty() || password.empty()) return;
    if (state_ != State::SignedIn || !sending_) {
      std::fprintf(stderr, "[online] a Ranking Password wasn't sent: %s\n",
                   state_ != State::SignedIn ? "not signed in" : "sending is off");
      return;
    }
    if (!pending_set_.insert(password).second) return;
    pending_.push_back(std::make_shared<const std::string>(password));
    ++revision_;
    snap = snapshot_locked();
    jobs_.push_back(Job::Send);
    wake_.notify_all();
  }
  if (snap) persist(*snap);
}

std::string Client::take_browser_url() {
  std::lock_guard lock(mutex_);
  std::string url;
  url.swap(browser_url_);
  return url;
}

void Client::wait_idle() {
  std::unique_lock lock(mutex_);
  idle_.wait(lock, [&] { return jobs_.empty() && !busy_; });
}

void Client::run() {
  std::unique_lock lock(mutex_);
  for (;;) {
    if (stop_) break;
    if (!jobs_.empty()) {
      const Job job = jobs_.front();
      jobs_.pop_front();
      busy_ = true;
      lock.unlock();
      switch (job) {
        case Job::SignIn: do_sign_in(); break;
        case Job::SignOut: do_sign_out(); break;
        case Job::Send: do_send(); break;
      }
      lock.lock();
      busy_ = false;
      continue;
    }
    idle_.notify_all();
    if (retry_at_ != Clock::time_point{} && state_ == State::SignedIn && sending_ && !pending_.empty()) {
      if (wake_.wait_until(lock, retry_at_) == std::cv_status::timeout && !stop_ && jobs_.empty()) {
        retry_at_ = {};
        jobs_.push_back(Job::Send);
      }
    } else {
      wake_.wait(lock);
    }
  }
  busy_ = false;
  idle_.notify_all();
}

http::Request Client::make_request(const std::string& method, const std::string& path, const std::string& body,
                                   const std::string& token) const {
  http::Request r;
  r.method = method;
  r.url = config_.server + path;
  r.headers.push_back("Accept: application/json");
  if (!config_.client.empty()) r.headers.push_back("OpenGP-Client: " + config_.client);
  if (!body.empty()) r.headers.push_back("Content-Type: application/json");
  if (!token.empty()) r.headers.push_back("Authorization: Bearer " + token);
  r.body = body;
  return r;
}

http::Response Client::request(const std::string& method, const std::string& path, const std::string& body,
                               const std::string& token) {
  return config_.transport(make_request(method, path, body, token), &cancel_);
}

void Client::do_sign_in() {
  auto give_up = [&](const std::string& message, bool problem) {
    {
      std::lock_guard lock(mutex_);
      state_ = State::SignedOut;
    }
    if (!message.empty()) notify(message, problem);
  };
  if (config_.server.empty()) return give_up("Signing in isn't available: no server is set", true);

  const http::Response service = request("GET", "/v1", "", "");
  if (service.status == 0) return give_up("Can't sign in: " + service.error, true);
  const auto info = json::parse(service.body);
  if (service.status != 200 || !info) return give_up("Can't sign in: " + error_message(service), true);
  if (!(*info)["features"]["sign_in"]["discord"].boolean())
    return give_up("Signing in isn't open on the OpenGP server yet", true);

  // The browser comes back to this listener with the sign-in's code, so the
  // session can only ever reach the OpenGP that started the sign-in.
  loopback::Listener listener;
  if (!listener.ok()) return give_up("Can't sign in: " + listener.error(), true);
  const std::string verifier = random_verifier();
  const http::Response started =
      request("POST", "/v1/auth/discord/start",
              "{\"code_challenge\":" + json::quote(pkce_challenge(verifier)) +
                  ",\"code_challenge_method\":\"S256\",\"client\":\"game\",\"redirect_uri\":" +
                  json::quote(listener.redirect_uri()) + "}",
              "");
  const auto start = json::parse(started.body);
  if (started.status != 201 || !start) return give_up("Can't sign in: " + error_message(started), true);
  const std::string login_id = (*start)["login_id"].string();
  const std::string url = (*start)["authorize_url"].string();
  const auto expires =
      Clock::now() + std::chrono::milliseconds(static_cast<long long>((*start)["expires_in"].number(600) * 1000));
  if (login_id.empty() || url.empty()) return give_up("Can't sign in: the server's answer can't be read", true);
  {
    std::lock_guard lock(mutex_);
    browser_url_ = url;
  }
  std::fprintf(stderr, "[online] signing in with Discord in the browser: %s\n", url.c_str());

  const auto back = listener.wait(login_id, expires, [&] {
    std::lock_guard lock(mutex_);
    return stop_ || cancel_sign_in_;
  });
  {
    std::lock_guard lock(mutex_);
    if (stop_) return;
    if (cancel_sign_in_) {
      state_ = State::SignedOut;
      browser_url_.clear();
      return;
    }
  }
  if (!back) return give_up("Signing in took too long: try again from the menu", true);
  const auto code = back->find("code");
  if (code == back->end() || code->second.empty()) {
    const auto error = back->find("error");
    const std::string reason = error == back->end() ? std::string() : error->second;
    if (reason == "cancelled") return give_up("Signing in was cancelled in Discord", true);
    if (reason == "expired") return give_up("Signing in took too long: try again from the menu", true);
    return give_up("Discord couldn't sign you in: try again", true);
  }

  // The code becomes the session only with the verifier this OpenGP kept.
  const http::Response traded =
      request("POST", "/v1/auth/token",
              "{\"code\":" + json::quote(code->second) + ",\"code_verifier\":" + json::quote(verifier) + "}", "");
  const auto reply = json::parse(traded.body);
  if (traded.status != 200 || !reply) return give_up("Can't sign in: " + error_message(traded), true);
  const std::string token = (*reply)["session"]["token"].string();
  const std::string name = (*reply)["account"]["display_name"].string();
  if (token.empty()) return give_up("Can't sign in: the server's answer can't be read", true);
  std::optional<Snapshot> snap;
  {
    std::lock_guard lock(mutex_);
    if (stop_) return;
    if (cancel_sign_in_) {
      // Cancelled while the code was being traded: the session it brought is
      // ended on the server too.
      state_ = State::SignedOut;
      browser_url_.clear();
      logout_token_ = token;
      jobs_.push_back(Job::SignOut);
      return;
    }
    token_ = token;
    name_ = name;
    state_ = State::SignedIn;
    ++revision_;
    snap = snapshot_locked();
    if (!pending_.empty()) jobs_.push_back(Job::Send);
  }
  if (snap) persist(*snap);
  notify("Signed in to the Internet Ranking as " + name, false);
}

void Client::do_sign_out() {
  std::string token;
  {
    std::lock_guard lock(mutex_);
    token.swap(logout_token_);
  }
  if (!token.empty()) request("POST", "/v1/auth/logout", "", token);  // the session ends here either way
}

void Client::do_send() {
  struct FlushGuard {
    Client* self;
    ~FlushGuard() { self->persist_if_dirty(); }
  } flush_guard{this};

  const std::string path = "/v1/rankings/" + config_.board + "/submissions";
  bool probed_ok = false;
  std::size_t unsaved_count = 0;
  auto last_save = Clock::now();

  auto process_response = [&](const std::string& password, const std::string& token, const http::Response& r) -> bool {
    if (r.status == 401) {
      signed_out_by_server(token);
      return false;
    }
    const bool taken = r.status == 200 || r.status == 201;
    const bool refused = r.status == 400 || r.status == 404 || r.status == 409 || r.status == 422;
    if (!taken && !refused) {
      // No answer, or the server can't take it now (503 while it can't check
      // this game's passwords, 429, 5xx): kept for later.
      bool tell = false;
      {
        std::lock_guard lock(mutex_);
        if (stop_ || state_ != State::SignedIn || token_ != token) return false;
        retry_at_ = Clock::now() + config_.retry_after;
        tell = !told_unsent_;
        told_unsent_ = true;
      }
      if (tell)
        notify("Your Time Attack time couldn't be sent to the Internet Ranking (" + error_message(r) +
                   "): OpenGP will try again",
               true);
      return false;
    }
    {
      std::lock_guard lock(mutex_);
      if (state_ != State::SignedIn || token_ != token) return false;
      if (!pending_.empty() && *pending_.front() == password) {
        pending_.pop_front();
        pending_set_.erase(password);
      } else if (pending_set_.erase(password) > 0) {
        pending_.erase(
            std::remove_if(pending_.begin(), pending_.end(), [&](const auto& p) { return *p == password; }),
            pending_.end());
      }
      told_unsent_ = false;
      ++revision_;
      ++unsaved_count;
    }
    if (taken) probed_ok = true;
    if (refused) {
      notify("The Internet Ranking didn't take your time: " + error_message(r), true);
      return true;
    }
    const auto reply = json::parse(r.body);
    if (!reply) {
      notify("Your time was sent to the Internet Ranking", false);
      return true;
    }
    const json::Value& entry = (*reply)["entry"];
    const json::Value& standing = (*reply)["standing"];
    if (!(*reply)["created"].boolean(true)) {
      notify("That time is on the Internet Ranking already", false);
      return true;
    }
    const int course_number = static_cast<int>(entry["chart"]["course"].number(-1));
    std::string course = config_.course_name ? config_.course_name(course_number) : std::string();
    if (!course.empty() && entry["chart"]["direction"].string() == "reverse") course += " (reverse)";
    std::string message = "Internet Ranking: " + (course.empty() ? std::string() : course + " in ") +
                          format_time(static_cast<long long>(entry["time_ms"].number()));
    if (standing.type() == json::Value::Type::Object) {
      const long long players = static_cast<long long>(standing["players"].number());
      message += ", " + ordinal(static_cast<long long>(standing["rank"].number())) + " of " +
                 std::to_string(players) + (players == 1 ? " player" : " players");
      if (!standing["personal_best"].boolean(true))
        message += " (your best is " + format_time(static_cast<long long>(standing["best_time_ms"].number())) + ")";
    }
    notify(message, false);
    return true;
  };

  auto maybe_checkpoint = [&] {
    if (unsaved_count == 0) return;
    if (unsaved_count < kSaveBatchSize && Clock::now() - last_save < kSaveBatchInterval) return;
    std::optional<Snapshot> snap;
    {
      std::lock_guard lock(mutex_);
      // When empty, the loop ends immediately and FlushGuard writes the final state once.
      if (!pending_.empty()) snap = snapshot_locked();
    }
    if (snap) {
      persist(*snap);
      unsaved_count = 0;
      last_save = Clock::now();
    }
  };

  for (;;) {
    std::vector<std::string> batch;
    std::string token;
    {
      std::lock_guard lock(mutex_);
      if (stop_ || state_ != State::SignedIn || !sending_ || pending_.empty()) return;
      token = token_;
      const std::size_t count =
          (default_transport_ && probed_ok) ? std::min<std::size_t>(pending_.size(), kSaveBatchSize) : 1;
      batch.reserve(count);
      for (std::size_t i = 0; i < count; ++i) batch.push_back(*pending_[i]);
    }

    if (batch.size() == 1) {
      const http::Response r =
          request("POST", path, "{\"password\":" + json::quote(batch[0]) + ",\"source\":\"opengp\"}", token);
      if (!process_response(batch[0], token, r)) return;
      maybe_checkpoint();
      continue;
    }

    std::vector<http::Request> requests;
    requests.reserve(batch.size());
    for (const std::string& pw : batch)
      requests.push_back(make_request("POST", path, "{\"password\":" + json::quote(pw) + ",\"source\":\"opengp\"}", token));
    const std::vector<http::Response> responses = http::send_batch(requests, &cancel_);
    const std::size_t count = std::min(responses.size(), batch.size());
    for (std::size_t i = 0; i < count; ++i) {
      if (!process_response(batch[i], token, responses[i])) return;
    }
    if (count < batch.size()) return;
    maybe_checkpoint();
  }
}

void Client::signed_out_by_server(const std::string& expected_token) {
  std::optional<Snapshot> snap;
  {
    std::lock_guard lock(mutex_);
    if (state_ != State::SignedIn || token_ != expected_token) return;
    token_.clear();
    name_.clear();
    state_ = State::SignedOut;
    ++revision_;
    snap = snapshot_locked();  // unsent passwords stay, for when the player signs in again
  }
  if (snap) persist(*snap);
  notify("Your Internet Ranking sign-in has ended: sign in again from the menu (Game)", true);
}

void Client::notify(const std::string& message, bool problem) {
  if (config_.notify) config_.notify(message, problem);
  else std::fprintf(stderr, "[online] %s\n", message.c_str());
}

void Client::load() {
  std::ifstream f(os::utf8_path(config_.state_path), std::ios::binary);
  if (!f) return;
  const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  toml::parse_result parsed = toml::parse(text);
  if (!parsed) {
    std::fprintf(stderr, "[online] %s can't be read: signed out\n", config_.state_path.c_str());
    return;
  }
  const toml::table& root = parsed.table();
  token_ = root["session"]["token"].value_or(std::string());
  name_ = root["session"]["name"].value_or(std::string());
  if (!token_.empty()) state_ = State::SignedIn;
  if (const toml::table* pending = root["pending"].as_table()) {
    for (const auto& [key, value] : *pending) {
      const std::string board(key.str());
      if (const toml::array* a = value.as_array()) {
        if (board == config_.board) {
          for (const auto& item : *a) {
            if (auto s = item.value<std::string>()) {
              if (pending_set_.insert(*s).second) pending_.push_back(std::make_shared<const std::string>(std::move(*s)));
            }
          }
        } else {
          std::vector<std::string> list;
          for (const auto& item : *a)
            if (auto s = item.value<std::string>()) list.push_back(std::move(*s));
          other_pending_[board] = std::move(list);
        }
      }
    }
  }
}

Client::Snapshot Client::snapshot_locked() const {
  Snapshot snap;
  snap.revision = revision_;
  snap.token = token_;
  snap.name = name_;
  snap.pending.assign(pending_.begin(), pending_.end());
  return snap;
}

void Client::persist(const Snapshot& snap) {
  std::lock_guard save_lock(save_mutex_);
  if (snap.revision <= saved_revision_.load(std::memory_order_relaxed)) return;
  if (snap.revision < attempted_revision_) return;
  attempted_revision_ = snap.revision;

  std::string text;
  text.reserve(256 + snap.pending.size() * 32);
  text +=
      "# OpenGP's sign-in to its online services (the Internet Ranking). Keep this file to\n"
      "# yourself: it signs in as you. The menu signs out (Game, Internet Ranking).\n";
  if (!snap.token.empty()) {
    text += "\n[session]\ntoken = ";
    append_toml_string(text, snap.token);
    text += "\nname = ";
    append_toml_string(text, snap.name);
    text += '\n';
  }

  const bool has_own = !config_.board.empty() && !snap.pending.empty();
  bool any = has_own;
  if (!any) {
    for (const auto& [board, list] : other_pending_) {
      if (!list.empty()) {
        any = true;
        break;
      }
    }
  }
  if (any) {
    text += "\n# Ranking Passwords not sent yet, by game.\n[pending]\n";
    auto write_own = [&] {
      text += config_.board;
      text += " = [";
      for (std::size_t i = 0; i < snap.pending.size(); ++i) {
        if (i) text += ", ";
        append_toml_string(text, *snap.pending[i]);
      }
      text += "]\n";
    };
    bool wrote_own = !has_own;
    for (const auto& [board, list] : other_pending_) {
      if (!wrote_own && config_.board < board) {
        write_own();
        wrote_own = true;
      }
      if (list.empty()) continue;
      text += board;
      text += " = [";
      for (std::size_t i = 0; i < list.size(); ++i) {
        if (i) text += ", ";
        append_toml_string(text, list[i]);
      }
      text += "]\n";
    }
    if (!wrote_own) write_own();
  }

  std::string error;
  if (os::write_private_file_atomically(config_.state_path, text.data(), text.size(), &error)) {
    saved_revision_.store(snap.revision, std::memory_order_release);
  } else {
    std::fprintf(stderr, "[online] %s\n", error.c_str());
  }
}

void Client::persist_if_dirty() {
  std::optional<Snapshot> snap;
  {
    std::lock_guard lock(mutex_);
    if (revision_ > saved_revision_.load(std::memory_order_acquire)) snap = snapshot_locked();
  }
  if (snap) persist(*snap);
}

}  // namespace online
