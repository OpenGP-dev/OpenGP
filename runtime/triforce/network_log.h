// SPDX-License-Identifier: GPL-3.0-or-later
//
// The network's log (OPENGP_LOG_NETWORK=1): the socket commands and the
// link, each line with the seconds since the first, to see how long linking
// takes.
#pragma once

#include <chrono>
#include <cstdio>
#include <cstdlib>

namespace triforce {

inline bool network_log_enabled() {
  static const bool enabled = std::getenv("OPENGP_LOG_NETWORK") != nullptr;
  return enabled;
}

inline double network_log_time() {
  static const auto start = std::chrono::steady_clock::now();
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

}  // namespace triforce

#define net_log(...)                                                              \
  do {                                                                            \
    if (triforce::network_log_enabled()) {                                        \
      std::fprintf(stderr, "[network] %8.3f ", triforce::network_log_time());     \
      std::fprintf(stderr, __VA_ARGS__);                                          \
      std::fputc('\n', stderr);                                                   \
    }                                                                             \
  } while (0)
