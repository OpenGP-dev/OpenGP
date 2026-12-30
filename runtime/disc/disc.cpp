// SPDX-License-Identifier: GPL-3.0-or-later

#include "disc/disc.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <io.h>
#include <windows.h>
#else
#include <sys/mman.h>
#ifdef __APPLE__
#include <pthread.h>
#endif
#endif

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <string_view>

#include "disc/chd.h"
#include "disc/sha1.h"
#include "os/utf8.h"

namespace disc {

namespace {

int seek64(std::FILE* f, u64 offset) {
#ifdef _WIN32
  return _fseeki64(f, static_cast<long long>(offset), SEEK_SET);
#else
  return fseeko(f, static_cast<off_t>(offset), SEEK_SET);
#endif
}

std::FILE* open_utf8(const std::string& path) { return os::fopen_utf8(path, "rb"); }

u64 tell64(std::FILE* f) {
#ifdef _WIN32
  return static_cast<u64>(_ftelli64(f));
#else
  return static_cast<u64>(ftello(f));
#endif
}

}  // namespace

Image::Image() = default;

Image::~Image() {
  stop_.store(true, std::memory_order_release);
  if (preload_thread_.joinable()) preload_thread_.join();
  unmap_file();
  if (file_) std::fclose(file_);
}

bool Image::map_file() {
  if (!file_ || size_ == 0 || size_ > static_cast<u64>(std::numeric_limits<std::size_t>::max())) return false;
#ifdef _WIN32
  const int fd = _fileno(file_);
  if (fd < 0) return false;
  const std::intptr_t os_handle = _get_osfhandle(fd);
  if (os_handle == -1 || os_handle == -2) return false;
  HANDLE mapping = CreateFileMappingW(reinterpret_cast<HANDLE>(os_handle), nullptr, PAGE_READONLY, 0, 0, nullptr);
  if (!mapping) return false;
  void* view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, static_cast<SIZE_T>(size_));
  if (!view) {
    CloseHandle(mapping);
    return false;
  }
  map_handle_ = mapping;
  mapped_.store(static_cast<const u8*>(view), std::memory_order_release);
  return true;
#else
  const int fd = ::fileno(file_);
  if (fd < 0) return false;
  void* view = ::mmap(nullptr, static_cast<std::size_t>(size_), PROT_READ, MAP_PRIVATE, fd, 0);
  if (view == MAP_FAILED) return false;
  mapped_.store(static_cast<const u8*>(view), std::memory_order_release);
  return true;
#endif
}

void Image::unmap_file() {
  const u8* view = mapped_.exchange(nullptr, std::memory_order_acq_rel);
  if (!view) return;
#ifdef _WIN32
  UnmapViewOfFile(view);
  if (map_handle_) {
    CloseHandle(static_cast<HANDLE>(map_handle_));
    map_handle_ = nullptr;
  }
#else
  ::munmap(const_cast<u8*>(view), static_cast<std::size_t>(size_));
#endif
}

void Image::preload_iso_fallback() {
  memory_.reset(new (std::nothrow) u8[size_]);
  if (!memory_) return;  // not enough memory: everything stays on the file
  preload_thread_ = std::thread([this] {
#ifdef _WIN32
    // Low CPU and I/O priority: the game's own reads go first.
    SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
#endif
    std::FILE* f = open_utf8(path_);
    if (!f) return;
    constexpr u64 kChunk = 4 << 20;
    u64 pos = 0;
    while (pos < size_ && !stop_.load(std::memory_order_relaxed)) {
      const u64 n = std::min(kChunk, size_ - pos);
      if (std::fread(memory_.get() + pos, 1, n, f) != n) break;  // the rest stays on the file
      pos += n;
      loaded_.store(pos, std::memory_order_release);
    }
    std::fclose(f);
  });
}

void Image::preload_chd() {
  memory_.reset(new (std::nothrow) u8[size_]);
  if (!memory_) return;  // not enough memory: everything stays on the file
  const u32 hunk_bytes = chd_->hunk_bytes();
  if (hunk_bytes == 0) return;

  preload_thread_ = std::thread([this, hunk_bytes] {
#ifdef _WIN32
    // Low CPU and I/O priority: the game's own reads go first.
    SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
#endif
    // Each worker owns an independent libchdr reader with zero hunk cache
    // (decompressing directly into memory_) and a sequential read-ahead window.
    ChdReader primary;
    if (!primary.open(path_, nullptr, 0) || primary.size() != size_ || primary.hunk_bytes() != hunk_bytes) return;
    const std::size_t readahead = std::max<std::size_t>(256u << 10, hunk_bytes);
    primary.set_readahead_budget(readahead);

    constexpr u64 kTargetChunkBytes = 1u << 20;
    const u64 hunks_per_chunk = std::max<u64>(1, kTargetChunkBytes / hunk_bytes);
    const u64 total_hunks = (size_ + hunk_bytes - 1) / hunk_bytes;
    const u64 num_chunks = (total_hunks + hunks_per_chunk - 1) / hunks_per_chunk;
    const u64 chunk_bytes = hunks_per_chunk * hunk_bytes;

    const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
    const unsigned worker_count = static_cast<unsigned>(std::min<u64>(std::min(hw, 8u), num_chunks));

    std::atomic<u64> next_chunk{0};
    std::atomic<bool> failed{false};
    std::mutex progress_mutex;
    std::vector<u8> chunk_done(static_cast<std::size_t>(num_chunks), 0);
    u64 contiguous_chunk = 0;

    auto run_worker = [&](ChdReader& reader) {
      std::vector<u8> scratch;
      while (!stop_.load(std::memory_order_relaxed) && !failed.load(std::memory_order_relaxed)) {
        const u64 chunk = next_chunk.fetch_add(1, std::memory_order_relaxed);
        if (chunk >= num_chunks) break;
        const u64 first_hunk = chunk * hunks_per_chunk;
        const u64 last_hunk = std::min(first_hunk + hunks_per_chunk, total_hunks);
        bool ok = true;
        for (u64 h = first_hunk; h < last_hunk; ++h) {
          if (stop_.load(std::memory_order_relaxed)) {
            ok = false;
            break;
          }
          const u64 off = h * hunk_bytes;
          u8* dst = memory_.get() + off;
          if (off + hunk_bytes <= size_ && (reinterpret_cast<std::uintptr_t>(dst) & 1u) == 0) {
            if (!reader.read_hunk(static_cast<u32>(h), dst)) {
              failed.store(true, std::memory_order_relaxed);
              ok = false;
              break;
            }
          } else {
            if (scratch.size() < hunk_bytes) scratch.resize(hunk_bytes);
            if (!reader.read_hunk(static_cast<u32>(h), scratch.data())) {
              failed.store(true, std::memory_order_relaxed);
              ok = false;
              break;
            }
            const std::size_t copy_n = static_cast<std::size_t>(std::min<u64>(hunk_bytes, size_ - off));
            std::memcpy(dst, scratch.data(), copy_n);
          }
        }
        if (!ok) break;
        // Advance the contiguous prefix watermark `loaded_` only across chunks
        // that have all completed cleanly.
        std::lock_guard lock(progress_mutex);
        chunk_done[static_cast<std::size_t>(chunk)] = 1;
        while (contiguous_chunk < num_chunks && chunk_done[static_cast<std::size_t>(contiguous_chunk)])
          ++contiguous_chunk;
        const u64 ready = std::min(contiguous_chunk * chunk_bytes, size_);
        loaded_.store(ready, std::memory_order_release);
      }
    };

    std::vector<std::thread> helpers;
    if (worker_count > 1 && !stop_.load(std::memory_order_relaxed)) {
      helpers.reserve(worker_count - 1);
      for (unsigned i = 1; i < worker_count; ++i) {
        helpers.emplace_back([&, hunk_bytes, readahead] {
#ifdef _WIN32
          SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
#endif
          ChdReader reader;
          if (!reader.open(path_, nullptr, 0) || reader.size() != size_ || reader.hunk_bytes() != hunk_bytes) return;
          reader.set_readahead_budget(readahead);
          run_worker(reader);
        });
      }
    }

    run_worker(primary);
    for (auto& t : helpers) t.join();
  });
}

void Image::preload() {
  if (!is_open() || size_ == 0) return;
  if (preload_started_.exchange(true, std::memory_order_acq_rel)) return;
  if (chd_) {
    preload_chd();
    return;
  }
  if (map_file()) {
    loaded_.store(size_, std::memory_order_release);
    // Gently warm the OS page cache in the background without allocating
    // private dirty heap memory, so streaming reads do not stall on cold I/O.
    preload_thread_ = std::thread([this] {
      const u8* base = mapped_.load(std::memory_order_acquire);
      constexpr u64 kChunk = 1u << 20;
#ifdef _WIN32
      SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
      constexpr u64 kPage = 4096;
      volatile u8 sink = 0;
      for (u64 pos = 0; pos < size_ && !stop_.load(std::memory_order_relaxed); pos += kChunk) {
        const u64 end = std::min(pos + kChunk, size_);
        u8 acc = 0;
        for (u64 off = pos; off < end; off += kPage) acc ^= base[off];
        sink = acc;
      }
      (void)sink;
#else
#ifdef __APPLE__
      pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif
      for (u64 pos = 0; pos < size_ && !stop_.load(std::memory_order_relaxed); pos += kChunk) {
        const std::size_t len = static_cast<std::size_t>(std::min(kChunk, size_ - pos));
#if defined(MADV_WILLNEED)
        ::madvise(const_cast<u8*>(base + pos), len, MADV_WILLNEED);
#elif defined(POSIX_MADV_WILLNEED)
        ::posix_madvise(const_cast<u8*>(base + pos), len, POSIX_MADV_WILLNEED);
#else
        (void)base;
        (void)len;
#endif
      }
#endif
    });
    return;
  }
  preload_iso_fallback();
}

bool Image::open(const std::string& path, std::string* error) {
  auto fail = [&](const std::string& msg) {
    if (error) *error = path + ": " + msg;
    if (file_) std::fclose(file_);
    file_ = nullptr;
    chd_.reset();
    return false;
  };
  file_ = open_utf8(path);
  if (!file_) return fail("cannot open");
  if (std::fseek(file_, 0, SEEK_END) != 0) return fail("cannot seek");
  size_ = tell64(file_);
  path_ = path;
  u8 start[8] = {};
  if (seek64(file_, 0) == 0 && std::fread(start, 1, sizeof start, file_) == sizeof start && disc::is_chd(start, sizeof start)) {
    std::fclose(file_);
    file_ = nullptr;
    chd_ = std::make_unique<ChdReader>();
    std::string why;
    if (!chd_->open(path, &why)) return fail(why);
    size_ = chd_->size();
  }
  u8 header[0x20];
  if (!read(0, header, sizeof(header))) return fail("too small for a disc header");
  const u32 magic = (u32{header[0x1C]} << 24) | (u32{header[0x1D]} << 16) | (u32{header[0x1E]} << 8) | header[0x1F];
  if (magic != GC_MAGIC) return fail("not a GameCube/Triforce disc image");
  game_id_.assign(reinterpret_cast<const char*>(header), 6);
  return true;
}

bool Image::read(u64 offset, void* dst, u64 size) const {
  if (!is_open() || offset >= size_) {
    if (size > 0) std::memset(dst, 0, size);
    return false;
  }
  const u64 avail = size_ - offset;
  const u64 n = size < avail ? size : avail;
  if (n < size) std::memset(static_cast<u8*>(dst) + n, 0, size - n);  // past the image's end
  bool ok = true;
  if (n > 0) {
    if (const u8* mapped = mapped_.load(std::memory_order_acquire)) {
      std::memcpy(dst, mapped + offset, n);
    } else if (offset + n <= loaded_.load(std::memory_order_acquire)) {
      std::memcpy(dst, memory_.get() + offset, n);
    } else if (chd_) {
      std::lock_guard lock(mutex_);
      ok = chd_->read(offset, dst, n);
    } else {
      std::lock_guard lock(mutex_);
      ok = seek64(file_, offset) == 0 && std::fread(dst, 1, n, file_) == n;
      if (!ok) std::memset(dst, 0, n);
    }
  }
  if (id_override_)
    for (u64 i = offset; i < game_id_.size() && i < offset + n; ++i)
      static_cast<u8*>(dst)[i - offset] = static_cast<u8>(game_id_[i]);
  return ok && n == size;
}

void Image::set_game_id(const std::string& id) {
  game_id_ = id;
  id_override_ = true;
}

u32 Image::read_u32(u64 offset) const {
  u8 b[4];
  read(offset, b, 4);
  return (u32{b[0]} << 24) | (u32{b[1]} << 16) | (u32{b[2]} << 8) | b[3];
}

bool Image::read_dol(std::vector<u8>* out) const {
  constexpr u64 kDolOffset = 0x420;  // in the disc header
  constexpr u32 kHeaderSize = 0x100, kSections = 18;
  const u64 dol = read_u32(kDolOffset);
  if (dol == 0 || dol >= size_) return false;
  // The section table comes from the image: in 64 bits, inside the image,
  // and no bigger than a GameCube executable can be.
  constexpr u64 kMaxDol = 32u << 20;
  u64 end = kHeaderSize;
  for (u32 i = 0; i < kSections; ++i) {
    const u64 offset = read_u32(dol + 4 * i), size = read_u32(dol + 0x90 + 4 * i);
    if (!size) continue;
    if (offset < kHeaderSize || offset + size > kMaxDol || dol + offset + size > size_) return false;
    end = std::max(end, offset + size);
  }
  out->resize(static_cast<std::size_t>(end));
  return read(dol, out->data(), static_cast<u32>(end));
}

bool Image::find_file(const std::string& path, u64* offset, u32* size) const {
  // The file system table (FST): its offset and size are in the disc header.
  // 12-byte entries, the root directory first, then the names. An entry is a
  // flags byte (1: directory), its name's offset (24 bits), then for a file
  // its offset and size, and for a directory its parent and the index past
  // its last entry.
  const u64 fst = read_u32(0x424);
  const u32 fst_size = read_u32(0x428);
  if (fst == 0 || fst_size < 12 || fst + fst_size > size_) return false;
  std::vector<u8> table(fst_size);
  if (!read(fst, table.data(), fst_size)) return false;
  auto be32 = [&](u32 at) {
    return (u32{table[at]} << 24) | (u32{table[at + 1]} << 16) | (u32{table[at + 2]} << 8) | table[at + 3];
  };
  const u32 count = be32(8);
  if (count == 0 || u64{count} * 12 > fst_size) return false;
  const u32 names = count * 12;
  auto name = [&](u32 entry) -> std::string_view {
    const u32 at = names + (be32(entry * 12) & 0xFFFFFF);
    if (at >= fst_size) return {};
    const char* s = reinterpret_cast<const char*>(table.data() + at);
    return std::string_view(s, strnlen(s, fst_size - at));
  };

  // Walk the path one name at a time, within the current directory's entries.
  u32 first = 1, end = count;
  std::string_view rest = path;
  while (!rest.empty()) {
    const std::size_t slash = rest.find('/');
    const std::string_view part = rest.substr(0, slash);
    rest = slash == std::string_view::npos ? std::string_view() : rest.substr(slash + 1);
    bool found = false;
    for (u32 i = first; i < end;) {
      const bool dir = table[i * 12] == 1;
      const u32 next = dir ? std::min(be32(i * 12 + 8), end) : i + 1;
      if (name(i) == part) {
        if (dir == rest.empty()) return false;  // a directory where a file was asked for, or the reverse
        if (!dir) {
          *offset = be32(i * 12 + 4);
          *size = be32(i * 12 + 8);
          return u64{*offset} + *size <= size_;
        }
        first = i + 1, end = next, found = true;
        break;
      }
      i = next > i ? next : i + 1;
    }
    if (!found) return false;
  }
  return false;
}

bool Image::read_file(const std::string& path, std::vector<u8>* out) const {
  u64 offset;
  u32 size;
  if (!find_file(path, &offset, &size)) return false;
  out->resize(size);
  return read(offset, out->data(), size);
}

std::string dol_sha1(const Image& img) {
  std::vector<u8> dol;
  return img.read_dol(&dol) ? to_hex(sha1(dol.data(), dol.size())) : std::string();
}

}  // namespace disc
