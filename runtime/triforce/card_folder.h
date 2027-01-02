// SPDX-License-Identifier: GPL-3.0-or-later
//
// The player's save cards (Mario Cards): one file per card in a folder, and
// the card the player holds, which they insert when the game asks for one.
// The card reader (magcard.h) uses it on the guest thread and the launcher's
// menu on the main thread, so it is thread-safe.
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace triforce {

class CardFolder {
 public:
  // Snapshot of the folder's filesystem metadata, used to detect external
  // additions, removals or renames with a single stat() call.
  struct DirStamp {
    bool exists = false;
    bool reliable = false;  // false while mtime is too recent to trust on coarse-tick filesystems
    std::int64_t mtime_sec = 0;
    std::int64_t mtime_nsec = 0;
    std::int64_t ctime_sec = 0;
    std::int64_t ctime_nsec = 0;
    std::uint64_t size = 0;
    std::uint64_t ino = 0;
    std::uint64_t version = 0;

    bool operator==(const DirStamp&) const = default;
  };

  // Cards are `dir`/<name>.bin.
  explicit CardFolder(std::string dir);

  // Whether `name` can be a card's file name on this system: not empty, "."
  // or "..", no '/' or control character; on Windows also none of the other
  // characters it refuses, no trailing dot or space, not a device name such
  // as CON or COM1.
  static bool valid_name(const std::string& name);

  const std::string& dir() const { return dir_; }
  std::string path(const std::string& name) const { return dir_ + "/" + name + ".bin"; }
  bool exists(const std::string& name) const;
  // Lightweight metadata stamp of `dir` (one stat/attribute lookup).
  DirStamp dir_stamp() const;
  // Marks cached directory state stale (e.g. after writing a card file).
  void invalidate();
  std::uint64_t dir_version() const { return dir_version_.load(std::memory_order_acquire); }
  // The cards in the folder, by name (valid_name() ones only).
  std::vector<std::string> list() const;
  // A name no card has yet ("Card 2", ...), for a new card.
  std::string unused_name() const;

  // The card the player holds ("" for none). It need not exist yet: a card
  // the game dispenses is saved under the held name if that has no file. A
  // name that is not valid_name() holds no card.
  std::string held() const;
  // Reads `held()` together with its monotonic `hold_version()` under one lock.
  std::uint64_t held_snapshot(std::string* out) const;
  std::uint64_t hold_version() const { return hold_version_.load(std::memory_order_acquire); }
  void hold(std::string name);

  // Whether the held card is in the reader (set by the reader).
  bool inserted() const { return inserted_.load(std::memory_order_acquire); }
  void set_inserted(bool inserted) {
    if (inserted_.load(std::memory_order_relaxed) != inserted)
      inserted_.store(inserted, std::memory_order_release);
  }

 private:
  struct UnusedCache {
    bool valid = false;
    DirStamp stamp{};
    int lowest = 1;
  };

  std::string dir_;
  mutable std::mutex mutex_;
  std::string held_;
  std::atomic<std::uint64_t> hold_version_{0};
  std::atomic<std::uint64_t> dir_version_{0};
  std::atomic<bool> inserted_{false};
  mutable UnusedCache unused_cache_;
};

}  // namespace triforce
