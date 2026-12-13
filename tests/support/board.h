// SPDX-License-Identifier: GPL-3.0-or-later
//
// A media board for the network's tests: its memory, one buffer at 0x1000,
// and its network, driven by board commands as the games drive it.
#pragma once

#include <cstring>
#include <initializer_list>
#include <span>
#include <vector>

#include "triforce/network.h"

namespace opengp_test {

using namespace gekko;

// What a failed socket command returns.
constexpr u32 kNetError = 0xFFFFFFFF;

struct Board {
  std::vector<u8> memory = std::vector<u8>(0x10000);
  triforce::Network net{[this](u32 a) {
    return a >= 0x1000 && a < 0x1000 + memory.size() ? std::span<u8>(memory).subspan(a - 0x1000) : std::span<u8>();
  }};

  u8* at(u32 a) { return &memory[a - 0x1000]; }
  u32 run(u16 command, std::initializer_list<u32> params) {
    const std::vector<u32> p(params);
    return net.execute(command, p);
  }
  // A socket address as the board's VxWorks has it.
  void put_address(u32 a, u32 ip, u16 port) {
    u8* p = at(a);
    std::memset(p, 0, 16);
    p[0] = 16, p[1] = 2, p[2] = static_cast<u8>(port >> 8), p[3] = static_cast<u8>(port);
    p[4] = static_cast<u8>(ip >> 24), p[5] = static_cast<u8>(ip >> 16), p[6] = static_cast<u8>(ip >> 8), p[7] = static_cast<u8>(ip);
  }
  // Whether `fd` is readable: select with no wait. Uses the memory at 0x1100
  // and 0x1200.
  bool readable(u32 fd) {
    std::memset(at(0x1100), 0, 32);
    at(0x1100)[fd / 8] = static_cast<u8>(1 << (fd % 8));
    std::memset(at(0x1200), 0, 8);
    return run(triforce::NET_SELECT, {64, 0x1100, 0, 0, 0x1200}) == 1;
  }
};

}  // namespace opengp_test
