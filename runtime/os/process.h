// SPDX-License-Identifier: GPL-3.0-or-later
//
// Running another program and collecting what it prints: the installer's
// compiler, linker, curl and tar, and the online services' curl.
#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace os {

struct ProcessOptions;

struct ProcessResult {
  int exit_code = -1;  // -1 if it could not be started, or was cancelled
  std::string output;  // stdout and stderr together
};

// Stops a program started with it (from any thread): the program is ended,
// and run_process returns at once. Once cancelled, later programs given it
// don't start.
class ProcessCancel {
 public:
  ProcessCancel();
  ~ProcessCancel();
  ProcessCancel(const ProcessCancel&) = delete;
  ProcessCancel& operator=(const ProcessCancel&) = delete;
  void cancel();
  bool cancelled() const;

 private:
  friend ProcessResult run_process(const std::vector<std::string>& args, const ProcessOptions& options);
  struct State;
  std::unique_ptr<State> state_;
};

// The most a program can be given on its standard input: it is written before
// the program starts, so it must fit in a pipe's buffer (16 KiB at least
// everywhere).
inline constexpr std::size_t kMaxProcessInput = 16 * 1024;

struct ProcessOptions {
  std::string cwd;                     // the folder to run in (UTF-8); "" for this process's
  const std::string* input = nullptr;  // its standard input (at most kMaxProcessInput bytes); none if null
  ProcessCancel* cancel = nullptr;
};

// Runs `args[0]` (a path, or a name looked up on PATH) with the rest as its
// arguments (UTF-8), and waits for it. It inherits nothing of this process's
// but the input and output given here.
ProcessResult run_process(const std::vector<std::string>& args, const ProcessOptions& options = {});

// A program that comes with the system (curl, tar). On Windows 10 and later
// that is the copy in System32, not one that happens to be first on the PATH
// (its tar is bsdtar, which reads zip files); elsewhere the name, for the PATH.
std::string system_tool(const char* name);

}  // namespace os
