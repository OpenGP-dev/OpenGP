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

bool ChdReader::open(const std::string& path, std::string* error) {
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
  cache_.assign(std::size_t{hunk_bytes_} * kCached, 0);
  std::fill(std::begin(cached_), std::end(cached_), kNoHunk);
  return true;
}

bool ChdReader::load_hunk(u32 hunk) {
  for (std::size_t i = 0; i < kCached; ++i) {
    if (cached_[i] == hunk) {
      hunk_ = cache_.data() + i * hunk_bytes_;
      return true;
    }
  }
  const std::size_t slot = next_;
  next_ = (next_ + 1) % kCached;
  u8* dst = cache_.data() + slot * hunk_bytes_;
  if (chd_read(chd_, hunk, dst) != CHDERR_NONE) {
    cached_[slot] = kNoHunk;
    return false;
  }
  cached_[slot] = hunk;
  hunk_ = dst;
  return true;
}

bool ChdReader::read(u64 offset, void* dst, u64 size) {
  u8* out = static_cast<u8*>(dst);
  if (!chd_ || offset > size_ || size > size_ - offset) {
    std::memset(out, 0, size);
    return false;
  }
  bool ok = true;
  while (size > 0) {
    const u32 hunk = static_cast<u32>(offset / hunk_bytes_);
    const u32 at = static_cast<u32>(offset % hunk_bytes_);
    const u64 n = std::min<u64>(size, hunk_bytes_ - at);
    if (load_hunk(hunk)) {
      std::memcpy(out, hunk_ + at, n);
    } else {
      std::memset(out, 0, n);
      ok = false;
    }
    out += n;
    offset += n;
    size -= n;
  }
  return ok;
}

}  // namespace disc
