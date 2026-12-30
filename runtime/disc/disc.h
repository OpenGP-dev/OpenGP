// SPDX-License-Identifier: GPL-3.0-or-later
//
// Read access to a GameCube-format disc image (.iso / .gcm, or a CHD made
// from one with chdman createdvd: see chd.h). Triforce games ship as such
// images; the media board serves reads from them.
#pragma once

#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "gekko/types.h"

namespace disc {

using namespace gekko;

inline constexpr u32 GC_MAGIC = 0xC2339F3D;  // at offset 0x1C of the disc header

class ChdReader;

class Image {
 public:
  Image();
  ~Image();
  Image(const Image&) = delete;
  Image& operator=(const Image&) = delete;

  // Opens an image (`path` in UTF-8), a plain one or a CHD, and checks the
  // GameCube magic word.
  bool open(const std::string& path, std::string* error);
  bool is_open() const { return file_ != nullptr || chd_ != nullptr; }
  bool is_chd() const { return chd_ != nullptr; }

  // Reads `size` bytes at `offset`. Thread-safe. Bytes past the end of the
  // image read as zero (and the call returns false).
  bool read(u64 offset, void* dst, u64 size) const;
  u32 read_u32(u64 offset) const;  // big-endian

  // Makes the whole image fast to read, as a Triforce media board holds it in
  // its DIMM memory. Plain images are read-only memory-mapped (zero private
  // dirty heap RAM, with background page-cache warming and an automatic fread
  // fallback); CHDs are decompressed into memory across worker threads. Reads
  // of the part loaded so far come from memory, the rest from the file.
  void preload();
  u64 preloaded() const { return loaded_.load(std::memory_order_acquire); }  // bytes in memory so far
  bool is_mapped() const { return mapped_.load(std::memory_order_acquire) != nullptr; }

  // The executable (sys/main.dol): its offset is in the disc header, and its
  // size follows from its section table.
  bool read_dol(std::vector<u8>* out) const;

  // A file on the disc, by its path in the disc's file system ("mnTitle.tpl",
  // "sub/name.dat"; case-sensitive). Returns false if there is no such file.
  bool find_file(const std::string& path, u64* offset, u32* size) const;
  bool read_file(const std::string& path, std::vector<u8>* out) const;

  // Treats the image as having this game ID: reads of the header's first six
  // bytes return it. For images whose header has a placeholder ID (some
  // converted dumps say "RELSAB") around the right executable.
  void set_game_id(const std::string& id);

  u64 size() const { return size_; }  // the disc's (a CHD's, uncompressed)
  const std::string& game_id() const { return game_id_; }  // e.g. "GGPE02"
  const std::string& path() const { return path_; }

 private:
  bool map_file();
  void unmap_file();
  void preload_chd();
  void preload_iso_fallback();

  std::FILE* file_ = nullptr;          // a plain image
  std::unique_ptr<ChdReader> chd_;     // or a CHD
  u64 size_ = 0;
  std::string game_id_;
  bool id_override_ = false;
  std::string path_;
  mutable std::mutex mutex_;

  std::atomic<const u8*> mapped_{nullptr};  // read-only memory map for a plain image
#ifdef _WIN32
  void* map_handle_ = nullptr;
#endif
  std::unique_ptr<u8[]> memory_;            // decompressed CHD, or fallback plain-image buffer
  std::atomic<u64> loaded_{0};              // contiguous bytes ready in memory from offset 0
  std::atomic<bool> preload_started_{false};
  std::atomic<bool> stop_{false};           // asks the preload thread(s) to stop
  std::thread preload_thread_;
};

// The SHA-1 of the image's main.dol, in hex ("" if it cannot be read).
std::string dol_sha1(const Image& img);

}  // namespace disc
