// SPDX-License-Identifier: GPL-3.0-or-later

#include "online/client.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <map>
#include <random>
#include <sstream>

#include "installer/sha256.h"
#include "online/json.h"
#include "os/atomic_file.h"
#include "os/utf8.h"

#define TOML_EXCEPTIONS 0
#include <toml.hpp>

namespace online {

namespace {

using Clock = std::chrono::steady_clock;

// TOML basic string.
std::string toml_string(const std::string& s) {
  std::string out = "\"";
  for (const char c : s) {
    if (c == '"' || c == '\\') out += '\\';
    if (static_cast<unsigned char>(c) < 0x20) continue;
    out += c;
  }
  return out + "\"";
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
  state_ = State::SignedOut;
  save();
  jobs_.push_back(Job::SignOut);
  wake_.notify_all();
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
  std::lock_guard lock(mutex_);
  if (config_.board.empty() || password.empty()) return;
  if (state_ != State::SignedIn || !sending_) {
    std::fprintf(stderr, "[online] a Ranking Password wasn't sent: %s\n",
                 state_ != State::SignedIn ? "not signed in" : "sending is off");
    return;
  }
  if (std::find(pending_.begin(), pending_.end(), password) != pending_.end()) return;
  pending_.push_back(password);
  save();
  jobs_.push_back(Job::Send);
  wake_.notify_all();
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

http::Response Client::request(const std::string& method, const std::string& path, const std::string& body,
                               const std::string& token) {
  http::Request r;
  r.method = method;
  r.url = config_.server + path;
  r.headers.push_back("Accept: application/json");
  if (!config_.client.empty()) r.headers.push_back("OpenGP-Client: " + config_.client);
  if (!body.empty()) r.headers.push_back("Content-Type: application/json");
  if (!token.empty()) r.headers.push_back("Authorization: Bearer " + token);
  r.body = body;
  return config_.transport(r, &cancel_);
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

  const std::string verifier = random_verifier();
  const http::Response started =
      request("POST", "/v1/auth/discord/start",
              "{\"code_challenge\":" + json::quote(pkce_challenge(verifier)) +
                  ",\"code_challenge_method\":\"S256\",\"client\":\"game\"}",
              "");
  const auto start = json::parse(started.body);
  if (started.status != 201 || !start) return give_up("Can't sign in: " + error_message(started), true);
  const std::string login_id = (*start)["login_id"].string();
  const std::string url = (*start)["authorize_url"].string();
  const auto expires = Clock::now() + std::chrono::seconds(static_cast<long long>((*start)["expires_in"].number(600)));
  const auto interval = std::chrono::milliseconds(
      static_cast<long long>((*start)["poll_interval"].number(2) * 1000 * config_.poll_scale));
  if (login_id.empty() || url.empty()) return give_up("Can't sign in: the server's answer can't be read", true);
  {
    std::lock_guard lock(mutex_);
    browser_url_ = url;
  }
  std::fprintf(stderr, "[online] signing in with Discord in the browser: %s\n", url.c_str());

  const std::string poll_body =
      "{\"login_id\":" + json::quote(login_id) + ",\"code_verifier\":" + json::quote(verifier) + "}";
  for (;;) {
    {
      std::unique_lock lock(mutex_);
      wake_.wait_for(lock, interval, [&] { return stop_ || cancel_sign_in_; });
      if (stop_) return;
      if (cancel_sign_in_) {
        state_ = State::SignedOut;
        browser_url_.clear();
        return;
      }
    }
    if (Clock::now() > expires) return give_up("Signing in took too long: try again from the menu", true);
    const http::Response polled = request("POST", "/v1/auth/discord/poll", poll_body, "");
    if (polled.status == 0 || polled.status >= 500) continue;  // try again at the next poll
    const auto reply = json::parse(polled.body);
    const std::string status = reply ? (*reply)["status"].string() : std::string();
    if (polled.status == 200 && status == "pending") continue;
    if (polled.status == 200 && status == "complete") {
      const std::string token = (*reply)["session"]["token"].string();
      const std::string name = (*reply)["account"]["display_name"].string();
      if (token.empty()) return give_up("Can't sign in: the server's answer can't be read", true);
      bool send = false;
      {
        std::lock_guard lock(mutex_);
        if (stop_) return;
        if (cancel_sign_in_) {
          // Cancelled while this poll was on its way: the session it brought
          // is ended on the server too.
          state_ = State::SignedOut;
          browser_url_.clear();
          logout_token_ = token;
          jobs_.push_back(Job::SignOut);
          return;
        }
        token_ = token;
        name_ = name;
        state_ = State::SignedIn;
        save();
        send = !pending_.empty();
        if (send) jobs_.push_back(Job::Send);
      }
      notify("Signed in to the Internet Ranking as " + name, false);
      return;
    }
    if (status == "failed")
      return give_up((*reply)["reason"].string() == "cancelled" ? "Signing in was cancelled in Discord"
                                                                  : "Discord couldn't sign you in: try again",
                     true);
    if (status == "expired") return give_up("Signing in took too long: try again from the menu", true);
    return give_up("Can't sign in: " + error_message(polled), true);
  }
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
  for (;;) {
    std::string password, token;
    {
      std::lock_guard lock(mutex_);
      if (stop_ || state_ != State::SignedIn || !sending_ || pending_.empty()) return;
      password = pending_.front();
      token = token_;
    }
    const http::Response r =
        request("POST", "/v1/rankings/" + config_.board + "/submissions",
                "{\"password\":" + json::quote(password) + ",\"source\":\"opengp\"}", token);
    if (r.status == 401) return signed_out_by_server();
    const bool taken = r.status == 200 || r.status == 201;
    const bool refused = r.status == 400 || r.status == 404 || r.status == 409 || r.status == 422;
    if (!taken && !refused) {
      // No answer, or the server can't take it now (503 while it can't check
      // this game's passwords, 429, 5xx): kept for later.
      bool tell = false;
      {
        std::lock_guard lock(mutex_);
        if (stop_) return;
        retry_at_ = Clock::now() + config_.retry_after;
        tell = !told_unsent_;
        told_unsent_ = true;
      }
      if (tell) notify("Your Time Attack time couldn't be sent to the Internet Ranking (" + error_message(r) +
                           "): OpenGP will try again", true);
      return;
    }
    {
      std::lock_guard lock(mutex_);
      pending_.erase(std::remove(pending_.begin(), pending_.end(), password), pending_.end());
      told_unsent_ = false;
      save();
    }
    if (refused) {
      notify("The Internet Ranking didn't take your time: " + error_message(r), true);
      continue;
    }
    const auto reply = json::parse(r.body);
    if (!reply) {
      notify("Your time was sent to the Internet Ranking", false);
      continue;
    }
    const json::Value& entry = (*reply)["entry"];
    const json::Value& standing = (*reply)["standing"];
    if (!(*reply)["created"].boolean(true)) {
      notify("That time is on the Internet Ranking already", false);
      continue;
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
  }
}

void Client::signed_out_by_server() {
  {
    std::lock_guard lock(mutex_);
    token_.clear();
    name_.clear();
    state_ = State::SignedOut;
    save();  // unsent passwords stay, for when the player signs in again
  }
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
      std::vector<std::string> list;
      if (const toml::array* a = value.as_array())
        for (const auto& item : *a)
          if (auto s = item.value<std::string>()) list.push_back(*s);
      if (std::string(key.str()) == config_.board) pending_ = std::move(list);
      else other_pending_[std::string(key.str())] = std::move(list);
    }
  }
}

void Client::save() {
  std::ostringstream out;
  out << "# OpenGP's sign-in to its online services (the Internet Ranking). Keep this file to\n"
         "# yourself: it signs in as you. The menu signs out (Game, Internet Ranking).\n";
  if (!token_.empty()) {
    out << "\n[session]\n"
        << "token = " << toml_string(token_) << "\n"
        << "name = " << toml_string(name_) << "\n";
  }
  std::map<std::string, std::vector<std::string>> pending = other_pending_;
  if (!config_.board.empty()) pending[config_.board] = pending_;
  bool any = false;
  for (const auto& [board, list] : pending) any = any || !list.empty();
  if (any) {
    out << "\n# Ranking Passwords not sent yet, by game.\n[pending]\n";
    for (const auto& [board, list] : pending) {
      if (list.empty()) continue;
      out << board << " = [";
      for (std::size_t i = 0; i < list.size(); ++i) out << (i ? ", " : "") << toml_string(list[i]);
      out << "]\n";
    }
  }
  const std::string text = out.str();
  std::string error;
  if (!os::write_private_file_atomically(config_.state_path, text.data(), text.size(), &error))
    std::fprintf(stderr, "[online] %s\n", error.c_str());
}

}  // namespace online
