// SPDX-License-Identifier: GPL-3.0-or-later

#include "os/process.h"

#include <cstdlib>
#include <mutex>

#include "os/utf8.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace os {

struct ProcessCancel::State {
  std::mutex mutex;
  bool cancelled = false;
#ifdef _WIN32
  HANDLE process = nullptr;  // the program, while it runs
#else
  pid_t pid = 0;
#endif
};

ProcessCancel::ProcessCancel() : state_(std::make_unique<State>()) {}
ProcessCancel::~ProcessCancel() = default;

void ProcessCancel::cancel() {
  std::lock_guard lock(state_->mutex);
  state_->cancelled = true;
#ifdef _WIN32
  if (state_->process) TerminateProcess(state_->process, 1);
#else
  if (state_->pid > 0) kill(state_->pid, SIGKILL);
#endif
}

bool ProcessCancel::cancelled() const {
  std::lock_guard lock(state_->mutex);
  return state_->cancelled;
}

namespace {

#ifdef _WIN32
// Quotes one argument the way CommandLineToArgvW (and the C runtime) splits them.
std::wstring quote(const std::wstring& arg) {
  if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) return arg;
  std::wstring out = L"\"";
  for (std::size_t i = 0;; ++i) {
    std::size_t backslashes = 0;
    while (i < arg.size() && arg[i] == L'\\') ++i, ++backslashes;
    if (i == arg.size()) {
      out.append(backslashes * 2, L'\\');
      break;
    }
    if (arg[i] == L'"') {
      out.append(backslashes * 2 + 1, L'\\');
      out += L'"';
    } else {
      out.append(backslashes, L'\\');
      out += arg[i];
    }
  }
  return out + L"\"";
}
#endif

}  // namespace

ProcessResult run_process(const std::vector<std::string>& args, const ProcessOptions& options) {
  ProcessResult result;
  if (args.empty()) return result;
  if (options.input && options.input->size() > kMaxProcessInput) {
    result.output = "too much input for " + args[0];
    return result;
  }
  ProcessCancel own;
  ProcessCancel::State& cancel = *(options.cancel ? options.cancel : &own)->state_;
  bool cancelled = false;  // before it could start
#ifdef _WIN32
  std::wstring command;
  for (const std::string& a : args) {
    if (!command.empty()) command += L' ';
    command += quote(widen(a));
  }
  SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
  HANDLE in_read = nullptr, out_read = nullptr, out_write = nullptr;
  if (options.input) {
    HANDLE in_write = nullptr;
    if (!CreatePipe(&in_read, &in_write, &sa, 64 * 1024)) return result;
    SetHandleInformation(in_write, HANDLE_FLAG_INHERIT, 0);
    DWORD written = 0;
    WriteFile(in_write, options.input->data(), static_cast<DWORD>(options.input->size()), &written, nullptr);
    CloseHandle(in_write);
  }
  if (!CreatePipe(&out_read, &out_write, &sa, 0)) {
    if (in_read) CloseHandle(in_read);
    return result;
  }
  SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
  // Only these pipe ends are inherited: with several compilers started at
  // once, each would otherwise also inherit the others' pipes, and a pipe's
  // reader would not see the end of its output until every one of them had
  // finished.
  SIZE_T attr_size = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
  std::vector<char> attr_buffer(attr_size);
  auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buffer.data());
  HANDLE inherited[2];
  DWORD inherited_count = 0;
  if (in_read) inherited[inherited_count++] = in_read;
  inherited[inherited_count++] = out_write;
  const bool have_attrs = InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size) &&
                          UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited,
                                                    inherited_count * sizeof(HANDLE), nullptr, nullptr);
  STARTUPINFOEXW si{};
  si.StartupInfo.cb = sizeof(si);
  si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  si.StartupInfo.hStdInput = in_read;  // null: it gets no standard input
  si.StartupInfo.hStdOutput = out_write;
  si.StartupInfo.hStdError = out_write;
  if (have_attrs) si.lpAttributeList = attrs;
  const std::wstring wide_cwd = widen(options.cwd);
  PROCESS_INFORMATION pi{};
  BOOL ok = FALSE;
  {
    std::lock_guard lock(cancel.mutex);
    cancelled = cancel.cancelled;
    if (!cancelled) {
      ok = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
                          CREATE_NO_WINDOW | (have_attrs ? EXTENDED_STARTUPINFO_PRESENT : 0), nullptr,
                          options.cwd.empty() ? nullptr : wide_cwd.c_str(), &si.StartupInfo, &pi);
      if (ok) cancel.process = pi.hProcess;
    }
  }
  if (have_attrs) DeleteProcThreadAttributeList(attrs);
  if (in_read) CloseHandle(in_read);
  CloseHandle(out_write);
  if (!ok) {
    CloseHandle(out_read);
    if (!cancelled) result.output = "cannot start " + args[0];
    return result;
  }
  char buf[4096];
  DWORD n = 0;
  while (ReadFile(out_read, buf, sizeof(buf), &n, nullptr) && n > 0) result.output.append(buf, n);
  CloseHandle(out_read);
  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD code = 0;
  GetExitCodeProcess(pi.hProcess, &code);
  {
    std::lock_guard lock(cancel.mutex);
    cancel.process = nullptr;
    result.exit_code = cancel.cancelled ? -1 : static_cast<int>(code);
  }
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
#else
  // The pipes are made close-on-exec, and everything from making them to the
  // spawn that dup2s them into place happens under a lock: a program started
  // at the same moment from another thread never inherits this one's pipes
  // (see the Windows case).
  static std::mutex spawn_mutex;
  std::unique_lock spawn_lock(spawn_mutex);
  int in[2] = {-1, -1}, out[2];
  if (options.input) {
    if (pipe(in) != 0) return result;
    fcntl(in[0], F_SETFD, FD_CLOEXEC);
    fcntl(in[1], F_SETFD, FD_CLOEXEC);
    // Written before the program starts, while this process still has the
    // read end open: a program that exits early can't raise SIGPIPE here.
    std::size_t done = 0;
    while (done < options.input->size()) {
      const ssize_t n = write(in[1], options.input->data() + done, options.input->size() - done);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      done += static_cast<std::size_t>(n);
    }
    close(in[1]);
  }
  if (pipe(out) != 0) {
    if (in[0] >= 0) close(in[0]);
    return result;
  }
  fcntl(out[0], F_SETFD, FD_CLOEXEC);
  fcntl(out[1], F_SETFD, FD_CLOEXEC);
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  if (in[0] >= 0) {
    posix_spawn_file_actions_adddup2(&actions, in[0], 0);
  } else {
    posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
  }
  posix_spawn_file_actions_adddup2(&actions, out[1], 1);
  posix_spawn_file_actions_adddup2(&actions, out[1], 2);
  // macOS 26 deprecates the _np name for POSIX 2024's addchdir, but the
  // packages run on macOS 13 and later, which have only the _np one.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#endif
  if (!options.cwd.empty()) posix_spawn_file_actions_addchdir_np(&actions, options.cwd.c_str());
#if defined(__clang__)
#pragma clang diagnostic pop
#endif
  std::vector<char*> argv;
  for (const std::string& a : args) argv.push_back(const_cast<char*>(a.c_str()));
  argv.push_back(nullptr);
  pid_t pid = 0;
  int err = -1;
  {
    std::lock_guard lock(cancel.mutex);
    cancelled = cancel.cancelled;
    if (!cancelled) {
      err = posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), environ);
      if (err == 0) cancel.pid = pid;
    }
  }
  posix_spawn_file_actions_destroy(&actions);
  if (in[0] >= 0) close(in[0]);
  close(out[1]);
  spawn_lock.unlock();
  if (err != 0) {
    close(out[0]);
    if (!cancelled) result.output = "cannot start " + args[0];
    return result;
  }
  char buf[4096];
  ssize_t n;
  while ((n = read(out[0], buf, sizeof(buf))) != 0) {
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    result.output.append(buf, static_cast<std::size_t>(n));
  }
  close(out[0]);
  int status = 0;
  pid_t waited;
  while ((waited = waitpid(pid, &status, 0)) < 0 && errno == EINTR) {
  }
  {
    std::lock_guard lock(cancel.mutex);
    cancel.pid = 0;
    result.exit_code = cancel.cancelled || waited != pid || !WIFEXITED(status) ? -1 : WEXITSTATUS(status);
  }
#endif
  return result;
}

std::string system_tool(const char* name) {
#ifdef _WIN32
  const char* root = std::getenv("SystemRoot");
  return std::string(root ? root : "C:\\Windows") + "\\System32\\" + name + ".exe";
#else
  return name;
#endif
}

}  // namespace os
