// SPDX-License-Identifier: GPL-3.0-or-later
//
// CHD images for the tests: uncompressed, as chdman writes with `-c none`,
// so the tests need no chdman and no codecs.
#pragma once

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <vector>

#include "gekko/types.h"

namespace opengp_test {

namespace chd_detail {
inline void put_be32(std::vector<gekko::u8>& v, std::size_t at, gekko::u32 x) {
  for (int i = 0; i < 4; ++i) v[at + i] = static_cast<gekko::u8>(x >> (24 - 8 * i));
}
inline void put_be64(std::vector<gekko::u8>& v, std::size_t at, gekko::u64 x) {
  put_be32(v, at, static_cast<gekko::u32>(x >> 32));
  put_be32(v, at + 4, static_cast<gekko::u32>(x));
}
}  // namespace chd_detail

inline bool write_file(const std::filesystem::path& path, const std::vector<gekko::u8>& data) {
  std::FILE* f = std::fopen(path.string().c_str(), "wb");
  if (!f) return false;
  const bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size();
  return std::fclose(f) == 0 && ok;
}

// A CHD (version 5) of `image`: the 124-byte header, a metadata entry, the
// map (each hunk's place in the file, in hunks; 0 for a hunk of zeros) and
// the hunks. Tags: "DVD " for a DVD's, "CHT2" for a CD's track.
inline std::vector<gekko::u8> make_chd(const std::vector<gekko::u8>& image, gekko::u32 hunk_bytes, const char* tag,
                                       bool parent = false) {
  using chd_detail::put_be32;
  using chd_detail::put_be64;
  const gekko::u64 hunks = (image.size() + hunk_bytes - 1) / hunk_bytes;
  const std::size_t meta = 124, map = meta + 16 + 1;
  std::size_t data = (map + hunks * 4 + hunk_bytes - 1) / hunk_bytes * hunk_bytes;
  std::vector<gekko::u8> chd(data, 0);
  const char magic[] = "MComprHD";
  std::copy(magic, magic + 8, chd.begin());
  put_be32(chd, 8, 124);
  put_be32(chd, 12, 5);
  put_be64(chd, 32, image.size());
  put_be64(chd, 40, map);
  put_be64(chd, 48, meta);
  put_be32(chd, 56, hunk_bytes);
  put_be32(chd, 60, 2048);
  if (parent) chd[104] = 1;  // a parent's SHA-1
  put_be32(chd, meta, static_cast<gekko::u32>(tag[0]) << 24 | static_cast<gekko::u32>(tag[1]) << 16 |
                          static_cast<gekko::u32>(tag[2]) << 8 | static_cast<gekko::u32>(tag[3]));
  put_be32(chd, meta + 4, 1);  // its length (no flags)
  for (gekko::u64 h = 0; h < hunks; ++h) {
    const auto first = image.begin() + static_cast<std::ptrdiff_t>(h * hunk_bytes);
    const auto last = image.begin() + static_cast<std::ptrdiff_t>(std::min<gekko::u64>(image.size(), (h + 1) * hunk_bytes));
    if (std::all_of(first, last, [](gekko::u8 b) { return b == 0; })) continue;  // left as 0: zeros
    put_be32(chd, map + h * 4, static_cast<gekko::u32>(chd.size() / hunk_bytes));
    chd.insert(chd.end(), first, last);
    chd.resize((chd.size() + hunk_bytes - 1) / hunk_bytes * hunk_bytes, 0);
  }
  return chd;
}

}  // namespace opengp_test
