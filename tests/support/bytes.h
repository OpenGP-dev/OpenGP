// SPDX-License-Identifier: GPL-3.0-or-later
//
// Big-endian values in the images the tests build.
#pragma once

#include <cstddef>
#include <vector>

#include "gekko/types.h"

namespace opengp_test {

inline void put_be32(std::vector<gekko::u8>& v, std::size_t at, gekko::u32 x) {
  for (int i = 0; i < 4; ++i) v[at + i] = static_cast<gekko::u8>(x >> (24 - 8 * i));
}

inline void put_be64(std::vector<gekko::u8>& v, std::size_t at, gekko::u64 x) {
  put_be32(v, at, static_cast<gekko::u32>(x >> 32));
  put_be32(v, at + 4, static_cast<gekko::u32>(x));
}

}  // namespace opengp_test
