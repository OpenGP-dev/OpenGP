// SPDX-License-Identifier: GPL-3.0-or-later

#include "online/http.h"

#include <cerrno>
#include <cstdlib>
#include <mutex>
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

struct Run {
  int exit_code = -1;  // -1: curl couldn't be started (or was cancelled)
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

Run run_curl(const std::string& config, Cancel* cancel) {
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
  DWORD written = 0;
  WriteFile(in_write, config.data(), static_cast<DWORD>(config.size()), &written, nullptr);
  CloseHandle(in_write);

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
  while (ReadFile(out_read, buf, sizeof(buf), &n, nullptr) && n > 0) run.output.append(buf, n);
  CloseHandle(out_read);
  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD code = 0;
  GetExitCodeProcess(pi.hProcess, &code);
  {
    std::lock_guard lock(cancel->state().mutex);
    cancel->state().process = nullptr;
    run.exit_code = cancel->state().cancelled ? -1 : static_cast<int>(code);
  }
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  return run;
}
#else
Run run_curl(const std::string& config, Cancel* cancel) {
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
    run.output.append(buf, static_cast<std::size_t>(n));
  }
  close(out[0]);
  int status = 0;
  pid_t waited;
  while ((waited = waitpid(pid, &status, 0)) < 0 && errno == EINTR) {
  }
  {
    std::lock_guard lock(cancel->state().mutex);
    cancel->state().pid = 0;
    run.exit_code = cancel->state().cancelled || waited != pid || !WIFEXITED(status) ? -1 : WEXITSTATUS(status);
  }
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
  if (config.size() > kMaxConfig) return {0, {}, "the request is too large"};
  Cancel own;
  Run run = run_curl(config, cancel ? cancel : &own);
  if (cancel && cancel->cancelled()) return {0, {}, "cancelled"};
  return parse_curl_output(run.exit_code, run.output);
}

}  // namespace online::http
