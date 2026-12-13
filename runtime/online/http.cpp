// SPDX-License-Identifier: GPL-3.0-or-later

#include "online/http.h"

#include <cstdlib>

namespace online::http {

namespace {

// A quoted value in a curl config file.
std::string config_string(const std::string& s) {
  std::string out = "\"";
  for (const char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default: out += c;
    }
  }
  return out + "\"";
}

// What curl's exit codes mean for the player.
std::string curl_error(int code) {
  switch (code) {
    case 5:
    case 6: return "the server's name can't be looked up (is the computer online?)";
    case 7: return "the server can't be reached";
    case 28: return "the server took too long to answer";
    case 35:
    case 60: return "a secure connection to the server can't be made";
    default: return "curl stopped with error " + std::to_string(code);
  }
}

}  // namespace

std::string curl_config(const Request& request) {
  std::string c;
  c += "silent\nshow-error\n";
  c += "proto = \"=https,http\"\n";
  c += "connect-timeout = 10\n";
  c += "max-time = " + std::to_string(request.timeout_seconds) + "\n";
  c += "request = " + config_string(request.method) + "\n";
  c += "url = " + config_string(request.url) + "\n";
  for (const std::string& h : request.headers) c += "header = " + config_string(h) + "\n";
  if (!request.body.empty()) c += "data-raw = " + config_string(request.body) + "\n";
  c += "write-out = \"\\n%{http_code}\"\n";
  return c;
}

Response parse_curl_output(int exit_code, const std::string& output) {
  Response r;
  if (exit_code != 0) {
    r.error = exit_code < 0 ? "curl can't be started" : curl_error(exit_code);
    return r;
  }
  const std::size_t nl = output.rfind('\n');
  const std::string code = nl == std::string::npos ? output : output.substr(nl + 1);
  r.status = std::atoi(code.c_str());
  r.body = nl == std::string::npos ? std::string() : output.substr(0, nl);
  if (r.status <= 0) {
    r.status = 0;
    r.error = "the server's answer can't be read";
  }
  return r;
}

Response send(const Request& request, Cancel* cancel) {
  const std::string config = curl_config(request);
  if (config.size() > os::kMaxProcessInput) return {0, {}, "the request is too large"};
  os::ProcessOptions options;
  options.input = &config;
  options.cancel = cancel;
  const os::ProcessResult curl = os::run_process({os::system_tool("curl"), "--config", "-"}, options);
  if (cancel && cancel->cancelled()) return {0, {}, "cancelled"};
  return parse_curl_output(curl.exit_code, curl.output);
}

}  // namespace online::http
