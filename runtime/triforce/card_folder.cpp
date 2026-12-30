// SPDX-License-Identifier: GPL-3.0-or-later

#include "triforce/card_folder.h"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <string_view>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#endif

#include "os/atomic_file.h"

namespace triforce {

#ifdef _WIN32
namespace fs = std::filesystem;
#endif

namespace {

bool valid_name_sv(std::string_view name) {
  // Everywhere: one file in the folder.
  if (name.empty() || name.size() > 240 || name == "." || name == "..") return false;
  for (const char c : name)
    if (static_cast<unsigned char>(c) < 0x20 || c == '/') return false;
#ifdef _WIN32
  // Windows' own rules: other systems allow these names, and their cards keep working.
  if (name.back() == '.' || name.back() == ' ') return false;
  if (name.find_first_of("\\:*?\"<>|") != std::string_view::npos) return false;
  // Windows' device names, with or without an extension.
  std::string base(name.substr(0, name.find('.')));
  while (!base.empty() && base.back() == ' ') base.pop_back();
  for (char& c : base) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  for (const char* device : {"CON", "PRN", "AUX", "NUL"})
    if (base == device) return false;
  if (base.size() == 4 && (base.rfind("COM", 0) == 0 || base.rfind("LPT", 0) == 0) && base[3] >= '0' && base[3] <= '9')
    return false;
#endif
  return true;
}

// Parses canonical "Card <N>" (N >= 1, no leading zeros) and returns N, or 0 if not matched.
int parse_card_number(std::string_view stem) {
  constexpr std::string_view kPrefix = "Card ";
  if (stem.size() <= kPrefix.size() || stem.compare(0, kPrefix.size(), kPrefix) != 0) return 0;
  const std::string_view digits = stem.substr(kPrefix.size());
  if (digits[0] < '1' || digits[0] > '9') return 0;
  int value = 0;
  for (const char c : digits) {
    if (c < '0' || c > '9') return 0;
    const int d = c - '0';
    if (value > (INT_MAX - d) / 10) return 0;
    value = value * 10 + d;
  }
  return value;
}

// Lowest positive integer (>= 1) missing from `used_nums`, in O(N) time and O(N) bytes.
int lowest_missing_positive(const std::vector<int>& used_nums) {
  const std::size_t count = used_nums.size();
  const int limit = static_cast<int>(std::min<std::size_t>(count + 1, static_cast<std::size_t>(INT_MAX - 1)));
  std::vector<std::uint8_t> present(static_cast<std::size_t>(limit) + 1, 0);
  for (const int n : used_nums) {
    if (n >= 1 && n <= limit) present[static_cast<std::size_t>(n)] = 1;
  }
  for (int n = 1; n <= limit; ++n) {
    if (!present[static_cast<std::size_t>(n)]) return n;
  }
  return limit + 1;
}

#ifndef _WIN32
struct DirCloser {
  DIR* dir = nullptr;
  ~DirCloser() {
    if (dir) ::closedir(dir);
  }
};

bool is_regular_entry(const std::string& dir, const dirent* e, std::string_view filename) {
#ifdef DT_REG
  if (e->d_type == DT_REG) return true;
  if (e->d_type != DT_LNK && e->d_type != DT_UNKNOWN) return false;
#endif
  std::string full;
  full.reserve(dir.size() + 1 + filename.size());
  full.append(dir);
  full.push_back('/');
  full.append(filename);
  struct stat st{};
  return ::stat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}
#endif

}  // namespace

CardFolder::CardFolder(std::string dir) : dir_(std::move(dir)) {}

bool CardFolder::valid_name(const std::string& name) { return valid_name_sv(name); }

bool CardFolder::exists(const std::string& name) const {
  if (!valid_name(name)) return false;
#ifdef _WIN32
  std::error_code ec;
  return fs::is_regular_file(os::utf8_path(path(name)), ec);
#else
  struct stat st{};
  return ::stat(path(name).c_str(), &st) == 0 && S_ISREG(st.st_mode);
#endif
}

CardFolder::DirStamp CardFolder::dir_stamp() const {
  DirStamp stamp{};
  stamp.version = dir_version_.load(std::memory_order_acquire);
#ifdef _WIN32
  WIN32_FILE_ATTRIBUTE_DATA data{};
  const fs::path p = os::utf8_path(dir_);
  if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &data) ||
      !(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
    stamp.exists = false;
    stamp.reliable = true;
    return stamp;
  }
  const std::uint64_t mtime_100ns =
      (std::uint64_t{data.ftLastWriteTime.dwHighDateTime} << 32) | data.ftLastWriteTime.dwLowDateTime;
  FILETIME now_ft{};
  GetSystemTimeAsFileTime(&now_ft);
  const std::uint64_t now_100ns = (std::uint64_t{now_ft.dwHighDateTime} << 32) | now_ft.dwLowDateTime;
  stamp.exists = true;
  stamp.mtime_sec = static_cast<std::int64_t>(mtime_100ns / 10000000ULL);
  stamp.mtime_nsec = static_cast<std::int64_t>((mtime_100ns % 10000000ULL) * 100ULL);
  // Wait out coarse filesystem timestamp ticks (50 ms) before trusting unchanged mtime.
  stamp.reliable = (now_100ns >= mtime_100ns) && (now_100ns - mtime_100ns >= 500000ULL);
  return stamp;
#else
  struct stat st{};
  if (::stat(dir_.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
    stamp.exists = false;
    stamp.reliable = true;
    return stamp;
  }
  stamp.exists = true;
  stamp.size = static_cast<std::uint64_t>(st.st_size);
  stamp.ino = static_cast<std::uint64_t>(st.st_ino);
#ifdef __APPLE__
  stamp.mtime_sec = static_cast<std::int64_t>(st.st_mtimespec.tv_sec);
  stamp.mtime_nsec = static_cast<std::int64_t>(st.st_mtimespec.tv_nsec);
  stamp.ctime_sec = static_cast<std::int64_t>(st.st_ctimespec.tv_sec);
  stamp.ctime_nsec = static_cast<std::int64_t>(st.st_ctimespec.tv_nsec);
  // APFS has nanosecond mtime and tracks entry count in st_size; fall back to a
  // settle window only if tv_nsec == 0 (e.g. 1-second HFS+/FAT timestamps).
  if (stamp.mtime_nsec != 0) {
    stamp.reliable = true;
  } else {
    struct timespec now{};
    ::clock_gettime(CLOCK_REALTIME, &now);
    stamp.reliable = (now.tv_sec >= stamp.mtime_sec) && (now.tv_sec - stamp.mtime_sec >= 2);
  }
#else
  stamp.mtime_sec = static_cast<std::int64_t>(st.st_mtim.tv_sec);
  stamp.mtime_nsec = static_cast<std::int64_t>(st.st_mtim.tv_nsec);
  stamp.ctime_sec = static_cast<std::int64_t>(st.st_ctim.tv_sec);
  stamp.ctime_nsec = static_cast<std::int64_t>(st.st_ctim.tv_nsec);
  // Linux filesystems (ext4/xfs) stamp directories with the coarse kernel timer (~4 ms).
  struct timespec now{};
  ::clock_gettime(CLOCK_REALTIME, &now);
  const std::int64_t diff_sec = static_cast<std::int64_t>(now.tv_sec) - stamp.mtime_sec;
  if (diff_sec > 1) {
    stamp.reliable = true;
  } else if (diff_sec < 0) {
    stamp.reliable = false;
  } else {
    const std::int64_t diff_ns =
        diff_sec * 1000000000LL + (static_cast<std::int64_t>(now.tv_nsec) - stamp.mtime_nsec);
    stamp.reliable = diff_ns >= 50000000LL;  // 50 ms
  }
#endif
  return stamp;
#endif
}

void CardFolder::invalidate() {
  dir_version_.fetch_add(1, std::memory_order_acq_rel);
  std::lock_guard lock(mutex_);
  unused_cache_.valid = false;
}

std::vector<std::string> CardFolder::list() const {
  const DirStamp stamp = dir_stamp();
  std::vector<std::string> names;
  if (!stamp.exists) return names;

  std::vector<int> used_nums;
#ifdef _WIN32
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(os::utf8_path(dir_), ec)) {
    std::string fn = os::utf8(entry.path().filename());
    if (fn.size() <= 4 || fn.compare(fn.size() - 4, 4, ".bin") != 0) continue;
    std::error_code entry_ec;
    if (!entry.is_regular_file(entry_ec)) continue;
    fn.resize(fn.size() - 4);
    if (!valid_name_sv(fn)) continue;  // only cards it can hold
    if (const int n = parse_card_number(fn); n > 0) used_nums.push_back(n);
    names.push_back(std::move(fn));
  }
#else
  DirCloser guard{::opendir(dir_.c_str())};
  if (!guard.dir) return names;
  while (const dirent* e = ::readdir(guard.dir)) {
    const std::string_view fn(e->d_name);
    if (fn.size() <= 4 || fn.compare(fn.size() - 4, 4, ".bin") != 0) continue;
    const std::string_view stem = fn.substr(0, fn.size() - 4);
    if (!valid_name_sv(stem)) continue;  // only cards it can hold
    if (!is_regular_entry(dir_, e, fn)) continue;
    if (const int n = parse_card_number(stem); n > 0) used_nums.push_back(n);
    names.emplace_back(stem);
  }
#endif
  std::sort(names.begin(), names.end());

  if (stamp.reliable) {
    const int lowest = lowest_missing_positive(used_nums);
    std::lock_guard lock(mutex_);
    unused_cache_.valid = true;
    unused_cache_.stamp = stamp;
    unused_cache_.lowest = lowest;
  }
  return names;
}

std::string CardFolder::unused_name() const {
  const DirStamp stamp = dir_stamp();
  if (!stamp.exists) return "Card 1";

  if (stamp.reliable) {
    int candidate = 0;
    {
      std::lock_guard lock(mutex_);
      if (unused_cache_.valid && unused_cache_.stamp == stamp) candidate = unused_cache_.lowest;
    }
    if (candidate > 0) {
      std::string name = "Card " + std::to_string(candidate);
      if (!exists(name)) return name;
    }
  }

  // Single-pass scan for all existing "Card <N>.bin" regular files.
  std::vector<int> used_nums;
#ifdef _WIN32
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(os::utf8_path(dir_), ec)) {
    std::string fn = os::utf8(entry.path().filename());
    if (fn.size() <= 9 || fn.compare(fn.size() - 4, 4, ".bin") != 0) continue;
    const int n = parse_card_number(std::string_view(fn).substr(0, fn.size() - 4));
    if (n <= 0) continue;
    std::error_code entry_ec;
    if (!entry.is_regular_file(entry_ec)) continue;
    used_nums.push_back(n);
  }
#else
  if (DirCloser guard{::opendir(dir_.c_str())}; guard.dir) {
    while (const dirent* e = ::readdir(guard.dir)) {
      const std::string_view fn(e->d_name);
      if (fn.size() <= 9 || fn.compare(fn.size() - 4, 4, ".bin") != 0) continue;
      const int n = parse_card_number(fn.substr(0, fn.size() - 4));
      if (n <= 0) continue;
      if (!is_regular_entry(dir_, e, fn)) continue;
      used_nums.push_back(n);
    }
  }
#endif

  int lowest = lowest_missing_positive(used_nums);
  // Validate against concurrent creation or case-insensitive FS matches (e.g. "card 1.bin").
  std::string name = "Card " + std::to_string(lowest);
  while (exists(name)) {
    ++lowest;
    name = "Card " + std::to_string(lowest);
  }

  if (stamp.reliable) {
    std::lock_guard lock(mutex_);
    unused_cache_.valid = true;
    unused_cache_.stamp = stamp;
    unused_cache_.lowest = lowest;
  }
  return name;
}

std::string CardFolder::held() const {
  std::lock_guard lock(mutex_);
  return held_;
}

std::uint64_t CardFolder::held_snapshot(std::string* out) const {
  std::lock_guard lock(mutex_);
  if (out) *out = held_;
  return hold_version_.load(std::memory_order_acquire);
}

void CardFolder::hold(std::string name) {
  if (!name.empty() && !valid_name(name)) {
    std::fprintf(stderr, "[card] \"%s\" cannot be a card's name: holding no card\n", name.c_str());
    name.clear();
  }
  std::lock_guard lock(mutex_);
  held_ = std::move(name);
  hold_version_.fetch_add(1, std::memory_order_release);
}

}  // namespace triforce
