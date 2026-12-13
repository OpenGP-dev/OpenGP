// SPDX-License-Identifier: GPL-3.0-or-later
//
// Disc images for the tests: only as much of a disc as a test reads.
#pragma once

#include <algorithm>
#include <cstddef>
#include <string_view>
#include <vector>

#include "bytes.h"
#include "disc/disc.h"

namespace opengp_test {

// An image of `size` bytes whose header names the game `id` (six
// characters), on a GameCube or Triforce disc.
inline std::vector<gekko::u8> disc_image(std::string_view id, std::size_t size) {
  std::vector<gekko::u8> image(size, 0);
  std::copy(id.begin(), id.end(), image.begin());
  put_be32(image, 0x1C, disc::GC_MAGIC);
  return image;
}

// Gives the image a main.dol at 0x2000, with one text section of
// `text_size` bytes that starts with `text`.
inline void add_dol(std::vector<gekko::u8>& image, std::size_t text_size, std::string_view text = {}) {
  put_be32(image, 0x420, 0x2000);
  put_be32(image, 0x2000 + 0x00, 0x100);  // text 0: where it is in the DOL
  put_be32(image, 0x2000 + 0x90, static_cast<gekko::u32>(text_size));
  std::copy(text.begin(), text.end(), image.begin() + 0x2100);
}

}  // namespace opengp_test
