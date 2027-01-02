// SPDX-License-Identifier: GPL-3.0-or-later
//
// Core runtime regression, stress, and parity tests for:
//   - os::ThreadManager (deliver, nested exceptions, ExceptionReturn, hand_off,
//     per-thread wakeups, retirement, global SR/SPR propagation)
//   - hw::Hardware (waiter-guarded interrupt wakeups, indexed min-heap timers,
//     O(1) device<T>() cache, O(1) MMIO dispatch table & fallback, clock rate
//     round-trips, aligned/unaligned gather-pipe bursts & wrap)
//   - os::boot_disc (custom apploader interpreter fallback & invalid headers)

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "disc/disc.h"
#include "hw/ai.h"
#include "hw/hardware.h"
#include "hw/vi.h"
#include "os/boot.h"
#include "os/threads.h"
#include "ppc/dispatch.h"
#include "ppc/hooks.h"
#include "ppc/memory.h"
#include "ppc/ops.h"
#include "test_temp.h"

using namespace gekko;
using namespace std::chrono_literals;

namespace {

constexpr u32 kOsCurrentContext = 0x800000D4;
constexpr u32 kOsExceptionTable = 0x80003000;
constexpr u32 kCtxGpr = 0x000;
constexpr u32 kCtxLr = 0x084;
constexpr u32 kCtxSrr0 = 0x198;
constexpr u32 kCtxSrr1 = 0x19C;
constexpr u32 kCtxState = 0x1A2;
constexpr u32 kThreadState = 0x2C8;
constexpr u16 kThreadMoribund = 8;

constexpr u32 kMsrEe = 0x8000;

void w32(u8* base, u32 addr, u32 v) { ppc::store_be<u32>(base + addr, v); }
void w16(u8* base, u32 addr, u16 v) { ppc::store_be<u16>(base + addr, v); }
u32 r32(u8* base, u32 addr) { return ppc::load_be<u32>(base + addr); }

void init_guest_context(u8* base, u32 ctx_addr, u32 entry, u32 sp, u32 lr, u32 msr = 0x0000A032) {
  std::memset(base + ctx_addr, 0, 0x300);
  w32(base, ctx_addr + kCtxGpr + 4, sp);
  w32(base, ctx_addr + kCtxLr, lr);
  w32(base, ctx_addr + kCtxSrr0, entry);
  w32(base, ctx_addr + kCtxSrr1, msr);
  w16(base, ctx_addr + kCtxState, 0);
  w16(base, ctx_addr + kThreadState, 1);
}

struct RuntimeRig {
  ppc::GuestMemory memory;
  std::unique_ptr<hw::Hardware> hw;

  RuntimeRig() {
    ppc::reset_hooks();
    ppc::g_functions.clear();
    REQUIRE(memory.init(ppc::MEM1_SIZE_GAMECUBE));
    hw = std::make_unique<hw::Hardware>(memory.base(), memory.mem1_size());
    hw->start();
  }
  ~RuntimeRig() {
    hw->set_paused(false);
    hw->stop();
    ppc::g_functions.clear();
    ppc::reset_hooks();
  }
};

// Simple PPC instruction encoders for synthetic custom-apploader tests.
constexpr u32 ppc_addi(u32 rd, u32 ra, s16 imm) {
  return (14u << 26) | (rd << 21) | (ra << 16) | static_cast<u16>(imm);
}
constexpr u32 ppc_addis(u32 rd, u32 ra, s16 imm) {
  return (15u << 26) | (rd << 21) | (ra << 16) | static_cast<u16>(imm);
}
constexpr u32 ppc_ori(u32 ra, u32 rs, u16 imm) { return (24u << 26) | (rs << 21) | (ra << 16) | imm; }
constexpr u32 ppc_lwz(u32 rd, u32 ra, s16 d) { return (32u << 26) | (rd << 21) | (ra << 16) | static_cast<u16>(d); }
constexpr u32 ppc_stw(u32 rs, u32 ra, s16 d) { return (36u << 26) | (rs << 21) | (ra << 16) | static_cast<u16>(d); }
constexpr u32 ppc_cmpwi(u32 ra, s16 imm) { return (11u << 26) | (ra << 16) | static_cast<u16>(imm); }
constexpr u32 ppc_bne(s16 bd_bytes) { return (16u << 26) | (4u << 21) | (2u << 16) | (static_cast<u16>(bd_bytes) & 0xFFFCu); }
constexpr u32 ppc_blr() { return 0x4E800020u; }

void put_be32_vec(std::vector<u8>& v, std::size_t off, u32 val) {
  v[off + 0] = static_cast<u8>(val >> 24);
  v[off + 1] = static_cast<u8>(val >> 16);
  v[off + 2] = static_cast<u8>(val >> 8);
  v[off + 3] = static_cast<u8>(val);
}

bool write_bytes(const std::filesystem::path& path, const std::vector<u8>& bytes) {
  std::FILE* f = std::fopen(path.string().c_str(), "wb");
  if (!f) return false;
  const bool ok = std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
  std::fclose(f);
  return ok;
}

// Helper devices for MMIO / device<T>() tests.
class TaggedDevice : public hw::Device {
 public:
  TaggedDevice(hw::Hardware& hw, u32 tag, const char* name) : Device(hw), tag_(tag), name_(name) {}
  void before_read() override { ++before_reads_; }
  u32 read(u32 offset, u32 size) override {
    last_read_offset_ = offset;
    last_read_size_ = size;
    return tag_ ^ offset;
  }
  void write(u32 offset, u32 value, u32 size) override {
    last_write_offset_ = offset;
    last_write_value_ = value;
    last_write_size_ = size;
  }
  const char* name() const override { return name_; }

  u32 tag() const { return tag_; }
  u32 before_reads() const { return before_reads_; }
  u32 last_read_offset() const { return last_read_offset_; }
  u32 last_write_offset() const { return last_write_offset_; }
  u32 last_write_value() const { return last_write_value_; }
  u32 last_write_size() const { return last_write_size_; }

 private:
  u32 tag_;
  const char* name_;
  u32 before_reads_ = 0;
  u32 last_read_offset_ = 0;
  u32 last_read_size_ = 0;
  u32 last_write_offset_ = 0;
  u32 last_write_value_ = 0;
  u32 last_write_size_ = 0;
};

class AltDeviceA : public TaggedDevice {
 public:
  using TaggedDevice::TaggedDevice;
};

class AltDeviceB : public TaggedDevice {
 public:
  using TaggedDevice::TaggedDevice;
};

}  // namespace

// ============================================================================
// 1. ThreadManager::deliver() — per-thread restore, global persistence, nesting
// ============================================================================

namespace deliver_test {

hw::Hardware* g_hw = nullptr;
bool g_inner_ran = false;
bool g_outer_saw_inner_global = false;
bool g_outer_per_thread_restored = false;
bool g_worker_ran_from_exc = false;
constexpr u32 kMainCtx = 0x80010000;
constexpr u32 kWorkerCtx = 0x80010400;

void fill_sentinel_per_thread(ppc::Context& c, u32 seed) {
  for (u32 i = 0; i < 32; ++i) c.gpr[i] = seed + i * 0x01010101u;
  for (u32 i = 0; i < 32; ++i) {
    // Non-canonical NaN bit patterns to verify raw bit-pattern preservation.
    c.fpr[i].ps0 = 0x7FF8000000000000ULL | (u64{seed} << 8) | i;
    c.fpr[i].ps1 = 0xFFF8000000000000ULL | (u64{seed ^ 0x55u} << 8) | i;
  }
  c.cr = 0xA5C3F019u ^ seed;
  c.lr = 0x80012344u ^ (seed & ~3u);
  c.ctr = 0x13572468u ^ seed;
  c.xer_so = 1;
  c.xer_ov = 0;
  c.xer_ca = 1;
  c.xer_bc = 0x1234u;
  c.fpscr = 0x82004007u;
  c.msr = 0x0000A032u;  // EE enabled
  c.pc = 0x80054320u;
  c.reserve_addr = 0x80088000u;
  c.reserve = true;
  c.exception_return = false;
  for (u32 i = 0; i < 8; ++i) c.spr[ppc::spr::GQR0 + i] = 0x00050006u + i;
  c.spr[ppc::spr::SRR0] = 0x80099990u;
  c.spr[ppc::spr::SRR1] = 0x0000B032u;
}

void clobber_all_per_thread(ppc::Context& c, u32 salt) {
  for (u32 i = 0; i < 32; ++i) c.gpr[i] = 0xDEAD0000u + salt + i;
  for (u32 i = 0; i < 32; ++i) {
    c.fpr[i].ps0 = 0x1111111100000000ULL + salt + i;
    c.fpr[i].ps1 = 0x2222222200000000ULL + salt + i;
  }
  c.cr = 0x11223344u ^ salt;
  c.lr = 0x80000004u;
  c.ctr = 0x99887766u;
  c.xer_so = 0;
  c.xer_ov = 1;
  c.xer_ca = 0;
  c.xer_bc = 0x0055u;
  c.fpscr = 0x00000001u;
  c.pc = 0x80001110u;
  c.reserve_addr = 0x80000000u;
  c.reserve = false;
  for (u32 i = 0; i < 8; ++i) c.spr[ppc::spr::GQR0 + i] = 0xCAFE0000u + i;
  c.spr[ppc::spr::SRR0] = 0x80001234u;
  c.spr[ppc::spr::SRR1] = 0x00000000u;
}

void simple_handler(ppc::Context& ctx, u8*) {
  // Acknowledge the external interrupt.
  g_hw->set_interrupt(hw::INT_DI, false);
  // Clobber every per-thread field.
  const u32 cur = ctx.gpr[4];
  clobber_all_per_thread(ctx, 0x100);
  // Mutate global SPRs in every contiguous range and SRs.
  ctx.spr[0] = 0x1111AAAAu;
  ctx.spr[25] = 0x2222BBBBu;
  ctx.spr[28] = 0x3333CCCCu;
  ctx.spr[272] = 0x4444DDDDu;  // SPRG0
  ctx.spr[911] = 0x5555EEEEu;
  ctx.spr[920] = 0x6666FFFFu;  // HID2
  ctx.spr[ppc::spr::HID0] = 0x77771111u;
  ctx.spr[1023] = 0x88882222u;
  for (u32 i = 0; i < 16; ++i) ctx.sr[i] = 0x90000000u + i;
  // Simulate SDK's OSLoadContext(interrupted_ctx).
  os::g_threads->load_context(ctx, cur);
  CHECK(ctx.exception_return);
}

void nested_inner_handler(ppc::Context& ctx, u8*) {
  g_inner_ran = true;
  const u32 cur = ctx.gpr[4];
  clobber_all_per_thread(ctx, 0x200);
  ctx.spr[273] = 0x1234ABCDu;  // SPRG1
  ctx.sr[7] = 0x77777777u;
  os::g_threads->load_context(ctx, cur);
}

void nested_outer_handler(ppc::Context& ctx, u8*) {
  g_hw->set_interrupt(hw::INT_DI, false);
  const u32 cur = ctx.gpr[4];
  // Put distinct per-thread markers in the outer handler before triggering nested exception.
  ctx.gpr[20] = 0x007E0001u;
  ctx.fpr[5].ps0 = 0x7FF8AABBCCDD0005ULL;
  ctx.spr[ppc::spr::GQR0 + 3] = 0x00030003u;
  ctx.spr[272] = 0x007E0002u;  // SPRG0 (global)

  // Re-enable MSR[EE] and deliver a nested decrementer exception!
  ctx.msr |= kMsrEe;
  g_hw->set_decrementer(0);
  for (int i = 0; i < 1000 && !ppc::g_interrupt_pending.load(std::memory_order_acquire); ++i) {
    std::this_thread::sleep_for(100us);
  }
  os::g_threads->service_interrupts(ctx);

  // Outer handler must observe inner's global SPR/SR mutations AND its own per-thread state intact!
  g_outer_saw_inner_global = (ctx.spr[273] == 0x1234ABCDu && ctx.sr[7] == 0x77777777u);
  g_outer_per_thread_restored = (ctx.gpr[20] == 0x007E0001u && ctx.fpr[5].ps0 == 0x7FF8AABBCCDD0005ULL &&
                                 ctx.spr[ppc::spr::GQR0 + 3] == 0x00030003u && !ctx.exception_return);

  clobber_all_per_thread(ctx, 0x300);
  os::g_threads->load_context(ctx, cur);
}

void switch_worker(ppc::Context& ctx, u8*) {
  g_worker_ran_from_exc = true;
  // Mutate global SPRs/SRs on the other guest thread, plus local GQR/SRR that must NOT leak back.
  ctx.spr[274] = 0xBEEFCAFEu;  // SPRG2
  ctx.sr[12] = 0xC0DEC0DEu;
  ctx.spr[ppc::spr::GQR0 + 2] = 0x99999999u;
  ctx.spr[ppc::spr::SRR0] = 0x80077777u;
  // Mark worker moribund and switch back to the interrupted context.
  os::g_threads->on_save_context(ctx, kWorkerCtx);
  os::g_threads->load_context(ctx, kMainCtx);
}

void switching_exc_handler(ppc::Context& ctx, u8*) {
  g_hw->set_interrupt(hw::INT_DI, false);
  // Switch away from inside the exception handler to kWorkerCtx; when resumed,
  // load_context() must throw ExceptionReturn so the code below never runs.
  os::g_threads->load_context(ctx, kWorkerCtx);
  FAIL("code after switching load_context inside exception handler must not execute");
}

void guest_main_basic(ppc::Context& ctx, u8* base) {
  w32(base, kOsCurrentContext, kMainCtx);
  w32(base, kOsExceptionTable + 4 * static_cast<u32>(hw::Exception::External), 0x80005000);
  ppc::g_hooks.mmio_write(0xCC003004, hw::INT_DI, 4);

  fill_sentinel_per_thread(ctx, 0x42);
  const ppc::Context expected = ctx;

  g_hw->set_interrupt(hw::INT_DI, true);
  os::g_threads->service_interrupts(ctx);

  // Every single per-thread field must be bit-for-bit restored.
  CHECK(std::memcmp(&ctx, &expected, offsetof(ppc::Context, sr)) == 0);
  for (u32 i = 0; i < 8; ++i) CHECK(ctx.spr[ppc::spr::GQR0 + i] == expected.spr[ppc::spr::GQR0 + i]);
  CHECK(ctx.spr[ppc::spr::SRR0] == expected.spr[ppc::spr::SRR0]);
  CHECK(ctx.spr[ppc::spr::SRR1] == expected.spr[ppc::spr::SRR1]);

  // Every global SPR and SR written by the handler must persist!
  CHECK(ctx.spr[0] == 0x1111AAAAu);
  CHECK(ctx.spr[25] == 0x2222BBBBu);
  CHECK(ctx.spr[28] == 0x3333CCCCu);
  CHECK(ctx.spr[272] == 0x4444DDDDu);
  CHECK(ctx.spr[911] == 0x5555EEEEu);
  CHECK(ctx.spr[920] == 0x6666FFFFu);
  CHECK(ctx.spr[ppc::spr::HID0] == 0x77771111u);
  CHECK(ctx.spr[1023] == 0x88882222u);
  for (u32 i = 0; i < 16; ++i) CHECK(ctx.sr[i] == 0x90000000u + i);
  CHECK(os::g_threads->exceptions_delivered() == 1);
  CHECK(os::g_threads->exception_returns() == 0);
}

void guest_main_nested(ppc::Context& ctx, u8* base) {
  g_inner_ran = false;
  g_outer_saw_inner_global = false;
  g_outer_per_thread_restored = false;
  w32(base, kOsCurrentContext, kMainCtx);
  w32(base, kOsExceptionTable + 4 * static_cast<u32>(hw::Exception::External), 0x80005010);
  w32(base, kOsExceptionTable + 4 * static_cast<u32>(hw::Exception::Decrementer), 0x80005014);
  ppc::g_hooks.mmio_write(0xCC003004, hw::INT_DI, 4);

  fill_sentinel_per_thread(ctx, 0x99);
  const ppc::Context expected = ctx;

  g_hw->set_interrupt(hw::INT_DI, true);
  os::g_threads->service_interrupts(ctx);

  CHECK(g_inner_ran);
  CHECK(g_outer_saw_inner_global);
  CHECK(g_outer_per_thread_restored);
  CHECK(std::memcmp(&ctx, &expected, offsetof(ppc::Context, sr)) == 0);
  for (u32 i = 0; i < 8; ++i) CHECK(ctx.spr[ppc::spr::GQR0 + i] == expected.spr[ppc::spr::GQR0 + i]);
  CHECK(ctx.spr[ppc::spr::SRR0] == expected.spr[ppc::spr::SRR0]);
  CHECK(ctx.spr[ppc::spr::SRR1] == expected.spr[ppc::spr::SRR1]);
  CHECK(ctx.spr[272] == 0x007E0002u);
  CHECK(ctx.spr[273] == 0x1234ABCDu);
  CHECK(ctx.sr[7] == 0x77777777u);
  CHECK(os::g_threads->exceptions_delivered() == 2);
}

void guest_main_exc_return(ppc::Context& ctx, u8* base) {
  g_worker_ran_from_exc = false;
  init_guest_context(base, kMainCtx, 0x80005020, 0x80020000, 0);
  init_guest_context(base, kWorkerCtx, 0x80005028, 0x80024000, 0);
  w32(base, kOsCurrentContext, kMainCtx);
  w32(base, kOsExceptionTable + 4 * static_cast<u32>(hw::Exception::External), 0x80005024);
  ppc::g_hooks.mmio_write(0xCC003004, hw::INT_DI, 4);

  fill_sentinel_per_thread(ctx, 0x77);
  const ppc::Context expected = ctx;

  g_hw->set_interrupt(hw::INT_DI, true);
  os::g_threads->service_interrupts(ctx);

  CHECK(g_worker_ran_from_exc);
  CHECK(os::g_threads->exception_returns() == 1);
  // Interrupted thread's per-thread state restored; worker's GQR/SRR did NOT leak; worker's global SPR/SR persisted!
  CHECK(std::memcmp(&ctx, &expected, offsetof(ppc::Context, sr)) == 0);
  for (u32 i = 0; i < 8; ++i) CHECK(ctx.spr[ppc::spr::GQR0 + i] == expected.spr[ppc::spr::GQR0 + i]);
  CHECK(ctx.spr[ppc::spr::SRR0] == expected.spr[ppc::spr::SRR0]);
  CHECK(ctx.spr[ppc::spr::SRR1] == expected.spr[ppc::spr::SRR1]);
  CHECK(ctx.spr[274] == 0xBEEFCAFEu);
  CHECK(ctx.sr[12] == 0xC0DEC0DEu);
}

}  // namespace deliver_test

TEST_CASE("ThreadManager::deliver preserves per-thread state and global SR/SPR updates") {
  RuntimeRig rig;
  deliver_test::g_hw = rig.hw.get();
  ppc::g_functions.add(0x80005000, deliver_test::simple_handler);
  ppc::g_functions.add(0x80005004, deliver_test::guest_main_basic);
  os::ThreadManager tm(*rig.hw, rig.memory.base());
  ppc::Context ctx{};
  ppc::reset_context(ctx);
  tm.run(ctx, 0x80005004);
}

TEST_CASE("ThreadManager::deliver handles nested exceptions cleanly") {
  RuntimeRig rig;
  deliver_test::g_hw = rig.hw.get();
  ppc::g_functions.add(0x80005010, deliver_test::nested_outer_handler);
  ppc::g_functions.add(0x80005014, deliver_test::nested_inner_handler);
  ppc::g_functions.add(0x80005018, deliver_test::guest_main_nested);
  os::ThreadManager tm(*rig.hw, rig.memory.base());
  ppc::Context ctx{};
  ppc::reset_context(ctx);
  tm.run(ctx, 0x80005018);
}

TEST_CASE("ThreadManager::deliver handles thread switch and ExceptionReturn cleanly") {
  RuntimeRig rig;
  deliver_test::g_hw = rig.hw.get();
  ppc::g_functions.add(0x80005020, deliver_test::guest_main_exc_return);
  ppc::g_functions.add(0x80005024, deliver_test::switching_exc_handler);
  ppc::g_functions.add(0x80005028, deliver_test::switch_worker);
  os::ThreadManager tm(*rig.hw, rig.memory.base());
  ppc::Context ctx{};
  ppc::reset_context(ctx);
  tm.run(ctx, 0x80005020);
}

// ============================================================================
// 2. ThreadManager::hand_off() — 16-thread switching, retirement, global copy
// ============================================================================

namespace handoff_test {

constexpr int kWorkers = 15;  // 16 guest threads total (main + 15 workers)
constexpr u32 kMainCtx = 0x80012000;
constexpr u32 kWorkerCtxBase = 0x80012400;
constexpr u32 kWorkerStride = 0x400;

int g_visits[kWorkers];
bool g_spr_checks_ok = true;
int g_retired_runs = 0;

void ring_worker(ppc::Context& ctx, u8*) {
  const u32 idx = ctx.gpr[3];
  const u32 my_ctx = kWorkerCtxBase + idx * kWorkerStride;
  const u32 next_ctx = (idx + 1 < kWorkers) ? (kWorkerCtxBase + (idx + 1) * kWorkerStride) : kMainCtx;
  const u32 my_gqr = 0x10000000u + idx;
  ctx.spr[ppc::spr::GQR0 + 4] = my_gqr;
  ctx.spr[ppc::spr::SRR0] = 0x80000000u + idx;

  for (;;) {
    // Verify global SPRs & SRs propagated from previous thread, and per-thread GQR/SRR intact!
    if (ctx.spr[0] != 0xA0000000u + idx || ctx.spr[25] != 0xB0000000u + idx ||
        ctx.spr[28] != 0xC0000000u + idx || ctx.spr[911] != 0xD0000000u + idx ||
        ctx.spr[920] != 0xE0000000u + idx || ctx.spr[1023] != 0xF0000000u + idx ||
        ctx.sr[idx & 15] != 0x55000000u + idx) {
      g_spr_checks_ok = false;
    }
    if (ctx.spr[ppc::spr::GQR0 + 4] != my_gqr || ctx.spr[ppc::spr::SRR0] != 0x80000000u + idx) {
      g_spr_checks_ok = false;
    }
    ++g_visits[idx];
    // Write next thread's expected global state.
    const u32 next_idx = idx + 1;
    ctx.spr[0] = 0xA0000000u + next_idx;
    ctx.spr[25] = 0xB0000000u + next_idx;
    ctx.spr[28] = 0xC0000000u + next_idx;
    ctx.spr[911] = 0xD0000000u + next_idx;
    ctx.spr[920] = 0xE0000000u + next_idx;
    ctx.spr[1023] = 0xF0000000u + next_idx;
    ctx.sr[next_idx & 15] = 0x55000000u + next_idx;

    os::g_threads->on_save_context(ctx, my_ctx);
    os::g_threads->load_context(ctx, next_ctx);
  }
}

void moribund_worker(ppc::Context& ctx, u8* base) {
  ++g_retired_runs;
  const u32 my_ctx = ctx.gpr[3];
  w16(base, my_ctx + kThreadState, kThreadMoribund);
  os::g_threads->on_save_context(ctx, my_ctx);
  os::g_threads->load_context(ctx, kMainCtx);
  FAIL("moribund worker must unwind via ThreadExit");
}

void stale_owner_worker(ppc::Context& ctx, u8*) {
  ++g_retired_runs;
  const u32 my_ctx = ctx.gpr[3];
  os::g_threads->on_save_context(ctx, my_ctx);
  os::g_threads->load_context(ctx, kMainCtx);
  FAIL("re-created stale owner must unwind via ThreadExit");
}

void guest_main_ring(ppc::Context& ctx, u8* base) {
  std::memset(g_visits, 0, sizeof(g_visits));
  g_spr_checks_ok = true;
  g_retired_runs = 0;

  init_guest_context(base, kMainCtx, 0x80006000, 0x80030000, 0);
  for (int i = 0; i < kWorkers; ++i) {
    const u32 c = kWorkerCtxBase + static_cast<u32>(i) * kWorkerStride;
    init_guest_context(base, c, 0x80006004, 0x80034000 + static_cast<u32>(i) * 0x1000, 0);
    w32(base, c + kCtxGpr + 3 * 4, static_cast<u32>(i));
  }

  constexpr int kRounds = 12;
  for (int r = 0; r < kRounds; ++r) {
    ctx.spr[0] = 0xA0000000u;
    ctx.spr[25] = 0xB0000000u;
    ctx.spr[28] = 0xC0000000u;
    ctx.spr[911] = 0xD0000000u;
    ctx.spr[920] = 0xE0000000u;
    ctx.spr[1023] = 0xF0000000u;
    ctx.sr[0] = 0x55000000u;
    ctx.spr[ppc::spr::GQR0 + 4] = 0x99990000u;

    os::g_threads->on_save_context(ctx, kMainCtx);
    os::g_threads->load_context(ctx, kWorkerCtxBase);

    CHECK(ctx.spr[0] == 0xA0000000u + kWorkers);
    CHECK(ctx.spr[1023] == 0xF0000000u + kWorkers);
    CHECK(ctx.sr[kWorkers & 15] == 0x55000000u + kWorkers);
    CHECK(ctx.spr[ppc::spr::GQR0 + 4] == 0x99990000u);
  }

  CHECK(g_spr_checks_ok);
  for (int i = 0; i < kWorkers; ++i) CHECK(g_visits[i] == kRounds);
  CHECK(os::g_threads->thread_count() == kWorkers + 1);

  // Test moribund exit + stale-owner retirement on a reused context slot.
  constexpr u32 kTempCtx = 0x80019000;
  init_guest_context(base, kTempCtx, 0x80006008, 0x80050000, 0);
  w32(base, kTempCtx + kCtxGpr + 3 * 4, kTempCtx);
  os::g_threads->on_save_context(ctx, kMainCtx);
  os::g_threads->load_context(ctx, kTempCtx);

  // Now spawn a thread that parks normally, then overwrite its context (OSCreateThread)
  // so load_context retires the stale owner via owner.thread->cv.notify_one().
  init_guest_context(base, kTempCtx, 0x8000600C, 0x80052000, 0);
  w32(base, kTempCtx + kCtxGpr + 3 * 4, kTempCtx);
  os::g_threads->on_save_context(ctx, kMainCtx);
  os::g_threads->load_context(ctx, kTempCtx);

  // Recreate kTempCtx with a different entry/SP pointing to moribund_worker.
  init_guest_context(base, kTempCtx, 0x80006008, 0x80054000, 0);
  w32(base, kTempCtx + kCtxGpr + 3 * 4, kTempCtx);
  os::g_threads->on_save_context(ctx, kMainCtx);
  os::g_threads->load_context(ctx, kTempCtx);

  CHECK(g_retired_runs == 3);
}

}  // namespace handoff_test

TEST_CASE("ThreadManager::hand_off switches 16 guest threads with exact global propagation and retirement") {
  RuntimeRig rig;
  ppc::g_functions.add(0x80006000, handoff_test::guest_main_ring);
  ppc::g_functions.add(0x80006004, handoff_test::ring_worker);
  ppc::g_functions.add(0x80006008, handoff_test::moribund_worker);
  ppc::g_functions.add(0x8000600C, handoff_test::stale_owner_worker);
  os::ThreadManager tm(*rig.hw, rig.memory.base());
  ppc::Context ctx{};
  ppc::reset_context(ctx);
  tm.run(ctx, 0x80006000);
}

// ============================================================================
// 3. Hardware: waiter-guarded update_pending(), no lost wakeups under stress
// ============================================================================

TEST_CASE("Hardware waiter-guarded update_pending never loses wakeups under stress") {
  RuntimeRig rig;
  hw::Hardware& h = *rig.hw;
  // Enable INT_EXI in PI mask, clear initial INT_VI.
  ppc::g_hooks.mmio_write(0xCC003000, hw::INT_VI, 4);
  ppc::g_hooks.mmio_write(0xCC003004, hw::INT_EXI, 4);
  REQUIRE_FALSE(ppc::g_interrupt_pending.load(std::memory_order_acquire));

  // No-op redundant set_interrupt keeps pending state exact.
  h.set_interrupt(hw::INT_EXI, false);
  CHECK_FALSE(ppc::g_interrupt_pending.load(std::memory_order_acquire));
  h.set_interrupt(hw::INT_EXI, true);
  CHECK(ppc::g_interrupt_pending.load(std::memory_order_acquire));
  h.set_interrupt(hw::INT_EXI, true);
  CHECK(ppc::g_interrupt_pending.load(std::memory_order_acquire));
  h.set_interrupt(hw::INT_EXI, false);
  CHECK_FALSE(ppc::g_interrupt_pending.load(std::memory_order_acquire));

  // Single waiter + rapid producer wakeup stress (200 rounds).
  // Each wait has a long 2000ms timeout; any lost wakeup would stall 2s and fail the timing check.
  constexpr int kRounds = 200;
  std::atomic<int> round{0};
  std::atomic<bool> done{false};
  std::atomic<int> timeouts{0};

  std::thread producer([&] {
    for (int r = 1; r <= kRounds; ++r) {
      while (round.load(std::memory_order_acquire) < r) std::this_thread::yield();
      std::this_thread::sleep_for(50us);
      h.set_interrupt(hw::INT_EXI, true);
      while (ppc::g_interrupt_pending.load(std::memory_order_acquire) && !done.load(std::memory_order_relaxed)) {
        std::this_thread::yield();
      }
    }
  });

  for (int r = 1; r <= kRounds; ++r) {
    round.store(r, std::memory_order_release);
    const auto t0 = std::chrono::steady_clock::now();
    h.wait_for_interrupt(2000);
    const auto elapsed = std::chrono::steady_clock::now() - t0;
    if (elapsed > 500ms) ++timeouts;
    CHECK(h.take_exception() == hw::Exception::External);
    h.set_interrupt(hw::INT_EXI, false);
  }
  done.store(true, std::memory_order_release);
  producer.join();
  CHECK(timeouts.load() == 0);

  // Multi-waiter stress: 3 threads simultaneously parked in wait_for_interrupt must ALL wake.
  std::atomic<int> ready{0};
  std::atomic<int> woken{0};
  std::vector<std::thread> waiters;
  for (int i = 0; i < 3; ++i) {
    waiters.emplace_back([&] {
      ready.fetch_add(1, std::memory_order_release);
      h.wait_for_interrupt(2000);
      if (ppc::g_interrupt_pending.load(std::memory_order_acquire)) woken.fetch_add(1, std::memory_order_release);
    });
  }
  while (ready.load(std::memory_order_acquire) < 3) std::this_thread::yield();
  std::this_thread::sleep_for(5ms);
  h.set_interrupt(hw::INT_EXI, true);
  for (auto& t : waiters) t.join();
  CHECK(woken.load() == 3);
  h.set_interrupt(hw::INT_EXI, false);
}

// ============================================================================
// 4. Hardware timers: min-heap ordering, FIFO ties, re-entrant cancel/schedule
// ============================================================================

TEST_CASE("Hardware timers preserve ordering, FIFO tie-breaking, re-entrant ops, and 64+ timers") {
  RuntimeRig rig;
  hw::Hardware& h = *rig.hw;
  // Pause so we can populate the heap deterministically before unpausing.
  h.set_paused(true);
  const u64 base_tb = h.timebase();

  std::mutex log_mu;
  std::vector<int> fired;
  auto record = [&](int v) {
    std::lock_guard lk(log_mu);
    fired.push_back(v);
  };

  // 1. Same-timestamp FIFO tie-breaking across 16 events.
  for (int i = 0; i < 16; ++i) {
    h.schedule_at(base_tb + 1000, [&, i] { record(1000 + i); });
  }

  // 2. 64 standing timers in scrambled order, cancelling every 3rd one (root/mid/leaf).
  std::vector<hw::Hardware::EventId> ids(64);
  for (int i = 0; i < 64; ++i) {
    const int rank = (i * 37 + 13) % 64;  // permutation of 0..63
    const u64 when = base_tb + 5000 + static_cast<u64>(rank) * 500;
    ids[static_cast<std::size_t>(rank)] = h.schedule_at(when, [&, rank] { record(2000 + rank); });
  }
  for (int rank = 0; rank < 64; rank += 3) h.cancel(ids[static_cast<std::size_t>(rank)]);
  // Cancelling zero or already-cancelled IDs must be harmless no-ops.
  h.cancel(0);
  h.cancel(ids[0]);
  h.cancel(0xDEADBEEF1234ULL);

  // 3. Re-entrant cancel + schedule_at from inside a timer callback.
  hw::Hardware::EventId victim = 0;
  h.schedule_at(base_tb + 2000, [&] {
    record(1500);
    h.cancel(victim);
    h.schedule_at(base_tb + 3000, [&] { record(1600); });
  });
  victim = h.schedule_at(base_tb + 2500, [&] { record(9999); });  // must be cancelled before firing

  // Expected count: 16 ties + 2 re-entrant (1500, 1600) + 42 surviving standing timers = 60.
  constexpr std::size_t kExpected = 16 + 2 + 42;
  h.set_paused(false);

  for (int i = 0; i < 2000; ++i) {
    {
      std::lock_guard lk(log_mu);
      if (fired.size() >= kExpected) break;
    }
    std::this_thread::sleep_for(1ms);
  }

  std::lock_guard lk(log_mu);
  REQUIRE(fired.size() == kExpected);
  // First 16 must be exact FIFO 1000..1015.
  for (int i = 0; i < 16; ++i) CHECK(fired[static_cast<std::size_t>(i)] == 1000 + i);
  CHECK(fired[16] == 1500);
  CHECK(fired[17] == 1600);
  // Remaining 42 must be strictly ascending non-multiples-of-3 in 2000..2063.
  std::size_t pos = 18;
  for (int rank = 0; rank < 64; ++rank) {
    if (rank % 3 == 0) continue;
    CHECK(fired[pos++] == 2000 + rank);
  }
  CHECK(std::find(fired.begin(), fired.end(), 9999) == fired.end());
}

// ============================================================================
// 5. Hardware: O(1) device<T>() cache & multi-instance / map() invalidation
// ============================================================================

TEST_CASE("Hardware::device<T>() caches per instance, invalidates on map(), and is thread-safe") {
  ppc::GuestMemory mem1, mem2;
  REQUIRE(mem1.init(ppc::MEM1_SIZE_GAMECUBE));
  REQUIRE(mem2.init(ppc::MEM1_SIZE_GAMECUBE));
  hw::Hardware h1(mem1.base(), mem1.mem1_size());
  hw::Hardware h2(mem2.base(), mem2.mem1_size());

  // Unmapped returns nullptr and caches nullptr cleanly.
  CHECK(h1.device<AltDeviceA>() == nullptr);
  CHECK(h1.device<AltDeviceA>() == nullptr);
  CHECK(h2.device<AltDeviceA>() == nullptr);

  // Mapping invalidates the cache on h1 without touching h2.
  auto dev_a1 = std::make_unique<AltDeviceA>(h1, 0x1111, "A1");
  auto* raw_a1 = dev_a1.get();
  h1.map(0x6000, 0x400, std::move(dev_a1));

  auto dev_a2 = std::make_unique<AltDeviceA>(h2, 0x2222, "A2");
  auto* raw_a2 = dev_a2.get();
  h2.map(0x6000, 0x400, std::move(dev_a2));

  auto dev_b1 = std::make_unique<AltDeviceB>(h1, 0x3333, "B1");
  auto* raw_b1 = dev_b1.get();
  h1.map(0x6400, 0x400, std::move(dev_b1));

  CHECK(h1.device<AltDeviceA>() == raw_a1);
  CHECK(h1.device<const AltDeviceA>() == raw_a1);
  CHECK(h2.device<AltDeviceA>() == raw_a2);
  CHECK(h1.device<AltDeviceB>() == raw_b1);
  CHECK(h2.device<AltDeviceB>() == nullptr);

  // Concurrent reads from multiple threads (TSan check).
  std::atomic<bool> ok{true};
  std::vector<std::thread> readers;
  for (int i = 0; i < 4; ++i) {
    readers.emplace_back([&] {
      for (int j = 0; j < 20000; ++j) {
        if (h1.device<AltDeviceA>() != raw_a1) ok = false;
        if (h1.device<AltDeviceB>() != raw_b1) ok = false;
        if (h2.device<AltDeviceA>() != raw_a2) ok = false;
        if (h2.device<AltDeviceB>() != nullptr) ok = false;
      }
    });
  }
  for (auto& t : readers) t.join();
  CHECK(ok.load());
}

// ============================================================================
// 6. Hardware: O(1) MMIO dispatch table, sub-1KiB bounds, overlap fallback
// ============================================================================

TEST_CASE("Hardware MMIO table matches bounds, unmapped gaps, shared-slot fallback, and EFB") {
  RuntimeRig rig;
  hw::Hardware& h = *rig.hw;

  auto d1 = std::make_unique<TaggedDevice>(h, 0xAA000000u, "D1");
  auto* p1 = d1.get();
  h.map(0x6800, 0x0400, std::move(d1));

  // Sub-1KiB bounds inside PI's slot (PI is [0x3000, 0x3100)):
  CHECK(ppc::g_hooks.mmio_read(0xCC00302C, 4) == 0x246500B1u);  // Flipper rev C
  CHECK(ppc::g_hooks.mmio_read(0xCC003100, 4) == 0u);           // unmapped gap in same 1 KiB slot
  CHECK(ppc::g_hooks.mmio_read(0xCC007000, 4) == 0u);           // empty slot

  // Direct O(1) slot hit (read + before_read + write).
  CHECK(ppc::g_hooks.mmio_read(0xCC006814, 4) == (0xAA000000u ^ 0x14u));
  CHECK(p1->before_reads() == 1);
  CHECK(p1->last_read_offset() == 0x14u);
  ppc::g_hooks.mmio_write(0xCC006820, 0x12345678u, 4);
  CHECK(p1->last_write_offset() == 0x20u);
  CHECK(p1->last_write_value() == 0x12345678u);

  // Shared 1 KiB slot fallback: map a second device at [0x3100, 0x3200) inside PI's slot 12,
  // plus an overlapping mapping at [0x3180, 0x3280) to verify first-match precedence!
  auto d2 = std::make_unique<TaggedDevice>(h, 0xBB000000u, "D2");
  auto d3 = std::make_unique<TaggedDevice>(h, 0xCC000000u, "D3");
  h.map(0x3100, 0x0100, std::move(d2));
  h.map(0x3180, 0x0100, std::move(d3));

  CHECK(ppc::g_hooks.mmio_read(0xCC00302C, 4) == 0x246500B1u);        // PI still matched
  CHECK(ppc::g_hooks.mmio_read(0xCC003110, 4) == (0xBB000000u ^ 0x10u));  // D2 matched
  CHECK(ppc::g_hooks.mmio_read(0xCC003190, 4) == (0xBB000000u ^ 0x90u));  // D2 wins overlap over D3
  CHECK(ppc::g_hooks.mmio_read(0xCC003210, 4) == (0xCC000000u ^ 0x90u));  // D3 matched past D2
  CHECK(ppc::g_hooks.mmio_read(0xCC003300, 4) == 0u);                     // unmapped inside shared slot

  // Out-of-table mapping (>= 0x8000) falls back cleanly.
  auto d4 = std::make_unique<TaggedDevice>(h, 0xDD000000u, "D4");
  h.map(0x9000, 0x0100, std::move(d4));
  CHECK(ppc::g_hooks.mmio_read(0xCC009008, 4) == (0xDD000000u ^ 0x08u));

  // EFB 0xC8000000 window unaffected.
  u32 efb_written_addr = 0, efb_written_val = 0;
  h.on_efb_read = [](u32) { return 0x11223344u; };
  h.on_efb_write = [&](u32 addr, u32 val) {
    efb_written_addr = addr;
    efb_written_val = val;
  };
  CHECK(ppc::g_hooks.mmio_read(0xC8000010, 4) == 0x11223344u);
  CHECK(ppc::g_hooks.mmio_read(0xC8000010, 2) == 0x1122u);
  CHECK(ppc::g_hooks.mmio_read(0xC8000012, 2) == 0x3344u);
  CHECK(ppc::g_hooks.mmio_read(0xC8000013, 1) == 0x44u);
  ppc::g_hooks.mmio_write(0xC8000024, 0x55667788u, 4);
  CHECK(efb_written_addr == 0xC8000024u);
  CHECK(efb_written_val == 0x55667788u);
}

// ============================================================================
// 7. Hardware: ns_at_ticks / steady_ns_at exact round-trip across clock rates
// ============================================================================

TEST_CASE("Hardware::steady_ns_at round-trips exactly across clock rates") {
  RuntimeRig rig;
  hw::Hardware& h = *rig.hw;
  for (const double rate : {0.997, 1.0, 1.001001, 1.003}) {
    h.set_clock_rate(rate);
    const u64 now_ns = static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
    const u64 tb_now = h.timebase_at(now_ns);
    for (const s64 delta : {-500000, -137, -1, 0, 1, 7, 81, 12345, 500000}) {
      const u64 tb = static_cast<u64>(static_cast<s64>(tb_now) + delta);
      const u64 ns = h.steady_ns_at(tb);
      INFO("rate=", rate, " delta=", delta);
      CHECK(h.timebase_at(ns) == tb);
      CHECK(h.timebase_at(ns - 1) < tb);
    }
  }
}

// ============================================================================
// 8. Hardware: gather_write aligned + unaligned bursts across FIFO wrap
// ============================================================================

TEST_CASE("Hardware::gather_write handles aligned and unaligned bursts across FIFO wrap") {
  RuntimeRig rig;
  hw::Hardware& h = *rig.hw;

  // 2-burst ring buffer: [0x00100000 .. 0x00100020] (wraps after 0x00100020 back to 0x00100000).
  constexpr u32 kBase = 0x00100000;
  constexpr u32 kEnd = 0x00100020;
  ppc::g_hooks.mmio_write(0xCC00300C, kBase, 4);
  ppc::g_hooks.mmio_write(0xCC003010, kEnd, 4);
  ppc::g_hooks.mmio_write(0xCC003014, kBase, 4);

  std::vector<std::array<u8, 32>> bursts;
  std::vector<u32> wptrs_after;
  h.on_gather_burst = [&](const u8* ptr) {
    REQUIRE(ptr != nullptr);
    std::array<u8, 32> b{};
    std::memcpy(b.data(), ptr, 32);
    bursts.push_back(b);
    wptrs_after.push_back(h.fifo_write_pointer());
  };

  // Burst 0: 8 x 4-byte aligned writes (0..31)
  for (u32 i = 0; i < 8; ++i) {
    u8 w[4] = {static_cast<u8>(i * 4 + 0), static_cast<u8>(i * 4 + 1), static_cast<u8>(i * 4 + 2),
               static_cast<u8>(i * 4 + 3)};
    ppc::g_hooks.gather_pipe_write(w, 4);
  }
  REQUIRE(bursts.size() == 1);
  CHECK(wptrs_after[0] == kEnd);
  for (u32 i = 0; i < 32; ++i) CHECK(bursts[0][i] == i);

  // Burst 1: 4 x 8-byte aligned writes -> wraps FIFO back to kBase!
  for (u32 i = 0; i < 4; ++i) {
    u8 q[8];
    for (u32 j = 0; j < 8; ++j) q[j] = static_cast<u8>(0x40 + i * 8 + j);
    ppc::g_hooks.gather_pipe_write(q, 8);
  }
  REQUIRE(bursts.size() == 2);
  CHECK(wptrs_after[1] == kBase);
  for (u32 i = 0; i < 32; ++i) CHECK(bursts[1][i] == 0x40 + i);

  // Bursts 2 & 3: unaligned mix (1B, 2B, 4B, 8B) spilling across 32-byte boundary!
  std::vector<u8> stream(64);
  for (u32 i = 0; i < 64; ++i) stream[i] = static_cast<u8>(0xA0 + i);
  const u32 chunk_sizes[] = {1, 2, 4, 8, 8, 8, 4, 8, 8, 8, 2, 1, 2};  // sum = 64, crosses 32 inside 4B write (31->35)
  u32 pos = 0;
  for (u32 sz : chunk_sizes) {
    ppc::g_hooks.gather_pipe_write(stream.data() + pos, sz);
    pos += sz;
  }
  REQUIRE(pos == 64);
  REQUIRE(bursts.size() == 4);
  CHECK(wptrs_after[2] == kEnd);
  CHECK(wptrs_after[3] == kBase);
  for (u32 i = 0; i < 32; ++i) CHECK(bursts[2][i] == stream[i]);
  for (u32 i = 0; i < 32; ++i) CHECK(bursts[3][i] == stream[32 + i]);
}

// ============================================================================
// 9. os::boot_disc(): custom apploader interpreter fallback & invalid headers
// ============================================================================

TEST_CASE("os::boot_disc falls back to interpreter for custom apploader and rejects corrupt headers") {
  // Build a synthetic GameCube disc with a small custom PowerPC apploader that:
  //   - entry(r3, r4, r5): stores init=0x81200040, main=0x81200044, close=0x81200090
  //   - init(report): returns immediately
  //   - main(&dst, &len, &off): on first call asks boot_disc to read 0x20 bytes from
  //     disc 0x3000 to 0x80004000; on second call returns 0
  //   - close(): writes FST/arena_hi/bi2 globals and returns entry 0x80004000.
  std::vector<u8> image(0x4000, 0);
  image[0] = 'G'; image[1] = 'C'; image[2] = 'S'; image[3] = 'T'; image[4] = '0'; image[5] = '1';
  put_be32_vec(image, 0x1C, disc::GC_MAGIC);

  // Payload at disc 0x3000 that our custom apploader asks boot_disc to read into 0x80004000.
  for (u32 i = 0; i < 0x20; ++i) image[0x3000 + i] = static_cast<u8>(0x5A + i);

  // Apploader header at 0x2440: custom date, entry=0x81200000, size=0x120, trailer=0.
  const char custom_date[] = "2027/01/01";
  std::memcpy(image.data() + 0x2440, custom_date, sizeof(custom_date));
  put_be32_vec(image, 0x2450, 0x81200000u);
  put_be32_vec(image, 0x2454, 0x00000120u);
  put_be32_vec(image, 0x2458, 0x00000000u);

  auto emit = [&](u32 off, const std::vector<u32>& insns) {
    for (std::size_t i = 0; i < insns.size(); ++i) put_be32_vec(image, 0x2460 + off + i * 4, insns[i]);
  };

  // entry @ 0x81200000 (off 0x00):
  emit(0x00, {
      ppc_addis(6, 0, static_cast<s16>(0x8120u)),
      ppc_ori(7, 6, 0x0040),
      ppc_stw(7, 3, 0),
      ppc_ori(7, 6, 0x0044),
      ppc_stw(7, 4, 0),
      ppc_ori(7, 6, 0x0090),
      ppc_stw(7, 5, 0),
      ppc_blr(),
  });
  // init @ 0x81200040 (off 0x40):
  emit(0x40, {ppc_blr()});
  // main @ 0x81200044 (off 0x44): uses state word at 0x81200110
  emit(0x44, {
      ppc_addis(6, 0, static_cast<s16>(0x8120u)),  // +00
      ppc_lwz(7, 6, 0x0110),                       // +04
      ppc_cmpwi(7, 0),                             // +08
      ppc_bne(0x34),                               // +0C -> +40 (done)
      ppc_addi(7, 0, 1),                           // +10
      ppc_stw(7, 6, 0x0110),                       // +14: flag = 1
      ppc_addis(8, 0, static_cast<s16>(0x8000u)),  // +18
      ppc_ori(8, 8, 0x4000),                       // +1C: dst = 0x80004000
      ppc_stw(8, 3, 0),                            // +20
      ppc_addi(8, 0, 0x20),                        // +24: len = 0x20
      ppc_stw(8, 4, 0),                            // +28
      ppc_addi(8, 0, 0x3000),                      // +2C: off = 0x3000
      ppc_stw(8, 5, 0),                            // +30
      ppc_addi(3, 0, 1),                           // +34: return 1
      ppc_blr(),                                   // +38
      ppc_addi(3, 0, 0),                           // +3C (pad)
      ppc_addi(3, 0, 0),                           // +40 (done): return 0
      ppc_blr(),                                   // +44
  });
  // close @ 0x81200090 (off 0x90):
  emit(0x90, {
      ppc_addis(6, 0, static_cast<s16>(0x8000u)),
      ppc_addis(7, 0, static_cast<s16>(0x817Fu)),
      ppc_stw(7, 6, 0x0034),  // arena_hi
      ppc_stw(7, 6, 0x0038),  // fst
      ppc_addis(8, 0, static_cast<s16>(0x817Eu)),
      ppc_ori(8, 8, 0xE000),
      ppc_stw(8, 6, 0x00F4),  // bi2
      ppc_addis(3, 0, static_cast<s16>(0x8000u)),
      ppc_ori(3, 3, 0x4000),  // entry = 0x80004000
      ppc_blr(),
  });

  const auto dir = opengp_test::temp_dir("boot_custom");
  const auto iso_path = dir / "custom_apploader.iso";
  REQUIRE(write_bytes(iso_path, image));

  ppc::GuestMemory mem;
  REQUIRE(mem.init(ppc::MEM1_SIZE_GAMECUBE));
  ppc::reset_hooks();
  ppc::g_functions.clear();
  ppc::g_hooks.syscall = [](ppc::Context&, u8*, u32) {};

  {
    disc::Image disc;
    REQUIRE(disc.open(iso_path.string(), nullptr));
    ppc::Context ctx{};
    os::BootResult res{};
    std::string err;
    REQUIRE_MESSAGE(os::boot_disc(disc, mem.base(), mem.mem1_size(), ctx, &res, &err), err);
    CHECK(res.entry_point == 0x80004000u);
    CHECK(res.fst_address == 0x817F0000u);
    CHECK(res.arena_hi == 0x817F0000u);
    CHECK(res.bi2_address == 0x817EE000u);
    CHECK(r32(mem.base(), 0x80000020) == 0x0D15EA5Eu);
    for (u32 i = 0; i < 0x20; ++i) CHECK(mem.base()[0x80004000u + i] == static_cast<u8>(0x5A + i));
  }

  // Corrupt apploader headers must fail cleanly without crashing.
  for (const auto& [entry, sz, trailer] : std::vector<std::tuple<u32, u32, u32>>{
           {0xFFFFFFFFu, 0x100u, 0u},
           {0x00000000u, 0x100u, 0u},
           {0x81200000u, 0x200000u, 0u},
           {0x81200000u, 0xFFFF0000u, 0x10000u},  // u32 addition wraparound
       }) {
    std::vector<u8> bad = image;
    put_be32_vec(bad, 0x2450, entry);
    put_be32_vec(bad, 0x2454, sz);
    put_be32_vec(bad, 0x2458, trailer);
    const auto bad_path = dir / "bad_apploader.iso";
    REQUIRE(write_bytes(bad_path, bad));
    disc::Image disc;
    REQUIRE(disc.open(bad_path.string(), nullptr));
    ppc::Context ctx{};
    os::BootResult res{};
    std::string err;
    CHECK_FALSE(os::boot_disc(disc, mem.base(), mem.mem1_size(), ctx, &res, &err));
    CHECK_FALSE(err.empty());
  }
  std::filesystem::remove_all(dir);
}
