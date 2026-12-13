// SPDX-License-Identifier: GPL-3.0-or-later
//
// IPv4 addresses as the media board's network and the link pass them around:
// in host byte order (192.168.29.104 is 0xC0A81D68).
#pragma once

#include <compare>
#include <cstddef>
#include <cstdio>
#include <string>
#include <string_view>

#include "gekko/types.h"

namespace triforce {

using namespace gekko;

// An address and port.
struct Endpoint {
  u32 ip = 0;
  u16 port = 0;
  auto operator<=>(const Endpoint&) const = default;
};

// One of this computer's networks: an interface's address and netmask.
struct Subnet {
  u32 ip = 0;
  u32 mask = 0;
};

// "a.b.c.d"; false if `text` is not one.
inline bool parse_ipv4(std::string_view text, u32* ip) {
  u32 value = 0;
  int parts = 0;
  std::size_t i = 0;
  while (parts < 4) {
    u32 part = 0;
    std::size_t digits = 0;
    while (i < text.size() && text[i] >= '0' && text[i] <= '9' && digits < 3) part = part * 10 + (text[i++] - '0'), ++digits;
    if (digits == 0 || part > 255) return false;
    value = (value << 8) | part;
    if (++parts < 4) {
      if (i >= text.size() || text[i] != '.') return false;
      ++i;
    }
  }
  if (i != text.size()) return false;
  *ip = value;
  return true;
}

inline std::string ipv4_string(u32 ip) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u", ip >> 24, (ip >> 16) & 0xFF, (ip >> 8) & 0xFF, ip & 0xFF);
  return buf;
}

}  // namespace triforce
