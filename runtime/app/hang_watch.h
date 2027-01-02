// SPDX-License-Identifier: GPL-3.0-or-later
//
// Hang reports. When the game stops finishing frames while it is not paused,
// OpenGP writes where its threads are (user/hang-report.txt, and the
// console), so that a hang that happens now and then can still be found.
#pragma once

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

#include "gekko/types.h"

namespace opengp {
class Machine;
}

namespace app {

// Function names by address (the game's symbol file), kept in a flat sorted
// table + single string arena so crash/hang reports can search without
// touching a fragmented tree or performing file I/O.
struct FunctionNames {
  struct Entry {
    gekko::u32 addr = 0;
    gekko::u32 name_offset = 0;  // NUL-terminated offset in `strings`
  };
  std::vector<Entry> entries;  // sorted by `addr`, unique
  std::string strings;

  const char* find(gekko::u32 addr) const {
    const auto it = std::lower_bound(entries.begin(), entries.end(), addr,
                                     [](const Entry& e, gekko::u32 a) { return e.addr < a; });
    if (it != entries.end() && it->addr == addr) return strings.c_str() + it->name_offset;
    return nullptr;
  }

  // Largest entry with `entry.addr <= addr`, or nullptr if none.
  const Entry* containing(gekko::u32 addr) const {
    const auto it = std::upper_bound(entries.begin(), entries.end(), addr,
                                     [](gekko::u32 a, const Entry& e) { return a < e.addr; });
    if (it == entries.begin()) return nullptr;
    return &*std::prev(it);
  }
};

// What the guest threads are doing: the registers of the one holding the CPU,
// and each OSThread's state and call stack (the return addresses on its
// stack's back chain).
std::string describe_threads(opengp::Machine& machine, const FunctionNames& names);

// Starts a thread that writes a hang report to `path` once the game has not
// finished a frame for `seconds` while running (30 before its first frame),
// and again after it recovers and hangs again: the first report of a run
// replaces the file, later ones are added to it. Each starts with `header`
// (what is running) and the time. `machine` and `names` must outlive it.
void start_hang_watch(opengp::Machine& machine, const FunctionNames& names, std::filesystem::path path,
                      std::string header, int seconds = 10);

}  // namespace app
