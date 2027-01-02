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

  static constexpr std::size_t kDefaultCached = 256;

  // Opens the CHD at `path` (UTF-8). False, with why for the player, if it
  // can't be read or isn't a disc OpenGP can read. `cache_hunks` sets the
  // desired LRU hunk cache size (capped by a memory budget; 0 disables the
  // cache for streaming preload workers that call read_hunk() directly).
  bool open(const std::string& path, std::string* error, std::size_t cache_hunks = kDefaultCached);

  u64 size() const { return size_; }  // the disc's, in bytes
  u32 hunk_bytes() const { return hunk_bytes_; }
  std::size_t cache_capacity() const { return capacity_; }

  // Configures libchdr's compressed read-ahead window (0 disables it). Useful
  // for sequential preload workers to coalesce per-hunk seeks and reads.
  void set_readahead_budget(std::size_t bytes);

  // Decompresses a single hunk directly into `dst` (which must hold
  // `hunk_bytes()` bytes and be at least 2-byte aligned), bypassing the LRU
  // cache. Not thread-safe: one reader per thread.
  bool read_hunk(u32 hunk, void* dst);

  // Reads `size` bytes of the disc at `offset`, which must lie within it.
  // False if a hunk can't be read or decompressed (a damaged file): those
  // bytes read as zero. Not thread-safe: one reader per thread.
  bool read(u64 offset, void* dst, u64 size);

 private:
  struct CacheSlot {
    u32 hunk = ~0u;
    u16 prev = kNoSlot;
    u16 next = kNoSlot;
  };
  static constexpr u16 kNoSlot = 0xFFFFu;

  bool load_hunk(u32 hunk);
  void move_to_front(u16 slot);
  void push_front(u16 slot);
  u16 hash_find(u32 hunk) const;
  void hash_insert(u32 hunk, u16 slot);
  void hash_erase(u32 hunk);

  std::FILE* file_ = nullptr;
  _chd_file* chd_ = nullptr;
  u64 size_ = 0;
  u32 hunk_bytes_ = 0;

  // O(1) LRU cache of decompressed hunks: intrusive doubly-linked list over
  // `slots_` paired with a power-of-two open-addressed hash table.
  std::size_t capacity_ = 0;
  std::vector<u8> cache_;
  std::vector<CacheSlot> slots_;
  std::vector<u16> hash_table_;
  std::size_t hash_mask_ = 0;
  u16 head_ = kNoSlot;
  u16 tail_ = kNoSlot;
  u16 used_ = 0;
  const u8* hunk_ = nullptr;  // the one load_hunk() found or loaded
};

}  // namespace disc
