// SPDX-License-Identifier: GPL-3.0-or-later

#include "process.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>

namespace installer {

bool run_parallel(const std::vector<std::vector<std::string>>& commands, unsigned jobs,
                  const std::function<bool(std::size_t, const os::ProcessResult&)>& done) {
  std::atomic<std::size_t> next{0};
  std::atomic<bool> stop{false}, ok{true};
  std::mutex mutex;
  auto worker = [&] {
    for (;;) {
      if (stop) return;
      const std::size_t i = next++;
      if (i >= commands.size()) return;
      const os::ProcessResult r = os::run_process(commands[i]);
      std::lock_guard lock(mutex);
      if (r.exit_code != 0) ok = false;
      if (!done(i, r)) stop = true;
    }
  };
  std::vector<std::thread> threads;
  for (unsigned t = 0; t < std::max(1u, jobs); ++t) threads.emplace_back(worker);
  for (std::thread& t : threads) t.join();
  return ok && !stop && next >= commands.size();
}

}  // namespace installer
