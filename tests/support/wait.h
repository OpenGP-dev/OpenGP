// SPDX-License-Identifier: GPL-3.0-or-later
//
// Waiting for something another thread or another program does.
#pragma once

#include <chrono>
#include <thread>

namespace opengp_test {

// Asks `done` every `step` until it says yes or `timeout` has passed.
// Returns whether it said yes.
template <typename Done>
bool eventually(Done&& done, std::chrono::milliseconds timeout,
                std::chrono::milliseconds step = std::chrono::milliseconds(10)) {
  const auto end = std::chrono::steady_clock::now() + timeout;
  for (;;) {
    if (done()) return true;
    if (std::chrono::steady_clock::now() >= end) return false;
    std::this_thread::sleep_for(step);
  }
}

}  // namespace opengp_test
