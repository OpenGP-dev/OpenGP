// SPDX-License-Identifier: GPL-3.0-or-later

#include "online/http.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <mutex>
#include <random>
#include <string_view>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace online::http {

struct Cancel::State {
  std::mutex mutex;
  bool cancelled = false;
#ifdef _WIN32
  HANDLE process = nullptr;  // curl, while a request is in flight
#else
  pid_t pid = 0;
#endif
};

Cancel::Cancel() : state_(std::make_unique<State>()) {}
Cancel::~Cancel() = default;

void Cancel::cancel() {
  std::lock_guard lock(state_->mutex);
  state_->cancelled = true;
#ifdef _WIN32
  if (state_->process) TerminateProcess(state_->process, 1);
#else
  if (state_->pid > 0) kill(state_->pid, SIGKILL);
#endif
}

bool Cancel::cancelled() const {
  std::lock_guard lock(state_->mutex);
  return state_->cancelled;
}

namespace {

// The config's pipe is filled before curl starts, so it must fit in the
// pipe's buffer (16 KB at least everywhere).
constexpr std::size_t kMaxConfig = 16 * 1024;
constexpr std::size_t kMaxBatchConfig = 15 * 1024;
constexpr std::size_t kMaxSingleResponse = 1024 * 1024;
constexpr std::size_t kMaxBatchResponse = 4 * 1024 * 1024;

// A quoted value in a curl config file. NUL bytes cannot be represented in
// curl's text config format and are never emitted.
std::string config_string(const std::string& s) {
  std::string out = "\"";
  for (const char c : s) {
    switch (c) {
      case '\0': break;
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

// Rejects requests that could inject HTTP headers or break curl's config
// parser (NUL bytes, CR/LF or control characters in method, URL, or headers).
bool valid_request(const Request& r) {
  if (r.method.empty() || r.url.empty()) return false;
  for (const char c : r.method) {
    const auto u = static_cast<unsigned char>(c);
    if (u <= 0x20 || u >= 0x7F) return false;
  }
  for (const char c : r.url) {
    const auto u = static_cast<unsigned char>(c);
    if (u < 0x20 || u == 0x7F) return false;
  }
  for (const std::string& h : r.headers) {
    for (const char c : h) {
      const auto u = static_cast<unsigned char>(c);
      if ((u < 0x20 && c != '\t') || u == 0x7F) return false;
    }
  }
  if (r.body.find('\0') != std::string::npos) return false;
  return true;
}

std::string random_marker() {
  std::random_device device;
  char buf[33];
  for (int i = 0; i < 4; ++i) std::snprintf(buf + i * 8, 9, "%08x", static_cast<unsigned>(device()));
  return std::string("__OGP_") + buf + "__";
}

bool parse_uint(std::string_view text, std::size_t* out) {
  if (text.empty()) return false;
  std::size_t value = 0;
  for (const char c : text) {
    if (c < '0' || c > '9') return false;
    const std::size_t digit = static_cast<std::size_t>(c - '0');
    if (value > (std::numeric_limits<std::size_t>::max() - digit) / 10) return false;
    value = value * 10 + digit;
  }
  *out = value;
  return true;
}

struct Run {
  int exit_code = -1;  // -1: curl couldn't be started (or was cancelled)
  bool too_large = false;
  std::string output;
};

#ifdef _WIN32
std::wstring widen(const std::string& s) {
  if (s.empty()) return {};
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(static_cast<std::size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
  return w;
}

Run run_curl(const std::string& config, Cancel* cancel, std::size_t max_output) {
  Run run;
  // The copy of curl that comes with Windows, not one that happens to be first
  // on the PATH.
  const char* root = std::getenv("SystemRoot");
  std::wstring command = L"\"" + widen(std::string(root ? root : "C:\\Windows") + "\\System32\\curl.exe") +
                         L"\" --config -";
  SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
  HANDLE in_read = nullptr, in_write = nullptr, out_read = nullptr, out_write = nullptr;
  if (!CreatePipe(&in_read, &in_write, &sa, 64 * 1024)) return run;
  if (!CreatePipe(&out_read, &out_write, &sa, 0)) {
    CloseHandle(in_read);
    CloseHandle(in_write);
    return run;
  }
  SetHandleInformation(in_write, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
  std::size_t written_total = 0;
  bool write_ok = true;
  while (written_total < config.size()) {
    DWORD written = 0;
    const DWORD chunk = static_cast<DWORD>(config.size() - written_total);
    if (!WriteFile(in_write, config.data() + written_total, chunk, &written, nullptr) || written == 0) {
      write_ok = false;
      break;
    }
    written_total += written;
  }
  CloseHandle(in_write);
  if (!write_ok) {
    CloseHandle(in_read);
    CloseHandle(out_read);
    CloseHandle(out_write);
    return run;
  }

  // Only these two pipe ends are inherited (as the installer's processes do).
  SIZE_T attr_size = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
  std::vector<char> attr_buffer(attr_size);
  auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buffer.data());
  HANDLE inherited[] = {in_read, out_write};
  const bool have_attrs = InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size) &&
                          UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited,
                                                    sizeof(inherited), nullptr, nullptr);
  STARTUPINFOEXW si{};
  si.StartupInfo.cb = sizeof(si);
  si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  si.StartupInfo.hStdInput = in_read;
  si.StartupInfo.hStdOutput = out_write;
  si.StartupInfo.hStdError = out_write;
  if (have_attrs) si.lpAttributeList = attrs;
  PROCESS_INFORMATION pi{};
  BOOL ok = FALSE;
  {
    std::lock_guard lock(cancel->state().mutex);
    if (!cancel->state().cancelled) {
      ok = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
                          CREATE_NO_WINDOW | (have_attrs ? EXTENDED_STARTUPINFO_PRESENT : 0), nullptr, nullptr,
                          &si.StartupInfo, &pi);
      if (ok) cancel->state().process = pi.hProcess;
    }
  }
  if (have_attrs) DeleteProcThreadAttributeList(attrs);
  CloseHandle(in_read);
  CloseHandle(out_write);
  if (!ok) {
    CloseHandle(out_read);
    return run;
  }
  char buf[4096];
  DWORD n = 0;
  while (ReadFile(out_read, buf, sizeof(buf), &n, nullptr) && n > 0) {
    if (run.output.size() + n > max_output) {
      run.too_large = true;
      TerminateProcess(pi.hProcess, 1);
      break;
    }
    run.output.append(buf, n);
  }
  CloseHandle(out_read);
  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD code = 0;
  GetExitCodeProcess(pi.hProcess, &code);
  {
    std::lock_guard lock(cancel->state().mutex);
    cancel->state().process = nullptr;
    run.exit_code = cancel->state().cancelled || run.too_large ? -1 : static_cast<int>(code);
  }
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  return run;
}
#else
Run run_curl(const std::string& config, Cancel* cancel, std::size_t max_output) {
  Run run;
  int in[2], out[2];
  if (pipe(in) != 0) return run;
  if (pipe(out) != 0) {
    close(in[0]);
    close(in[1]);
    return run;
  }
  for (const int fd : {in[0], in[1], out[0], out[1]}) fcntl(fd, F_SETFD, FD_CLOEXEC);
  // Written before curl starts, while this process still has the read end
  // open: a curl that exits early can't raise SIGPIPE here.
  std::size_t done = 0;
  while (done < config.size()) {
    const ssize_t n = write(in[1], config.data() + done, config.size() - done);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    done += static_cast<std::size_t>(n);
  }
  close(in[1]);
  if (done != config.size()) {
    close(in[0]);
    close(out[0]);
    close(out[1]);
    return run;
  }

  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_adddup2(&actions, in[0], 0);
  posix_spawn_file_actions_adddup2(&actions, out[1], 1);
  posix_spawn_file_actions_adddup2(&actions, out[1], 2);
  char curl[] = "curl", flag[] = "--config", dash[] = "-";
  char* argv[] = {curl, flag, dash, nullptr};
  pid_t pid = 0;
  int err = -1;
  {
    std::lock_guard lock(cancel->state().mutex);
    if (!cancel->state().cancelled) {
      err = posix_spawnp(&pid, "curl", &actions, nullptr, argv, environ);
      if (err == 0) cancel->state().pid = pid;
    }
  }
  posix_spawn_file_actions_destroy(&actions);
  close(in[0]);
  close(out[1]);
  if (err != 0) {
    close(out[0]);
    return run;
  }
  char buf[4096];
  ssize_t n;
  while ((n = read(out[0], buf, sizeof(buf))) != 0) {
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (run.output.size() + static_cast<std::size_t>(n) > max_output) {
      run.too_large = true;
      kill(pid, SIGKILL);
      break;
    }
    run.output.append(buf, static_cast<std::size_t>(n));
  }
  close(out[0]);
  // Wait for curl to exit without reaping yet (WNOWAIT) so its PID cannot be
  // recycled before cancel->state().pid is cleared under the mutex.
  siginfo_t si{};
  while (waitid(P_PID, static_cast<id_t>(pid), &si, WEXITED | WNOWAIT) < 0 && errno == EINTR) {
  }
  bool was_cancelled = false;
  {
    std::lock_guard lock(cancel->state().mutex);
    cancel->state().pid = 0;
    was_cancelled = cancel->state().cancelled;
  }
  int status = 0;
  pid_t waited;
  while ((waited = waitpid(pid, &status, 0)) < 0 && errno == EINTR) {
  }
  run.exit_code = was_cancelled || run.too_large || waited != pid || !WIFEXITED(status) ? -1 : WEXITSTATUS(status);
  return run;
}
#endif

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

std::string curl_batch_entry(const Request& request, const std::string& marker) {
  std::string c;
  c.reserve(256 + request.url.size() + request.body.size());
  c += "proto = \"=https,http\"\n";
  c += "connect-timeout = 10\n";
  c += "max-time = " + std::to_string(std::max(request.timeout_seconds, 1)) + "\n";
  c += "request = " + config_string(request.method) + "\n";
  c += "url = " + config_string(request.url) + "\n";
  for (const std::string& h : request.headers) c += "header = " + config_string(h) + "\n";
  if (!request.body.empty()) c += "data-raw = " + config_string(request.body) + "\n";
  c += "write-out = \"\\n" + marker + "%{http_code}:%{size_download}\\n\"\n";
  return c;
}

}  // namespace

std::string curl_config(const Request& request) {
  std::string c;
  c += "silent\nshow-error\n";
  c += "proto = \"=https,http\"\n";
  c += "connect-timeout = 10\n";
  c += "max-time = " + std::to_string(std::max(request.timeout_seconds, 1)) + "\n";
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

std::vector<Response> parse_curl_batch_output(int exit_code, const std::string& output, const std::string& marker,
                                              std::size_t expected) {
  std::vector<Response> out;
  if (expected == 0) return out;

  auto fail_batch = [&] {
    Response err;
    err.error = exit_code != 0 ? (exit_code < 0 ? "curl can't be started" : curl_error(exit_code))
                               : "the server's answer can't be read";
    return std::vector<Response>{std::move(err)};
  };

  // Parse right-to-left using each transfer's exact %{size_download} byte count
  // from curl's trailer (`\n<marker><http_code>:<size_download>\n`). Because
  // every body is skipped by exact byte length without scanning inside it,
  // hostile response bodies containing the marker, NUL bytes, or fake trailers
  // cannot spoof framing boundaries.
  std::size_t cursor = output.size();
  bool framing_ok = true;
  while (cursor > 0 && out.size() < expected) {
    if (output[cursor - 1] != '\n' || cursor < 2) {
      framing_ok = false;
      break;
    }
    const std::size_t line_nl = output.rfind('\n', cursor - 2);
    if (line_nl == std::string::npos) {
      framing_ok = false;
      break;
    }
    const std::string_view trailer(output.data() + line_nl + 1, (cursor - 1) - (line_nl + 1));
    if (trailer.size() <= marker.size() || trailer.substr(0, marker.size()) != marker) {
      framing_ok = false;
      break;
    }
    const std::string_view fields = trailer.substr(marker.size());
    const std::size_t colon = fields.find(':');
    if (colon == std::string_view::npos) {
      framing_ok = false;
      break;
    }
    std::size_t status_val = 0, body_len = 0;
    if (!parse_uint(fields.substr(0, colon), &status_val) || !parse_uint(fields.substr(colon + 1), &body_len) ||
        body_len > line_nl) {
      framing_ok = false;
      break;
    }
    const std::size_t body_start = line_nl - body_len;
    Response r;
    if (status_val > 0 && status_val <= 999) {
      r.status = static_cast<int>(status_val);
      r.body.assign(output.data() + body_start, body_len);
    } else {
      r.status = 0;
      r.error = "the server's answer can't be read";
    }
    out.push_back(std::move(r));
    cursor = body_start;
  }

  if (!framing_ok || cursor != 0) return fail_batch();
  std::reverse(out.begin(), out.end());

  if (exit_code != 0) {
    Response err;
    err.error = exit_code < 0 ? "curl can't be started" : curl_error(exit_code);
    // With fail-early, curl stops on the first failing transfer, which may
    // still have written a trailer (e.g. CURLE_PARTIAL_FILE or 000:0).
    if (out.empty()) out.push_back(std::move(err));
    else out.back() = std::move(err);
  } else if (out.size() < expected) {
    out.push_back({0, {}, "the server's answer can't be read"});
  }
  return out;
}

Response send(const Request& request, Cancel* cancel) {
  if (cancel && cancel->cancelled()) return {0, {}, "cancelled"};
  if (!valid_request(request)) return {0, {}, "invalid request"};
  const std::string config = curl_config(request);
  if (config.size() > kMaxConfig) return {0, {}, "the request is too large"};
  Cancel own;
  Run run = run_curl(config, cancel ? cancel : &own, kMaxSingleResponse);
  if (cancel && cancel->cancelled()) return {0, {}, "cancelled"};
  if (run.too_large) return {0, {}, "the server's answer is too large"};
  return parse_curl_output(run.exit_code, run.output);
}

std::vector<Response> send_batch(const std::vector<Request>& requests, Cancel* cancel) {
  std::vector<Response> all;
  if (requests.empty()) return all;
  if (requests.size() == 1) {
    all.push_back(send(requests[0], cancel));
    return all;
  }
  if (cancel && cancel->cancelled()) {
    all.push_back({0, {}, "cancelled"});
    return all;
  }
  all.reserve(requests.size());
  Cancel own;
  Cancel* active_cancel = cancel ? cancel : &own;
  const std::string marker = random_marker();

  std::size_t idx = 0;
  while (idx < requests.size()) {
    if (cancel && cancel->cancelled()) {
      all.push_back({0, {}, "cancelled"});
      break;
    }
    // No show-error: stderr shares the output pipe and must not interleave with
    // response bodies in a --next batch; curl's exit code reports failures.
    std::string config = "silent\nfail-early\n";
    std::size_t chunk = 0;
    while (idx + chunk < requests.size()) {
      if (!valid_request(requests[idx + chunk])) {
        if (chunk == 0) {
          all.push_back({0, {}, "invalid request"});
          return all;
        }
        break;
      }
      const std::string entry = curl_batch_entry(requests[idx + chunk], marker);
      const std::size_t extra = (chunk ? 5u : 0u) + entry.size();  // "next\n" + entry
      if (chunk == 0 && config.size() + entry.size() > kMaxConfig) {
        all.push_back({0, {}, "the request is too large"});
        return all;
      }
      if (chunk > 0 && config.size() + extra > kMaxBatchConfig) break;
      if (chunk > 0) config += "next\n";
      config += entry;
      ++chunk;
    }
    const std::size_t max_out = std::min<std::size_t>(chunk * (256 * 1024), kMaxBatchResponse);
    Run run = run_curl(config, active_cancel, max_out);
    if (cancel && cancel->cancelled()) {
      all.push_back({0, {}, "cancelled"});
      break;
    }
    if (run.too_large) {
      all.push_back({0, {}, "the server's answer is too large"});
      break;
    }
    std::vector<Response> part = parse_curl_batch_output(run.exit_code, run.output, marker, chunk);
    const bool stopped = part.size() < chunk || (!part.empty() && part.back().status == 0);
    for (Response& r : part) all.push_back(std::move(r));
    idx += chunk;
    if (stopped) break;
  }
  return all;
}

}  // namespace online::http
