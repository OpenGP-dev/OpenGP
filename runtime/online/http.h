// SPDX-License-Identifier: GPL-3.0-or-later
//
// HTTPS requests for the online services, made with the system's curl (as the
// installer's downloads are): it comes with Windows 10 and later, macOS and
// Linux distributions, so OpenGP needs no TLS library of its own. A request
// goes to curl as a config on its standard input, never on its command line,
// so other programs can't see the session token.
#pragma once

#include <memory>
#include <string>
#include <vector>

namespace online::http {

struct Request {
  std::string method = "GET";
  std::string url;
  std::vector<std::string> headers;  // "Name: value"
  std::string body;                  // sent if not empty
  int timeout_seconds = 20;
};

struct Response {
  int status = 0;     // the HTTP status; 0 if there was no answer (see `error`)
  std::string body;
  std::string error;  // why there was no answer
};

// Stops a request in flight (from any thread): its curl is ended, and it
// returns at once with no answer. Once cancelled, later requests made with
// it don't start.
class Cancel {
 public:
  Cancel();
  ~Cancel();
  Cancel(const Cancel&) = delete;
  Cancel& operator=(const Cancel&) = delete;
  void cancel();
  bool cancelled() const;

  struct State;
  State& state() { return *state_; }

 private:
  std::unique_ptr<State> state_;
};

// Sends the request and waits for the answer.
Response send(const Request& request, Cancel* cancel = nullptr);

// Sends multiple requests through curl, reusing its connection pool (--next
// on curl's stdin config, never its command line) and stopping on the first
// transport error or cancellation. Returns one Response per attempted request
// (up to requests.size()).
std::vector<Response> send_batch(const std::vector<Request>& requests, Cancel* cancel = nullptr);

// The curl config for a request (exposed for tests).
std::string curl_config(const Request& request);

// curl's output (the body, then a line with the status, from --write-out)
// and exit code as a Response (exposed for tests).
Response parse_curl_output(int exit_code, const std::string& output);

// curl's output for a --next batch separated by `marker` (exposed for tests).
std::vector<Response> parse_curl_batch_output(int exit_code, const std::string& output, const std::string& marker,
                                              std::size_t expected);

}  // namespace online::http
