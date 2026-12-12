// SPDX-License-Identifier: GPL-3.0-or-later
//
// Disc images in MAME's CHD format (compressed hunks of data), read with
// libchdr. A CHD made from a GameCube or Triforce image with
// `chdman createdvd` holds the image's bytes in hunks (4 KiB by default),
// each compressed on its own (LZMA, Deflate, Huffman, FLAC or Zstandard), so
// any part of the disc can be read without the rest.
//
// CHDs of CDs and GD-ROMs (`chdman createcd`, and the arcade sets MAME uses)
// lay their sectors out differently and are refused, as are CHDs that need a
// parent CHD.
#pragma once

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "gekko/types.h"

struct _chd_file;

namespace disc {

using namespace gekko;

// Whether a file that starts with these bytes is a CHD ("MComprHD").
bool is_chd(const u8* start, std::size_t size);

class ChdReader {
 public:
  ChdReader() = default;
  ~ChdReader();
  ChdReader(const ChdReader&) = delete;
  ChdReader& operator=(const ChdReader&) = delete;

  // Opens the CHD at `path` (UTF-8). False, with why for the player, if it
  // can't be read or isn't a disc OpenGP can read.
  bool open(const std::string& path, std::string* error);

  u64 size() const { return size_; }  // the disc's, in bytes
  u32 hunk_bytes() const { return hunk_bytes_; }

  // Reads `size` bytes of the disc at `offset`, which must lie within it.
  // False if a hunk can't be read or decompressed (a damaged file): those
  // bytes read as zero. Not thread-safe: one reader per thread.
  bool read(u64 offset, void* dst, u64 size);

 private:
  bool load_hunk(u32 hunk);

  std::FILE* file_ = nullptr;
  _chd_file* chd_ = nullptr;
  u64 size_ = 0;
  u32 hunk_bytes_ = 0;
  // The hunks read last: reads come in small pieces, often several from one
  // hunk, and a hunk takes a moment to decompress.
  static constexpr std::size_t kCached = 16;
  std::vector<u8> cache_;
  u32 cached_[kCached];
  std::size_t next_ = 0;
  const u8* hunk_ = nullptr;  // the one load_hunk() found or loaded
};

}  // namespace disc
