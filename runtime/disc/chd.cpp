// SPDX-License-Identifier: GPL-3.0-or-later

#include "disc/chd.h"

#include <libchdr/chd.h>

#include <algorithm>
#include <cstring>

#include "os/utf8.h"

namespace disc {

namespace {

constexpr char kMagic[8] = {'M', 'C', 'o', 'm', 'p', 'r', 'H', 'D'};
constexpr u32 kNoHunk = ~0u;
// A hunk no bigger than this: chdman's are 4 KiB for a DVD (the most it
// allows is 1 MiB), and each cached one takes this much memory.
constexpr u32 kMaxHunkBytes = 1u << 20;
// Memory ceiling for a single reader's decompressed hunk cache: 256 x 4 KiB is
// 1 MiB; for larger hunks (e.g. 64 KiB..1 MiB) the slot count scales down to
// stay within 16 MiB (minimum 16 slots when caching is enabled).
constexpr std::size_t kMaxCacheBytes = 16u << 20;

u32 hash_hunk(u32 x) {
  x ^= x >> 16;
  x *= 0x85EBCA6Bu;
  x ^= x >> 13;
  return x;
}

bool has_metadata(chd_file* chd, u32 tag) {
  u8 data[4];
  u32 length = 0;
  return chd_get_metadata(chd, tag, 0, data, sizeof data, &length, nullptr, nullptr) == CHDERR_NONE;
}

}  // namespace

bool is_chd(const u8* start, std::size_t size) {
  return size >= sizeof kMagic && std::memcmp(start, kMagic, sizeof kMagic) == 0;
}

ChdReader::~ChdReader() {
  if (chd_) chd_close(chd_);
  if (file_) std::fclose(file_);
}

bool ChdReader::open(const std::string& path, std::string* error, std::size_t cache_hunks) {
  if (chd_) chd_close(chd_);
  if (file_) std::fclose(file_);
  chd_ = nullptr;
  file_ = nullptr;
  size_ = 0;
  hunk_bytes_ = 0;
  capacity_ = 0;
  cache_.clear();
  slots_.clear();
  hash_table_.clear();
  hash_mask_ = 0;
  head_ = kNoSlot;
  tail_ = kNoSlot;
  used_ = 0;
  hunk_ = nullptr;

  auto fail = [&](const std::string& why) {
    if (error) *error = why;
    if (chd_) chd_close(chd_);
    if (file_) std::fclose(file_);
    chd_ = nullptr;
    file_ = nullptr;
    return false;
  };
  file_ = os::fopen_utf8(path, "rb");
  if (!file_) return fail("cannot open");
  // chd_open_file() never closes the file: ours to close.
  const chd_error err = chd_open_file(file_, CHD_OPEN_READ, nullptr, &chd_);
  if (err != CHDERR_NONE) {
    chd_ = nullptr;
    if (err == CHDERR_REQUIRES_PARENT)
      return fail("a CHD that needs its parent CHD; make a whole one from the .iso with chdman createdvd");
    if (err == CHDERR_UNSUPPORTED_VERSION || err == CHDERR_UNSUPPORTED_FORMAT)
      return fail("a CHD of a version or compression OpenGP can't read (" + std::string(chd_error_string(err)) +
                  "); make one from the .iso with chdman createdvd");
    return fail("a damaged CHD (" + std::string(chd_error_string(err)) + ")");
  }
  // A CD's or GD-ROM's sectors are 2352 bytes with their subcode, in tracks:
  // not the plain image a DVD's CHD holds.
  if (has_metadata(chd_, CDROM_TRACK_METADATA2_TAG) || has_metadata(chd_, CDROM_TRACK_METADATA_TAG) ||
      has_metadata(chd_, GDROM_TRACK_METADATA_TAG) || has_metadata(chd_, GDROM_OLD_METADATA_TAG))
    return fail("a CD's CHD (made with chdman createcd); OpenGP reads CHDs made from a GameCube or Triforce .iso "
                "with chdman createdvd");
  const chd_header* header = chd_get_header(chd_);
  if (!header || header->hunkbytes == 0 || header->hunkbytes > kMaxHunkBytes || header->logicalbytes == 0 ||
      header->logicalbytes > u64{header->totalhunks} * header->hunkbytes)
    return fail("a damaged CHD (its header)");
  size_ = header->logicalbytes;
  hunk_bytes_ = header->hunkbytes;

  if (cache_hunks > 0) {
    const std::size_t budget_slots = std::max<std::size_t>(16, kMaxCacheBytes / hunk_bytes_);
    capacity_ = std::min<std::size_t>({cache_hunks, budget_slots, std::size_t{kNoSlot - 1}});
    std::size_t table_size = 1;
    while (table_size < capacity_ * 2) table_size <<= 1;
    cache_.assign(capacity_ * std::size_t{hunk_bytes_}, 0);
    slots_.assign(capacity_, CacheSlot{});
    hash_table_.assign(table_size, kNoSlot);
    hash_mask_ = table_size - 1;
  }
  return true;
}

void ChdReader::set_readahead_budget(std::size_t bytes) {
  if (chd_) chd_set_cache_budget(chd_, bytes);
}

bool ChdReader::read_hunk(u32 hunk, void* dst) {
  return chd_ != nullptr && chd_read(chd_, hunk, dst) == CHDERR_NONE;
}

void ChdReader::move_to_front(u16 slot) {
  if (slot == head_) return;
  const u16 p = slots_[slot].prev;
  const u16 n = slots_[slot].next;
  if (p != kNoSlot) slots_[p].next = n;
  if (n != kNoSlot)
    slots_[n].prev = p;
  else
    tail_ = p;
  slots_[slot].prev = kNoSlot;
  slots_[slot].next = head_;
  if (head_ != kNoSlot)
    slots_[head_].prev = slot;
  else
    tail_ = slot;
  head_ = slot;
}

void ChdReader::push_front(u16 slot) {
  slots_[slot].prev = kNoSlot;
  slots_[slot].next = head_;
  if (head_ != kNoSlot)
    slots_[head_].prev = slot;
  else
    tail_ = slot;
  head_ = slot;
}

u16 ChdReader::hash_find(u32 hunk) const {
  std::size_t i = hash_hunk(hunk) & hash_mask_;
  while (hash_table_[i] != kNoSlot) {
    const u16 slot = hash_table_[i];
    if (slots_[slot].hunk == hunk) return slot;
    i = (i + 1) & hash_mask_;
  }
  return kNoSlot;
}

void ChdReader::hash_insert(u32 hunk, u16 slot) {
  std::size_t i = hash_hunk(hunk) & hash_mask_;
  while (hash_table_[i] != kNoSlot) i = (i + 1) & hash_mask_;
  hash_table_[i] = slot;
}

void ChdReader::hash_erase(u32 hunk) {
  std::size_t i = hash_hunk(hunk) & hash_mask_;
  while (hash_table_[i] != kNoSlot) {
    if (slots_[hash_table_[i]].hunk == hunk) {
      // Backward-shift deletion keeps probe chains contiguous with no tombstones.
      std::size_t hole = i;
      std::size_t j = (hole + 1) & hash_mask_;
      while (hash_table_[j] != kNoSlot) {
        const std::size_t home = hash_hunk(slots_[hash_table_[j]].hunk) & hash_mask_;
        if (((hole - home) & hash_mask_) < ((j - home) & hash_mask_)) {
          hash_table_[hole] = hash_table_[j];
          hole = j;
        }
        j = (j + 1) & hash_mask_;
      }
      hash_table_[hole] = kNoSlot;
      return;
    }
    i = (i + 1) & hash_mask_;
  }
}

bool ChdReader::load_hunk(u32 hunk) {
  if (capacity_ == 0) return false;
  // Fast path: repeated reads within the most recently used hunk.
  if (head_ != kNoSlot && slots_[head_].hunk == hunk) {
    hunk_ = cache_.data() + std::size_t{head_} * hunk_bytes_;
    return true;
  }
  const u16 hit = hash_find(hunk);
  if (hit != kNoSlot) {
    move_to_front(hit);
    hunk_ = cache_.data() + std::size_t{hit} * hunk_bytes_;
    return true;
  }

  const bool fresh = used_ < capacity_;
  const u16 slot = fresh ? used_ : tail_;
  if (!fresh && slots_[slot].hunk != kNoHunk) {
    hash_erase(slots_[slot].hunk);
    slots_[slot].hunk = kNoHunk;
  }
  u8* dst = cache_.data() + std::size_t{slot} * hunk_bytes_;
  if (chd_read(chd_, hunk, dst) != CHDERR_NONE) {
    // On failure, a fresh slot stays unused and an evicted slot remains at tail_
    // with kNoHunk so it is immediately reused on the next miss.
    return false;
  }
  if (fresh) {
    ++used_;
    slots_[slot].hunk = hunk;
    hash_insert(hunk, slot);
    push_front(slot);
  } else {
    slots_[slot].hunk = hunk;
    hash_insert(hunk, slot);
    move_to_front(slot);
  }
  hunk_ = dst;
  return true;
}

bool ChdReader::read(u64 offset, void* dst, u64 size) {
  u8* out = static_cast<u8*>(dst);
  if (!chd_ || offset > size_ || size > size_ - offset) {
    if (size > 0) std::memset(out, 0, size);
    return false;
  }
  bool ok = true;
  std::vector<u8> uncached;
  while (size > 0) {
    const u32 hunk = static_cast<u32>(offset / hunk_bytes_);
    const u32 at = static_cast<u32>(offset % hunk_bytes_);
    const u64 n = std::min<u64>(size, hunk_bytes_ - at);
    if (capacity_ > 0) {
      if (load_hunk(hunk)) {
        std::memcpy(out, hunk_ + at, n);
      } else {
        std::memset(out, 0, n);
        ok = false;
      }
    } else {
      if (uncached.size() < hunk_bytes_) uncached.resize(hunk_bytes_);
      if (read_hunk(hunk, uncached.data())) {
        std::memcpy(out, uncached.data() + at, n);
      } else {
        std::memset(out, 0, n);
        ok = false;
      }
    }
    out += n;
    offset += n;
    size -= n;
  }
  return ok;
}

}  // namespace disc
