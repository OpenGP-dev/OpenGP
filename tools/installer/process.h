// SPDX-License-Identifier: GPL-3.0-or-later
//
// Running the compiler on many files at once (os/process.h runs one program).
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "os/process.h"

namespace installer {

// Runs the commands, up to `jobs` at a time. Calls `done(index, result)` (from
// the calling thread's point of view, one call at a time) as each finishes;
// if it returns false, no further commands are started. Returns true if all
// of them ran and succeeded.
bool run_parallel(const std::vector<std::vector<std::string>>& commands, unsigned jobs,
                  const std::function<bool(std::size_t index, const os::ProcessResult& result)>& done);

}  // namespace installer
