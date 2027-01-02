// SPDX-License-Identifier: GPL-3.0-or-later
//
// Replacements for GameCube SDK functions, shared by the games. Each one
// overrides the recompiled (weak) function of the same name; see
// runtime/os/threads.h for why the context functions are replaced.
//
// Compiled into each game's executable against that game's generated header.
// Unit tests compile this translation unit with OPENGP_SDK_HLE_NO_GUEST_OVERRIDES
// to exercise the exact sdk_hle:: implementations without a game DOL.

#include "sdk_hle.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

#include "os/zlib_inflate.h"
#include "ppc/memory.h"

#ifndef OPENGP_SDK_HLE_NO_GUEST_OVERRIDES
#include <string>

#include "os/printf.h"
#include "os/reboot.h"
#include "os/threads.h"
#include "os/verbose.h"
#include "ppc_recomp_shared.h"
#endif

namespace {

// [address, address + size) in MEM1 (cached or uncached view), or nullptr:
// hardware registers, the locked cache and unmapped addresses aren't.
gekko::u8* ram(gekko::u8* base, gekko::u32 address, gekko::u32 size) {
  const gekko::u32 top = address >> 28;
  if (top != 0x8 && top != 0xC) return nullptr;
  if (gekko::u64{address & 0x0FFFFFFF} + size > ppc::g_mem1_size) return nullptr;
  return base + address;
}

inline gekko::u32 read_be32(const gekko::u8* p) {
  return (gekko::u32{p[0]} << 24) | (gekko::u32{p[1]} << 16) | (gekko::u32{p[2]} << 8) | p[3];
}

bool env_flag_enabled(const char* name) {
  const char* value = std::getenv(name);
  return value != nullptr && value[0] != '\0' && std::strcmp(value, "0") != 0;
}

bool check_hle_enabled() {
  static const bool enabled = env_flag_enabled("OPENGP_CHECK_HLE");
  return enabled;
}

bool zlib_hle_disabled() {
  static const bool disabled = env_flag_enabled("OPENGP_NO_ZLIB_HLE");
  return disabled;
}

#ifndef OPENGP_SDK_HLE_NO_GUEST_OVERRIDES
// The memory the game asked to keep across a restart (OSSetSaveRegion).
gekko::u32 g_save_start = 0, g_save_end = 0;

void write_be32(gekko::u8* base, gekko::u32 address, gekko::u32 value) {
  for (int i = 0; i < 4; ++i) base[address + i] = static_cast<gekko::u8>(value >> (24 - 8 * i));
}
#endif

// ---- O(1) open-addressed FST lookup index ----

inline gekko::u64 mix64(gekko::u64 x) {
  x ^= x >> 30;
  x *= 0xBF58476D1CE4E5B9ULL;
  x ^= x >> 27;
  x *= 0x94D049BB133111EBULL;
  x ^= x >> 31;
  return x;
}

inline gekko::u64 fst_hash_init(gekko::u32 parent_dir) {
  return 0xCBF29CE484222325ULL ^ (gekko::u64{parent_dir} * 0x9E3779B97F4A7C15ULL);
}

inline gekko::u64 fst_hash_step(gekko::u64 h, gekko::u32 norm_char) {
  h ^= norm_char;
  h *= 0x100000001B3ULL;
  return h;
}

// O(1) sampled fingerprint over the FST table and name strings to detect FST
// reloads or in-place updates at the same guest address.
gekko::u64 compute_fst_fingerprint(const gekko::u8* entries_ptr, const gekko::u8* strings_ptr,
                                   gekko::u32 num_entries, gekko::u32 max_strings_len) {
  using gekko::u32;
  using gekko::u64;
  using gekko::u8;
  auto sample_entry = [&](u32 idx) -> u64 {
    const u8* e = entries_ptr + u64{idx} * 12;
    const u32 w0 = read_be32(e);
    const u32 w1 = read_be32(e + 4);
    const u32 w2 = read_be32(e + 8);
    u32 name_word = 0;
    const u32 name_off = w0 & 0x00FFFFFFu;
    if (name_off + 4 <= max_strings_len) {
      name_word = read_be32(strings_ptr + name_off);
    } else if (name_off < max_strings_len) {
      name_word = strings_ptr[name_off];
    }
    return ((u64{w0} << 32) | w1) ^ ((u64{w2} << 32) | name_word);
  };
  u64 h = u64{num_entries} * 0x9E3779B97F4A7C15ULL;
  h ^= mix64(sample_entry(0));
  if (num_entries > 1) {
    h ^= mix64(sample_entry(1) + 0x9E3779B97F4A7C15ULL);
    h ^= mix64(sample_entry(num_entries >> 1) + 0xBF58476D1CE4E5B9ULL);
    h ^= mix64(sample_entry(num_entries - 1) + 0x94D049BB133111EBULL);
  }
  return h;
}

enum class FstLookupStatus {
  kOk,
  kFallbackLinear,
  kFallbackOriginal,
};

struct FstCache {
  // 16-byte slot (4 slots per 64-byte cache line).
  // entry_index == 0 marks an empty slot (entry 0 is root, never a child).
  struct Slot {
    gekko::u32 tag = 0;
    gekko::u32 parent_dir = 0;
    gekko::u32 entry_index = 0;
    gekko::u32 name_len_dir = 0;  // (name_len << 1) | (is_dir ? 1u : 0u)
  };

  bool valid = false;
  bool indexable = false;
  const gekko::u8* cached_base = nullptr;
  gekko::u32 cached_mem1_size = 0;
  gekko::u32 cached_entries_phys = 0;
  gekko::u32 cached_strings_phys = 0;
  gekko::u32 cached_num_entries = 0;
  gekko::u64 cached_fingerprint = 0;
  std::array<gekko::u8, 256> cached_table{};
  std::vector<Slot> slots;
  gekko::u32 mask = 0;
  std::vector<std::pair<gekko::u32, gekko::u32>> dir_stack;

  void invalidate() {
    valid = false;
    indexable = false;
    cached_base = nullptr;
    cached_mem1_size = 0;
    cached_entries_phys = 0;
    cached_strings_phys = 0;
    cached_num_entries = 0;
    cached_fingerprint = 0;
    slots.clear();
    mask = 0;
  }

  // Ensures the index matches the current FST and tolower table in MEM1.
  // Returns true if the FST is indexed and ready for O(1) lookups.
  bool ensure_valid(const gekko::u8* base, gekko::u32 mem1_size, gekko::u32 entries_addr, gekko::u32 strings_addr,
                    const gekko::u8* entries_ptr, const gekko::u8* strings_ptr, const gekko::u8* table) {
    using gekko::u32;
    using gekko::u64;
    using gekko::u8;
    const u32 entries_phys = entries_addr & 0x0FFFFFFFu;
    const u32 strings_phys = strings_addr & 0x0FFFFFFFu;
    const u32 max_strings_len = mem1_size - strings_phys;
    const u32 num_entries = read_be32(entries_ptr + 8);
    if (num_entries == 0 || u64{num_entries} * 12 > mem1_size - entries_phys) return false;
    if ((read_be32(entries_ptr) & 0xFF000000u) == 0) return false;

    const u64 fp = compute_fst_fingerprint(entries_ptr, strings_ptr, num_entries, max_strings_len);
    if (valid && cached_base == base && cached_mem1_size == mem1_size && cached_entries_phys == entries_phys &&
        cached_strings_phys == strings_phys && cached_num_entries == num_entries && cached_fingerprint == fp &&
        std::memcmp(cached_table.data(), table, 256) == 0) {
      return indexable;
    }

    valid = true;
    indexable = false;
    cached_base = base;
    cached_mem1_size = mem1_size;
    cached_entries_phys = entries_phys;
    cached_strings_phys = strings_phys;
    cached_num_entries = num_entries;
    cached_fingerprint = fp;
    std::memcpy(cached_table.data(), table, 256);

    // Keep load factor strictly below 50% (power-of-two capacity).
    const u32 child_count = num_entries - 1;
    const u64 min_cap = std::max<u64>(16, u64{child_count} * 2 + 1);
    u32 cap = 16;
    while (cap < min_cap && cap < (1u << 24)) cap <<= 1;
    if (cap < min_cap) {
      slots.clear();
      mask = 0;
      return false;
    }

    slots.assign(cap, Slot{});
    mask = cap - 1;
    dir_stack.clear();
    dir_stack.push_back({0u, num_entries});

    const u32 norm_nul = static_cast<u32>(table[0]);
    const u32 norm_slash = static_cast<u32>(table[static_cast<u8>('/')]);

    // Insert in strictly ascending entry_index order: pure linear probing (with
    // no deletions or element moves) guarantees exact first-match precedence
    // for duplicate lowered names and want_dir filtering.
    for (u32 i = 1; i < num_entries; ++i) {
      while (!dir_stack.empty() && i >= dir_stack.back().second) dir_stack.pop_back();
      if (dir_stack.empty()) {
        slots.clear();
        mask = 0;
        return false;
      }
      const u32 parent = dir_stack.back().first;
      const u8* e = entries_ptr + u64{i} * 12;
      const u32 w0 = read_be32(e);
      const bool is_dir = (w0 & 0xFF000000u) != 0;
      const u32 name_off = w0 & 0x00FFFFFFu;
      if (name_off >= max_strings_len) {
        slots.clear();
        mask = 0;
        return false;
      }
      const u8* s = strings_ptr + name_off;
      const u32 avail = max_strings_len - name_off;
      u32 len = 0;
      u64 h = fst_hash_init(parent);
      for (;;) {
        if (len >= avail) {
          slots.clear();
          mask = 0;
          return false;
        }
        const u8 sc = s[len];
        if (sc == 0) break;
        // Reject names containing '/' or characters whose lowered value aliases
        // NUL or '/' so component-length equality is strictly equivalent to the
        // SDK's character-by-character prefix loop.
        if (sc == '/') {
          slots.clear();
          mask = 0;
          return false;
        }
        const u32 norm = (sc == 0xFFu) ? 0x100u : static_cast<u32>(table[sc]);
        if (norm == norm_nul || norm == norm_slash) {
          slots.clear();
          mask = 0;
          return false;
        }
        h = fst_hash_step(h, norm);
        ++len;
      }
      h = mix64(h);

      u32 pos = static_cast<u32>(h) & mask;
      while (slots[pos].entry_index != 0) pos = (pos + 1) & mask;
      slots[pos] = Slot{static_cast<u32>(h >> 32), parent, i, (len << 1) | (is_dir ? 1u : 0u)};

      if (is_dir) {
        const u32 sub_end = read_be32(e + 8);
        if (sub_end <= i || sub_end > dir_stack.back().second) {
          slots.clear();
          mask = 0;
          return false;
        }
        dir_stack.push_back({i, sub_end});
      }
    }

    indexable = true;
    return true;
  }

  FstLookupStatus lookup(const gekko::u8* base, gekko::u32 mem1_size, gekko::u32 path_addr, gekko::u32 cur_dir,
                         const gekko::u8* entries_ptr, const gekko::u8* strings_ptr, gekko::u32 max_strings_len,
                         const gekko::u8* table, gekko::u32* out_result) const {
    using gekko::u32;
    using gekko::u64;
    using gekko::u8;

    const u32 p_top = path_addr >> 28;
    if (p_top != 0x8 && p_top != 0xC) return FstLookupStatus::kFallbackOriginal;
    const u8* path_mem = base + (path_addr & 0xF0000000u);
    u32 p = path_addr & 0x0FFFFFFFu;
    u32 dir = cur_dir;

    for (;;) {
      if (p >= mem1_size) return FstLookupStatus::kFallbackOriginal;
      const u8 c = path_mem[p];
      if (c == 0) {
        *out_result = dir;
        return FstLookupStatus::kOk;
      }
      if (c == '/') {  // from the root
        dir = 0;
        ++p;
        continue;
      }
      if (c == '.') {
        if (p + 1 >= mem1_size) return FstLookupStatus::kFallbackOriginal;
        const u8 c1 = path_mem[p + 1];
        if (c1 == '.') {
          if (p + 2 >= mem1_size) return FstLookupStatus::kFallbackOriginal;
          const u8 c2 = path_mem[p + 2];
          if (c2 == '/' || c2 == 0) {  // the parent
            if (dir >= cached_num_entries) return FstLookupStatus::kFallbackLinear;
            dir = read_be32(entries_ptr + u64{dir} * 12 + 4);
            if (c2 == 0) {
              *out_result = dir;
              return FstLookupStatus::kOk;
            }
            p += 3;
            continue;
          }
        } else if (c1 == '/') {
          p += 2;
          continue;
        } else if (c1 == 0) {
          *out_result = dir;
          return FstLookupStatus::kOk;
        }
      }

      if (dir >= cached_num_entries || (read_be32(entries_ptr + u64{dir} * 12) & 0xFF000000u) == 0) {
        return FstLookupStatus::kFallbackLinear;
      }

      // Hash the next path component up to '/' or NUL in a single pass.
      u32 end = p;
      u64 h = fst_hash_init(dir);
      u8 end_ch = 0;
      for (;;) {
        if (end >= mem1_size) return FstLookupStatus::kFallbackOriginal;
        end_ch = path_mem[end];
        if (end_ch == 0 || end_ch == '/') break;
        const u32 norm = (end_ch == 0xFFu) ? 0x100u : static_cast<u32>(table[end_ch]);
        h = fst_hash_step(h, norm);
        ++end;
      }
      const bool want_dir = end_ch != 0;
      const u32 comp_len = end - p;
      h = mix64(h);
      const u32 tag = static_cast<u32>(h >> 32);
      const u8* comp_ptr = path_mem + p;

      u32 found = 0xFFFFFFFFu;
      for (u32 pos = static_cast<u32>(h) & mask;; pos = (pos + 1) & mask) {
        const Slot& slot = slots[pos];
        if (slot.entry_index == 0) break;
        if (slot.tag != tag || slot.parent_dir != dir) continue;
        if ((slot.name_len_dir >> 1) != comp_len) continue;
        const bool slot_is_dir = (slot.name_len_dir & 1u) != 0;
        if (want_dir && !slot_is_dir) continue;

        // Verify live FST metadata and exact lowered bytes in MEM1.
        const u32 w0 = read_be32(entries_ptr + u64{slot.entry_index} * 12);
        if (((w0 & 0xFF000000u) != 0) != slot_is_dir) return FstLookupStatus::kFallbackLinear;
        const u32 name_off = w0 & 0x00FFFFFFu;
        if (u64{name_off} + comp_len + 1 > max_strings_len) return FstLookupStatus::kFallbackLinear;
        const u8* fst_name = strings_ptr + name_off;
        if (fst_name[comp_len] != 0) continue;

        bool same = true;
        for (u32 k = 0; k < comp_len; ++k) {
          const u8 a = comp_ptr[k];
          const u8 b = fst_name[k];
          if (a == b) continue;
          const int la = a == 0xFFu ? -1 : static_cast<int>(table[a]);
          const int lb = b == 0xFFu ? -1 : static_cast<int>(table[b]);
          if (la != lb) {
            same = false;
            break;
          }
        }
        if (same) {
          found = slot.entry_index;
          break;
        }
      }

      if (found == 0xFFFFFFFFu) {
        *out_result = 0xFFFFFFFFu;
        return FstLookupStatus::kOk;
      }
      if (!want_dir) {
        *out_result = found;
        return FstLookupStatus::kOk;
      }
      dir = found;
      p = end + 1;
    }
  }
};

thread_local FstCache g_fst_cache;

void verify_convert_path_if_checked(ppc::Context& ctx, ppc::u8* base, sdk_hle::GuestFunc original,
                                    gekko::u32 result) {
  if (!check_hle_enabled()) return;
  ppc::Context copy = ctx;
  original(copy, base);
  if (copy.gpr[3] != result) {
    std::fprintf(stderr, "[hle] DVDConvertPathToEntrynum(%s): %d natively, %d recompiled\n",
                 reinterpret_cast<const char*>(ram(base, ctx.gpr[3], 1)), static_cast<int>(result),
                 static_cast<int>(copy.gpr[3]));
  }
}

}  // namespace

#ifndef OPENGP_SDK_HLE_NO_GUEST_OVERRIDES
namespace guest {

// OSReport(const char* fmt, ...): print to the host console with --verbose
// (the SDK's start-up banners and the like: nothing a player needs).
PPC_FUNC(OSReport) {
  if (!os::verbose()) return;
  std::string text = os::format_guest(ctx, base, ctx.gpr[3], 4);
  if (text.empty() || text.back() != '\n') text += '\n';
  std::fputs(("[OSReport] " + os::sjis_to_utf8(text)).c_str(), stdout);
  std::fflush(stdout);
}

// OSSaveContext runs as recompiled code; the thread manager only needs to
// know which context the calling thread saved.
PPC_FUNC(OSSaveContext) {
  os::g_threads->on_save_context(ctx, ctx.gpr[3]);
  __imp__OSSaveContext(ctx, base);
}

// OSLoadContext switches to another guest thread (or returns from an
// exception); see os::ThreadManager::load_context.
PPC_FUNC(OSLoadContext) { os::g_threads->load_context(ctx, ctx.gpr[3]); }

// Mid-function hook on SelectThread's idle loop (recomp.toml): wait for an
// interrupt instead of spinning a host core.
PPC_HOOK(OSIdleWait) { os::g_threads->idle(ctx); }

// OSSetSaveRegion(start, end): memory to keep across a restart.
PPC_FUNC(OSSetSaveRegion) {
  g_save_start = ctx.gpr[3];
  g_save_end = ctx.gpr[4];
  __imp__OSSetSaveRegion(ctx, base);
}

// OSResetSystem(reset, resetCode, forceMenu): the launcher restarts the
// process (see os/reboot.h), keeping the save region for a restart
// (OS_RESET_RESTART); hot resets and shutdowns boot afresh.
PPC_FUNC(OSResetSystem) {
  os::Reboot r;
  r.restart = ctx.gpr[3] == 0;
  r.reset_code = ctx.gpr[4];
  constexpr gekko::u32 kRam = 0x80000000, kMaxRegion = 0x01000000;
  const gekko::u32 start = g_save_start | kRam, end = g_save_end | kRam;
  if (r.restart && g_save_end && start < end && end - start <= kMaxRegion) {
    if (os::kept_region_fits(start, end, ppc::g_mem1_size)) {
      r.region_start = start;
      r.region_end = end;
      r.region.assign(base + start, base + end);
    } else {
      std::fprintf(stderr, "[os] the memory to keep (%08X-%08X) isn't in MEM1: not kept\n", start, end);
    }
  }
  os::reboot(r);
}

// __OSGetExecParams(params): OSInit asks how it was booted. After a restart,
// the reset code and the memory kept come from the previous run (os/reboot.h);
// the memory is put back now, before OSInit clears the rest of the arena.
// (symbols.txt names it without the leading underscores, which the
// recompiler would otherwise have to rename.)
PPC_FUNC(OSGetExecParams) {
  const os::Reboot* r = os::g_previous_boot;
  if (!r || !r->restart) {
    __imp__OSGetExecParams(ctx, base);
    return;
  }
  std::fprintf(stderr, "[os] booting after a restart (reset code %08X, %zu bytes kept)\n", r->reset_code,
               r->region.size());
  // OSExecParams: valid, restartCode, bootDol, regionStart, regionEnd, argsUseDefault, argsAddr.
  // The reboot file's region is put back only where it fits in MEM1.
  const bool keep = !r->region.empty() && os::kept_region_fits(r->region_start, r->region_end, ppc::g_mem1_size);
  if (!r->region.empty() && !keep)
    std::fprintf(stderr, "[os] the memory kept (%08X-%08X) isn't in MEM1: left out\n", r->region_start,
                 r->region_end);
  const gekko::u32 p = ctx.gpr[3];
  const gekko::u32 fields[7] = {1, r->reset_code, 0, keep ? r->region_start : 0u, keep ? r->region_end : 0u, 1, 0};
  for (int i = 0; i < 7; ++i) write_be32(base, p + 4 * i, fields[i]);
  if (keep) std::copy(r->region.begin(), r->region.end(), base + r->region_start);
}

// memcpy(dst, src, n): the game's is a byte loop with memmove's rule for
// overlaps (forward when src >= dst), and recompiled it costs a few
// nanoseconds a byte: loading screens copy megabytes with it. Copies within
// MEM1 are made natively; the rest (and the odd overlap of the cached and
// uncached views, where the byte loop's direction differs from memmove's)
// go through the original.
PPC_FUNC(memcpy) {
  const gekko::u32 dst = ctx.gpr[3], src = ctx.gpr[4], n = ctx.gpr[5];
  gekko::u8* d = ram(base, dst, n);
  const gekko::u8* s = ram(base, src, n);
  const gekko::u32 pd = dst & 0x0FFFFFFF, ps = src & 0x0FFFFFFF;
  const bool overlap = pd < ps + n && ps < pd + n;
  if (n == 0 || !d || !s || (overlap && (src >= dst) != (ps >= pd))) {
    __imp__memcpy(ctx, base);
    return;
  }
  std::memmove(d, s, n);  // r3 (the result) is still dst
}

// memset(dst, c, n), natively for MEM1, as memcpy.
PPC_FUNC(memset) {
  gekko::u8* d = ram(base, ctx.gpr[3], ctx.gpr[5]);
  if (ctx.gpr[5] == 0 || !d) {
    __imp__memset(ctx, base);
    return;
  }
  std::memset(d, static_cast<int>(ctx.gpr[4] & 0xFF), ctx.gpr[5]);
}

// RealMode(func) runs `func` with address translation off. The SDK only uses
// it for Config24MB/Config48MB, which reprogram the BATs for the memory size;
// the memory map is fixed here, so there is nothing to do.
PPC_FUNC(RealMode) {}

}  // namespace guest
#endif  // OPENGP_SDK_HLE_NO_GUEST_OVERRIDES

namespace sdk_hle {

void invalidate_fst_cache() { g_fst_cache.invalidate(); }

void convert_path_to_entrynum_linear(ppc::Context& ctx, ppc::u8* base, const DvdFs& fs, GuestFunc original) {
  using gekko::u32;
  using gekko::u8;
  bool ok = true;  // every read was in MEM1 (else: the original, which reads as the game would)
  auto byte = [&](u32 address) -> u8 {
    const u8* p = ram(base, address, 1);
    if (!p) ok = false;
    return p ? *p : 0;
  };
  auto word = [&](u32 address) -> u32 {
    const u8* p = ram(base, address, 4);
    if (!p) ok = false;
    return p ? read_be32(p) : 0;
  };
  const u32 sda = ctx.gpr[13];
  const u8* table = ram(base, fs.tolower_table, 256);
  const u32 long_names = word(sda + static_cast<u32>(fs.long_file_names));
  if (!table || !ok || long_names == 0) {  // 8.3 names: the checks
    original(ctx, base);
    return;
  }
  const u32 entries = word(sda + static_cast<u32>(fs.fst_start));
  const u32 strings = word(sda + static_cast<u32>(fs.fst_string_start));
  // tolower(), as the game calls it: with the character sign-extended, so
  // 0xFF is EOF (-1).
  auto lower = [&](u8 c) { return c == 0xFF ? -1 : static_cast<int>(table[c]); };

  auto lookup = [&]() -> u32 {
    u32 p = ctx.gpr[3];
    u32 dir = word(sda + static_cast<u32>(fs.current_directory));
    for (;;) {
      if (!ok) return 0;
      const u8 c = byte(p);
      if (c == 0) return dir;
      if (c == '/') {  // from the root
        dir = 0;
        ++p;
        continue;
      }
      if (c == '.') {
        const u8 c1 = byte(p + 1);
        if (c1 == '.') {
          const u8 c2 = byte(p + 2);
          if (c2 == '/') {  // the parent
            dir = word(entries + 12 * dir + 4);
            p += 3;
            continue;
          }
          if (c2 == 0) return word(entries + 12 * dir + 4);
        } else if (c1 == '/') {
          p += 2;
          continue;
        } else if (c1 == 0) {
          return dir;
        }
      }
      // The next name in the path, and whether a directory must match it.
      u32 end = p;
      while (ok && byte(end) != 0 && byte(end) != '/') ++end;
      const bool want_dir = byte(end) != 0;
      // The directory's entries; a subdirectory's are skipped as a whole.
      const u32 dir_end = word(entries + 12 * dir + 8);
      u32 i = dir + 1;
      for (; ok && i < dir_end;) {
        const u32 w0 = word(entries + 12 * i);
        const bool is_dir = (w0 & 0xFF000000) != 0;
        if (is_dir || !want_dir) {
          u32 s = strings + (w0 & 0x00FFFFFF), q = p;
          bool same = true;
          for (u8 sc; ok && (sc = byte(s)) != 0; ++s, ++q) {
            if (lower(byte(q)) != lower(sc)) {
              same = false;
              break;
            }
          }
          if (same) {
            const u8 qc = byte(q);
            same = qc == '/' || qc == 0;
          }
          if (same) break;
        }
        i = is_dir ? word(entries + 12 * i + 8) : i + 1;
      }
      if (!ok) return 0;
      if (i >= dir_end) return 0xFFFFFFFF;  // -1: not found
      if (!want_dir) return i;
      dir = i;
      p = end + 1;
    }
  };

  const u32 result = lookup();
  if (!ok) {
    original(ctx, base);
    return;
  }
  verify_convert_path_if_checked(ctx, base, original, result);
  ctx.gpr[3] = result;
}

void convert_path_to_entrynum(ppc::Context& ctx, ppc::u8* base, const DvdFs& fs, GuestFunc original) {
  using gekko::u32;
  using gekko::u8;

  const u32 sda = ctx.gpr[13];
  const u8* table = ram(base, fs.tolower_table, 256);
  const u8* long_ptr = ram(base, sda + static_cast<u32>(fs.long_file_names), 4);
  if (!table || !long_ptr || read_be32(long_ptr) == 0) {
    original(ctx, base);
    return;
  }
  const u8* entries_addr_ptr = ram(base, sda + static_cast<u32>(fs.fst_start), 4);
  const u8* strings_addr_ptr = ram(base, sda + static_cast<u32>(fs.fst_string_start), 4);
  const u8* cur_dir_ptr = ram(base, sda + static_cast<u32>(fs.current_directory), 4);
  if (!entries_addr_ptr || !strings_addr_ptr || !cur_dir_ptr) {
    original(ctx, base);
    return;
  }
  const u32 entries_addr = read_be32(entries_addr_ptr);
  const u32 strings_addr = read_be32(strings_addr_ptr);
  const u32 cur_dir = read_be32(cur_dir_ptr);
  const u8* entries_ptr = ram(base, entries_addr, 12);
  const u8* strings_ptr = ram(base, strings_addr, 1);
  if (!entries_ptr || !strings_ptr) {
    original(ctx, base);
    return;
  }

  const u32 mem1_size = ppc::g_mem1_size;
  if (!g_fst_cache.ensure_valid(base, mem1_size, entries_addr, strings_addr, entries_ptr, strings_ptr, table)) {
    convert_path_to_entrynum_linear(ctx, base, fs, original);
    return;
  }

  u32 result = 0;
  const u32 max_strings_len = mem1_size - (strings_addr & 0x0FFFFFFFu);
  const FstLookupStatus status =
      g_fst_cache.lookup(base, mem1_size, ctx.gpr[3], cur_dir, entries_ptr, strings_ptr, max_strings_len, table,
                         &result);
  if (status == FstLookupStatus::kFallbackOriginal) {
    original(ctx, base);
    return;
  }
  if (status == FstLookupStatus::kFallbackLinear) {
    convert_path_to_entrynum_linear(ctx, base, fs, original);
    return;
  }

  verify_convert_path_if_checked(ctx, base, original, result);
  ctx.gpr[3] = result;
}

bool zlib_inflate_buffer_to_buffer(ppc::Context& ctx, ppc::u8* base, GuestFunc original) {
  using gekko::u32;
  using gekko::u64;
  using gekko::u8;

  if (zlib_hle_disabled()) {
    original(ctx, base);
    return false;
  }

  const u32 src = ctx.gpr[3];
  const u32 dst = ctx.gpr[4];
  const u32 src_size = ctx.gpr[5];

  if (src_size <= 8 || src_size > ppc::g_mem1_size) {
    original(ctx, base);
    return false;
  }
  const u8* s = ram(base, src, src_size);
  if (!s) {
    original(ctx, base);
    return false;
  }

  // Compressed .tpl buffers start with a 4-byte little-endian uncompressed size
  // followed by 4 reserved bytes and then the RFC 1950 zlib stream at src + 8.
  const u32 expected_size =
      u32{s[0]} | (u32{s[1]} << 8) | (u32{s[2]} << 16) | (u32{s[3]} << 24);
  if (expected_size == 0 || expected_size > ppc::g_mem1_size) {
    original(ctx, base);
    return false;
  }
  u8* d = ram(base, dst, expected_size);
  if (!d) {
    original(ctx, base);
    return false;
  }

  // Reject any physical overlap between cached/uncached views of src and dst.
  const u32 ps = src & 0x0FFFFFFFu;
  const u32 pd = dst & 0x0FFFFFFFu;
  if (u64{pd} < u64{ps} + src_size && u64{ps} < u64{pd} + expected_size) {
    original(ctx, base);
    return false;
  }

  std::size_t out_size = 0;
  if (!os::zlib_inflate(s + 8, src_size - 8, d, expected_size, &out_size)) {
    original(ctx, base);
    return false;
  }

  if (check_hle_enabled()) {
    std::vector<u8> native_out(d, d + out_size);
    std::memset(d, 0xA5, out_size);
    ppc::Context copy = ctx;
    original(copy, base);
    if (copy.gpr[3] != dst || (out_size > 0 && std::memcmp(d, native_out.data(), out_size) != 0)) {
      std::fprintf(stderr,
                   "[hle] ZlibInflate_BufferToBuffer(src=%08X, dst=%08X, size=%u): "
                   "native=%08X (%zu bytes), recompiled=%08X\n",
                   src, dst, src_size, dst, out_size, copy.gpr[3]);
    }
  }

  ctx.gpr[3] = dst;
  return true;
}

}  // namespace sdk_hle
