// SPDX-License-Identifier: GPL-3.0-or-later
//
// Based on Dolphin's Boot_BS2Emu.cpp (CBoot::EmulatedBS2_GC, SetupGCMemory,
// RunApploader), Copyright Dolphin Emulator Project, GPL-2.0-or-later.

#include "os/boot.h"

#include <cstdlib>
#include <cstring>
#include <ctime>
#include <vector>

#include "disc/sha1.h"
#include "ppc/interpreter.h"
#include "ppc/memory.h"
#include "ppc/ops.h"
#include "ppc/timebase.h"

namespace os {

namespace {

using ppc::load_be;
using ppc::store_be;

constexpr u32 kApploaderOffset = 0x2440;  // on disc
constexpr u32 kApploaderLoad = 0x81200000;
constexpr u32 kApploaderFuncs = 0x80003100;  // where the entry writes init/main/close pointers
constexpr u32 kApploaderReport = 0x81300000;  // report callback (a blr)
constexpr u32 kApploaderArgs = 0x81300004;    // main's three out-parameters
constexpr u32 kConsoleTypeLatestDevkit = 0x10000006;

constexpr u32 kBi2Offset = 0x440;
constexpr u32 kBi2Size = 0x2000;
constexpr u32 kDolHeaderSize = 0x100;
constexpr u32 kDolSections = 18;

// Verified Nintendo SDK 2004/01/01 apploader signature (header + body SHA-1).
// Any disc whose apploader does not match falls back to the PPC interpreter.
constexpr char kStdApploaderDate[11] = "2004/01/01";
constexpr u32 kStdApploaderEntry = 0x812002A4;
constexpr u32 kStdApploaderSize = 0x18A0;
constexpr u32 kStdApploaderTrailer = 0x11648;
constexpr disc::Sha1Digest kStdApploaderSha1 = {
    0x88, 0x34, 0x94, 0x7c, 0x1d, 0x86, 0x7d, 0xae, 0xfa, 0xe8,
    0xfa, 0x46, 0xe5, 0xbb, 0x99, 0xe9, 0x6a, 0x16, 0x98, 0xa0,
};

bool interp_boot_forced() {
  const char* env = std::getenv("OPENGP_INTERP_BOOT");
  return env && *env && *env != '0';
}

// Byte-exact native equivalent of the verified 2004/01/01 Nintendo apploader:
// loads bi2, zeroes BSS, loads main.dol sections, loads the 32-byte-rounded
// FST, and writes the exact low-memory boot globals. Returns false without
// modifying RAM if any precondition is unusual, letting the caller fall back
// to running the apploader in the interpreter.
bool try_fast_boot_disc(const disc::Image& disc, u8* base, u32 mem1_size, ppc::Context& ctx, BootResult* result) {
  u8 boot_info[0x10];
  if (!disc.read(0x420, boot_info, sizeof(boot_info))) return false;
  const u32 dol_off = load_be<u32>(boot_info + 0x00);
  const u32 fst_off = load_be<u32>(boot_info + 0x04);
  const u32 fst_size = load_be<u32>(boot_info + 0x08);
  const u32 fst_max = load_be<u32>(boot_info + 0x0C);

  u8 bi2_hdr[0x20];
  if (!disc.read(kBi2Offset, bi2_hdr, sizeof(bi2_hdr))) return false;
  const u32 dbg_monitor_size = load_be<u32>(bi2_hdr + 0x00);
  const u32 sim_mem_size = load_be<u32>(bi2_hdr + 0x04);
  if (dbg_monitor_size != 0 || sim_mem_size != mem1_size) return false;
  if (mem1_size < ppc::MEM1_SIZE_GAMECUBE || (mem1_size & 31u) != 0) return false;

  if (dol_off == 0 || fst_off == 0 || fst_size == 0 || fst_max < fst_size) return false;
  const u64 fst_len_aligned64 = (u64{fst_size} + 31u) & ~u64{31};
  const u64 fst_max_aligned64 = (u64{fst_max} + 31u) & ~u64{31};
  if (fst_max_aligned64 + kBi2Size + 0x3100 > mem1_size) return false;
  const u32 fst_len_aligned = static_cast<u32>(fst_len_aligned64);
  const u32 fst_max_aligned = static_cast<u32>(fst_max_aligned64);

  const u32 mem1_end = ppc::MEM1_CACHED + mem1_size;
  const u32 fst_addr = mem1_end - fst_max_aligned;
  const u32 bi2_addr = fst_addr - kBi2Size;
  if (bi2_addr < 0x80003100u || bi2_addr >= fst_addr) return false;
  if (u64{fst_addr} + fst_len_aligned > mem1_end) return false;
  if (u64{kBi2Offset} + kBi2Size > disc.size()) return false;
  if (u64{fst_off} + fst_len_aligned > disc.size()) return false;
  if (u64{dol_off} + kDolHeaderSize > disc.size()) return false;

  u8 dol_hdr[kDolHeaderSize];
  if (!disc.read(dol_off, dol_hdr, sizeof(dol_hdr))) return false;

  struct DolSection {
    u32 off, addr, size;
  };
  DolSection sections[kDolSections];
  u32 section_count = 0;
  u64 total_loaded64 = fst_len_aligned;

  auto fits_dol_region = [&](u32 addr, u32 len) -> bool {
    if ((addr >> 28) != 0x8 || addr < 0x80003100u) return false;
    if (u64{addr} + len > bi2_addr) return false;
    return ppc::GuestMemory::host_pointer(base, addr, mem1_size, len) != nullptr;
  };

  for (u32 i = 0; i < kDolSections; ++i) {
    const u32 sec_off = load_be<u32>(dol_hdr + 0x00 + 4 * i);
    const u32 sec_addr = load_be<u32>(dol_hdr + 0x48 + 4 * i);
    const u32 sec_len = load_be<u32>(dol_hdr + 0x90 + 4 * i);
    if (sec_len == 0) continue;
    if ((sec_len & 31u) != 0 || (sec_off & 31u) != 0) return false;
    if (u64{dol_off} + sec_off + sec_len > disc.size()) return false;
    if (!fits_dol_region(sec_addr, sec_len)) return false;
    sections[section_count++] = {sec_off, sec_addr, sec_len};
    total_loaded64 += sec_len;
  }
  if (total_loaded64 > 0xFFFFFFFFu) return false;

  const u32 bss_addr = load_be<u32>(dol_hdr + 0xD8);
  const u32 bss_size = load_be<u32>(dol_hdr + 0xDC);
  const u32 dol_entry = load_be<u32>(dol_hdr + 0xE0);
  if (bss_size != 0 && !fits_dol_region(bss_addr, bss_size)) return false;
  if ((dol_entry >> 28) != 0x8 || (dol_entry & 3u) != 0) return false;

  if (!disc.read(kBi2Offset, base + bi2_addr, kBi2Size)) return false;
  if (bss_size != 0) std::memset(base + bss_addr, 0, bss_size);
  for (u32 i = 0; i < section_count; ++i) {
    if (!disc.read(u64{dol_off} + sections[i].off, base + sections[i].addr, sections[i].size)) return false;
  }
  if (!disc.read(fst_off, base + fst_addr, fst_len_aligned)) return false;

  store_be<u32>(base + 0x80000024, 1);
  store_be<u32>(base + 0x80000030, 0);
  store_be<u32>(base + 0x80000034, fst_addr);
  store_be<u32>(base + 0x80000038, fst_addr);
  store_be<u32>(base + 0x8000003C, fst_max);
  store_be<u32>(base + 0x800000E8, 0);
  store_be<u32>(base + 0x800000EC, mem1_end);
  store_be<u32>(base + 0x800000F0, mem1_size);
  store_be<u32>(base + 0x800000F4, bi2_addr);
  store_be<u32>(base + 0x800030D4, static_cast<u32>(total_loaded64));
  store_be<u16>(base + 0x800030E4, 0);

  ctx.gpr[3] = dol_entry;
  ctx.lr = 0;
  if (result) {
    result->entry_point = dol_entry;
    result->fst_address = fst_addr;
    result->arena_lo = 0;
    result->arena_hi = fst_addr;
    result->bi2_address = bi2_addr;
  }
  return true;
}

// Runs one apploader function in the interpreter until it returns.
void run_function(ppc::Context& ctx, u8* base, u32 address) {
  ctx.lr = 0;  // return sentinel
  ppc::interpret(ctx, base, address);
}

}  // namespace

u64 boot_time_base() { return ppc::local_seconds_since_2000() * ppc::kTimebaseHz; }

bool boot_disc(const disc::Image& disc, u8* base, u32 mem1_size, ppc::Context& ctx, BootResult* result,
               std::string* error) {
  auto fail = [&](const std::string& msg) {
    if (error) *error = msg;
    return false;
  };

  // CPU state the IPL leaves (Dolphin SetupMSR / SetupHID; BATs are implicit).
  ppc::reset_context(ctx);

  // Low-memory boot globals (Dolphin SetupGCMemory). The first 0x20 bytes of
  // the disc header (game ID, maker, disc number, version, streaming) go to 0x80000000.
  u8 header[0x20];
  disc.read(0, header, sizeof(header));
  std::memcpy(base + 0x80000000, header, sizeof(header));
  store_be<u32>(base + 0x80000020, 0x0D15EA5E);  // booted from the boot ROM
  store_be<u32>(base + 0x80000028, mem1_size);   // physical memory size
  store_be<u32>(base + 0x8000002C, kConsoleTypeLatestDevkit);
  store_be<u32>(base + 0x800000CC, 0);            // video mode: NTSC (Triforce is always NTSC)
  store_be<u32>(base + 0x800000D0, 0x01000000);   // ARAM size: 16 MiB
  store_be<u32>(base + 0x800000F8, 0x09A7EC80);   // bus clock: 162 MHz
  store_be<u32>(base + 0x800000FC, 0x1CF7C580);   // CPU clock: 486 MHz
  store_be<u32>(base + 0x80000300, 0x4C000064);   // default DSI handler: rfi
  store_be<u32>(base + 0x80000800, 0x4C000064);   // default FPU handler: rfi
  store_be<u32>(base + 0x80000C00, 0x4C000064);   // default syscall handler: rfi
  // System time = time base + this: none, as the time base already has the
  // date (see boot_time_base()).
  store_be<u64>(base + 0x800030D8, 0);

  // Registers the IPL leaves for the apploader (NTSC values).
  ctx.gpr[1] = 0x81566550;
  ctx.gpr[2] = 0x81465CC0;
  ctx.gpr[13] = 0x81465320;

  // Load the apploader: header at 0x2440 (date 0x00, entry 0x10, size 0x14, trailer 0x18), code at +0x20.
  u8 app_hdr[0x20];
  disc.read(kApploaderOffset, app_hdr, sizeof(app_hdr));
  const u32 entry = load_be<u32>(app_hdr + 0x10);
  const u32 size = load_be<u32>(app_hdr + 0x14);
  const u32 trailer = load_be<u32>(app_hdr + 0x18);
  if (entry == 0xFFFFFFFF || u64{size} + trailer > 0x100000 || (entry >> 28) != 0x8)
    return fail("invalid apploader header (corrupt image?)");
  std::vector<u8> apploader(size + trailer);
  disc.read(kApploaderOffset + 0x20, apploader.data(), apploader.size());

  if (!interp_boot_forced() && entry == kStdApploaderEntry && size == kStdApploaderSize &&
      trailer == kStdApploaderTrailer && std::memcmp(app_hdr, kStdApploaderDate, sizeof(kStdApploaderDate)) == 0 &&
      disc::sha1(apploader.data(), apploader.size()) == kStdApploaderSha1 &&
      try_fast_boot_disc(disc, base, mem1_size, ctx, result)) {
    return true;
  }

  std::memcpy(base + kApploaderLoad, apploader.data(), apploader.size());

  // The apploader is plain PowerPC code; run it in the interpreter the way
  // the IPL calls it: entry() fills in pointers to init/main/close.
  ctx.gpr[3] = kApploaderFuncs + 0;
  ctx.gpr[4] = kApploaderFuncs + 4;
  ctx.gpr[5] = kApploaderFuncs + 8;
  run_function(ctx, base, entry);
  const u32 app_init = load_be<u32>(base + kApploaderFuncs + 0);
  const u32 app_main = load_be<u32>(base + kApploaderFuncs + 4);
  const u32 app_close = load_be<u32>(base + kApploaderFuncs + 8);

  // init(report): the report callback is a blr.
  store_be<u32>(base + kApploaderReport, 0x4E800020);
  ctx.gpr[3] = kApploaderReport;
  run_function(ctx, base, app_init);

  // main(&dst, &length, &offset) returns 1 while there is something to read.
  for (int guard = 0; guard < 4096; ++guard) {
    ctx.gpr[3] = kApploaderArgs + 0;
    ctx.gpr[4] = kApploaderArgs + 4;
    ctx.gpr[5] = kApploaderArgs + 8;
    run_function(ctx, base, app_main);
    if (ctx.gpr[3] == 0) break;
    const u32 dst = load_be<u32>(base + kApploaderArgs + 0);
    const u32 length = load_be<u32>(base + kApploaderArgs + 4);
    const u32 offset = load_be<u32>(base + kApploaderArgs + 8);
    u8* host = ppc::GuestMemory::host_pointer(base, dst, mem1_size, length);
    if (!host) return fail("apploader asked to load outside RAM");
    disc.read(offset, host, length);
  }

  run_function(ctx, base, app_close);
  if (result) {
    result->entry_point = ctx.gpr[3];
    result->fst_address = load_be<u32>(base + 0x80000038);
    result->arena_lo = load_be<u32>(base + 0x80000030);
    result->arena_hi = load_be<u32>(base + 0x80000034);
    result->bi2_address = load_be<u32>(base + 0x800000F4);
  }
  if ((ctx.gpr[3] >> 28) != 0x8) return fail("apploader returned an invalid entry point");
  return true;
}

}  // namespace os
