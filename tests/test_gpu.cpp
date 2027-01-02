// SPDX-License-Identifier: GPL-3.0-or-later
//
// The command processor's thread (gx/gpu.h), driven as the games' SDK does:
// bursts into the FIFO, register accesses, and interrupts acknowledged while
// more commands are on their way.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "gx/gpu.h"
#include "hw/hardware.h"
#include "ppc/hooks.h"
#include "ppc/memory.h"

using namespace gekko;

namespace {

constexpr u32 kFifo = 0x00100000, kFifoEnd = 0x0017FFE0;
constexpr u32 kCpStatus = 0xCC000000, kCpCtrl = 0xCC000002, kPeCtrl = 0xCC00100A, kPeToken = 0xCC00100E;
constexpr u32 kEnabled = 0x3, kClearToken = 0x4, kClearFinish = 0x8;  // PE_CTRL

struct Machine {
  ppc::GuestMemory memory;
  std::unique_ptr<hw::Hardware> hw;
  std::unique_ptr<gx::Gpu> gpu;

  Machine() {
    REQUIRE(memory.init(ppc::MEM1_SIZE_GAMECUBE));
    hw = std::make_unique<hw::Hardware>(memory.base(), memory.mem1_size());
    gpu = std::make_unique<gx::Gpu>(*hw);
    hw->map(0x0000, 0x1000, gpu->make_cp_device());
    hw->map(0x1000, 0x1000, gpu->make_pe_device());
    hw->start();
    cp32(0x20, kFifo), cp32(0x24, kFifoEnd), cp32(0x34, kFifo), cp32(0x38, kFifo);
    write(kCpCtrl, 0x11);  // reads the FIFO, linked to the CPU's
    write(kPeCtrl, kEnabled | kClearToken | kClearFinish);
  }
  ~Machine() { hw->stop(); }

  void write(u32 address, u32 value) { ppc::g_hooks.mmio_write(address, value, 2); }
  u32 read(u32 address) { return ppc::g_hooks.mmio_read(address, 2); }
  void cp32(u32 offset, u32 value) { write(0xCC000000 + offset, value & 0xFFFF), write(0xCC000002 + offset, value >> 16); }
  u32 cp32(u32 offset) { return read(0xCC000000 + offset) | (read(0xCC000002 + offset) << 16); }

  // A burst with one BP register write; the rest is NOPs.
  void bp(u8 reg, u32 value) {
    const u8 burst[32] = {0x61, reg, static_cast<u8>(value >> 16), static_cast<u8>(value >> 8), static_cast<u8>(value)};
    gpu->on_gather_burst(burst);
  }
  void finish() { bp(0x45, 2); }
  void token(u16 value) { bp(0x48, value); }
  void nops(int bursts) {
    const u8 burst[32] = {};
    for (int i = 0; i < bursts; ++i) gpu->on_gather_burst(burst);
  }
  bool raised(u32 cause) const {
    std::lock_guard lock(hw->mutex());
    return hw->interrupt_cause() & cause;
  }
  bool wait(u32 cause) const {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!raised(cause)) {
      if (std::chrono::steady_clock::now() > end) return false;
      std::this_thread::yield();
    }
    return true;
  }
};

}  // namespace

TEST_CASE("an acknowledged interrupt is gone at once") {
  Machine m;
  int still = 0;
  for (int i = 0; i < 2000; ++i) {
    m.finish();
    m.nops(i % 200);  // the worker has more to do
    REQUIRE(m.wait(hw::INT_PE_FINISH));
    m.write(kPeCtrl, m.read(kPeCtrl) | kClearFinish);
    if (m.raised(hw::INT_PE_FINISH)) ++still;
  }
  CHECK(still == 0);
}

TEST_CASE("acknowledging an interrupt leaves the next one in the FIFO alone") {
  Machine m;
  int lost = 0, wrong = 0;
  for (int i = 0; i < 2000; ++i) {
    const u16 first = static_cast<u16>(2 * i + 1), second = static_cast<u16>(2 * i + 2);
    m.token(first);
    REQUIRE(m.wait(hw::INT_PE_TOKEN));
    if (m.read(kPeToken) != first) ++wrong;
    {
      // The worker can't raise the second one before the acknowledgement.
      std::lock_guard lock(m.hw->mutex());
      m.token(second);
      m.write(kPeCtrl, m.read(kPeCtrl) | kClearToken);
    }
    if (!m.wait(hw::INT_PE_TOKEN)) ++lost;
    if (m.read(kPeToken) != second) ++wrong;
    m.write(kPeCtrl, m.read(kPeCtrl) | kClearToken);
    if (lost) break;
  }
  CHECK(lost == 0);
  CHECK(wrong == 0);
}

TEST_CASE("the CP's registers are up to date with what was sent") {
  Machine m;
  u32 at = kFifo;
  for (int i = 0; i < 500; ++i) {
    m.nops(64);
    for (int b = 0; b < 64; ++b) at = at == kFifoEnd ? kFifo : at + 32;
    REQUIRE(m.cp32(0x34) == at);  // write pointer
    REQUIRE(m.cp32(0x38) == at);  // read pointer
    REQUIRE(m.cp32(0x30) == 0);   // distance
    REQUIRE((m.read(kCpStatus) & 0xC) == 0xC);  // idle
  }
}

TEST_CASE("commands wait in the FIFO while reading is off, and run in order after") {
  Machine m;
  m.write(kCpCtrl, 0x10);
  // As the write-gather pipe leaves them, in RAM too.
  auto send = [&, at = kFifo](u16 token) mutable {
    const u8 burst[32] = {0x61, 0x48, 0, static_cast<u8>(token >> 8), static_cast<u8>(token)};
    std::copy(burst, burst + 32, m.hw->ram(at, 32));
    at += 32;
    m.gpu->on_gather_burst(burst);
  };
  send(1), send(2);
  CHECK(m.cp32(0x30) == 64);
  CHECK(!m.raised(hw::INT_PE_TOKEN));
  m.write(kCpCtrl, 0x11);
  send(3);
  CHECK(m.cp32(0x30) == 0);
  CHECK(m.raised(hw::INT_PE_TOKEN));
  CHECK(m.read(kPeToken) == 3);
}

TEST_CASE("a frame is left out in its place among the commands") {
  struct Output : gx::FrameOutput {
    std::vector<u64> frames;
    void submit(std::unique_ptr<gx::Frame> frame) override { frames.push_back(frame->number); }
  } output;
  Machine m;
  m.gpu->set_output(&output);
  const auto end_frame = [&] { m.bp(0x52, 1u << 14); };  // a copy to the XFB
  {
    // The worker stops at the token until all of this is queued.
    std::lock_guard lock(m.hw->mutex());
    m.token(1);
    end_frame();
    m.gpu->set_skipping(true);
    end_frame();
    m.gpu->set_skipping(false);
    end_frame();
  }
  m.read(kCpStatus);  // all done
  CHECK(m.gpu->frames() == 3);
  CHECK(output.frames == std::vector<u64>{0, 2});
}

TEST_CASE("SPSC ring wraparound past capacity preserves pointer accounting and drains cleanly") {
  Machine m;
  constexpr int kTotalBursts = 100000;  // exceeds kMaxQueued (65536) to force wraparound + backpressure
  constexpr int kCheckEvery = 4096;
  u32 at = kFifo;
  auto advance = [&](int n) {
    for (int i = 0; i < n; ++i) at = at == kFifoEnd ? kFifo : at + 32;
  };
  const u8 nop[32] = {};
  u16 last_tok = 0;
  for (int i = 1; i <= kTotalBursts; ++i) {
    if (i % kCheckEvery == 0) {
      last_tok = static_cast<u16>(i / kCheckEvery);
      m.token(last_tok);
      advance(1);
      REQUIRE(m.cp32(0x34) == at);
      REQUIRE(m.cp32(0x38) == at);
      REQUIRE(m.cp32(0x30) == 0);
      REQUIRE((m.read(kCpStatus) & 0xC) == 0xC);
      REQUIRE(m.wait(hw::INT_PE_TOKEN));
      REQUIRE(m.read(kPeToken) == last_tok);
      m.write(kPeCtrl, m.read(kPeCtrl) | kClearToken);
    } else {
      m.gpu->on_gather_burst(nop);
      advance(1);
    }
  }
  REQUIRE(m.cp32(0x34) == at);
  REQUIRE(m.cp32(0x38) == at);
  REQUIRE(m.cp32(0x30) == 0);
  CHECK((m.read(kCpStatus) & 0xC) == 0xC);
}

TEST_CASE("single-burst wake-from-sleep never loses a wakeup") {
  Machine m;
  for (int i = 1; i <= 400; ++i) {
    // Let the worker settle into its sleep wait between single bursts.
    if (i % 4 == 0) std::this_thread::sleep_for(std::chrono::microseconds(50));
    else std::this_thread::yield();
    const u16 tok = static_cast<u16>(i);
    m.token(tok);
    REQUIRE(m.wait(hw::INT_PE_TOKEN));
    REQUIRE(m.read(kPeToken) == tok);
    m.write(kPeCtrl, m.read(kPeCtrl) | kClearToken);
  }
}

TEST_CASE("large inline primitives straddling burst and batch boundaries decode cleanly") {
  Machine m;
  // Configure a minimal CP/VAT layout: 12-byte DIRECT float3 positions (VCD lo = 1<<9, VAT A = 1 | (4<<1)).
  auto send_stream = [&](const std::vector<u8>& bytes) {
    for (std::size_t off = 0; off < bytes.size(); off += 32) {
      u8 burst[32] = {};
      const std::size_t n = std::min<std::size_t>(32, bytes.size() - off);
      std::copy_n(bytes.data() + off, n, burst);
      m.gpu->on_gather_burst(burst);
    }
  };
  auto push_cp = [](std::vector<u8>& out, u8 reg, u32 val) {
    out.push_back(0x08);
    out.push_back(reg);
    out.push_back(static_cast<u8>(val >> 24));
    out.push_back(static_cast<u8>(val >> 16));
    out.push_back(static_cast<u8>(val >> 8));
    out.push_back(static_cast<u8>(val));
  };
  auto push_bp = [](std::vector<u8>& out, u8 reg, u32 val) {
    out.push_back(0x61);
    out.push_back(reg);
    out.push_back(static_cast<u8>(val >> 16));
    out.push_back(static_cast<u8>(val >> 8));
    out.push_back(static_cast<u8>(val));
  };

  std::vector<u8> init;
  push_cp(init, 0x50, 1u << 9);          // DIRECT position
  push_cp(init, 0x60, 0);                // no texcoords
  push_cp(init, 0x70, 1u | (4u << 1));   // xyz float32
  send_stream(init);

  // Send 16 large inline primitives (192..768 vertices = 2.3 KB..9.2 KB each, straddling
  // 32-byte burst and 64-burst batch boundaries), interleaved with nullptr zero-fill bursts.
  for (int r = 1; r <= 16; ++r) {
    const u16 count = static_cast<u16>(192 + (r % 4) * 192);
    std::vector<u8> cmd;
    cmd.push_back(0x00);  // unaligned offset before draw
    cmd.push_back(0x98);  // GX_TRIANGLESTRIP, VAT 0
    cmd.push_back(static_cast<u8>(count >> 8));
    cmd.push_back(static_cast<u8>(count));
    cmd.resize(cmd.size() + std::size_t{count} * 12, 0);
    const u16 tok = static_cast<u16>(0x1000 + r);
    push_bp(cmd, 0x48, tok);
    send_stream(cmd);
    m.gpu->on_gather_burst(nullptr);  // nullptr burst = 32 NOP bytes
    REQUIRE(m.wait(hw::INT_PE_TOKEN));
    REQUIRE(m.read(kPeToken) == tok);
    m.write(kPeCtrl, m.read(kPeCtrl) | kClearToken);
  }
  CHECK(m.cp32(0x30) == 0);
  CHECK((m.read(kCpStatus) & 0xC) == 0xC);
}

TEST_CASE("interleaved CpWrite read toggles and gather bursts execute in strict FIFO order") {
  Machine m;
  u32 at = kFifo;
  auto send_ram_token = [&](u16 tok) {
    const u8 burst[32] = {0x61, 0x48, 0, static_cast<u8>(tok >> 8), static_cast<u8>(tok)};
    std::copy(burst, burst + 32, m.hw->ram(at, 32));
    at = at == kFifoEnd ? kFifo : at + 32;
    m.gpu->on_gather_burst(burst);
  };
  for (int round = 0; round < 32; ++round) {
    const u16 base_tok = static_cast<u16>(round * 10 + 1);
    m.write(kCpCtrl, 0x10);  // pause FIFO reading
    send_ram_token(base_tok);
    send_ram_token(static_cast<u16>(base_tok + 1));
    send_ram_token(static_cast<u16>(base_tok + 2));
    REQUIRE(m.cp32(0x30) == 96);
    REQUIRE(!m.raised(hw::INT_PE_TOKEN));

    m.write(kCpCtrl, 0x11);  // resume FIFO reading
    send_ram_token(static_cast<u16>(base_tok + 3));
    REQUIRE(m.cp32(0x30) == 0);
    REQUIRE(m.wait(hw::INT_PE_TOKEN));
    REQUIRE(m.read(kPeToken) == static_cast<u16>(base_tok + 3));
    m.write(kPeCtrl, m.read(kPeCtrl) | kClearToken);
  }
}

TEST_CASE("concurrent heavy bursts, CpWrites, and rapid shutdown cycles stay race-free") {
  // Rapidly create and tear down Gpu with in-flight bursts and CpWrites.
  const u8 nop[32] = {};
  for (int iter = 0; iter < 24; ++iter) {
    Machine m;
    for (int b = 0; b < 256; ++b) m.gpu->on_gather_burst(nop);
    m.token(static_cast<u16>(iter + 1));
    m.write(kCpCtrl, 0x11);
    if (iter % 2 == 0) {
      REQUIRE(m.wait(hw::INT_PE_TOKEN));
      REQUIRE(m.read(kPeToken) == static_cast<u16>(iter + 1));
      CHECK(m.cp32(0x30) == 0);
    }
    // Odd iterations intentionally destroy Gpu while work may still be in flight.
  }

  // Heavy burst flood interleaved with CpWrite toggles and frequent flush barriers.
  Machine m;
  for (int round = 1; round <= 16; ++round) {
    for (int b = 0; b < 4096; ++b) m.gpu->on_gather_burst(nop);
    m.write(kCpCtrl, 0x11);
    const u16 tok = static_cast<u16>(0x4000 + round);
    m.token(tok);
    REQUIRE(m.cp32(0x30) == 0);
    REQUIRE(m.wait(hw::INT_PE_TOKEN));
    REQUIRE(m.read(kPeToken) == tok);
    m.write(kPeCtrl, m.read(kPeCtrl) | kClearToken);
  }
}

TEST_CASE("forced ring-full overflow_ CpWrite fallback preserves strict FIFO ordering and flush visibility") {
  struct BlockingOutput : gx::FrameOutput {
    std::atomic<bool> block{false};
    std::atomic<bool> blocked_now{false};
    void submit(std::unique_ptr<gx::Frame>) override {}
    std::unique_ptr<gx::Frame> recycle() override { return nullptr; }
    void wait_for_room() override {
      while (block.load(std::memory_order_acquire)) {
        blocked_now.store(true, std::memory_order_release);
        std::this_thread::sleep_for(std::chrono::microseconds(50));
      }
      blocked_now.store(false, std::memory_order_release);
    }
  };

  Machine m;
  BlockingOutput out;
  m.gpu->set_output(&out);
  REQUIRE(m.cp32(0x30) == 0);

  // Pin the worker inside wait_for_room() on burst 64 (freezing head_ at the batch start),
  // fill the remaining 65,536 - 64 ring slots so the ring is 100% full, then issue CpWrites
  // that must fall back to overflow_ without deadlocking.
  const u8 nop[32] = {};
  out.block.store(true, std::memory_order_release);
  for (int i = 0; i < 64; ++i) m.gpu->on_gather_burst(nop);
  while (!out.blocked_now.load(std::memory_order_acquire)) std::this_thread::sleep_for(std::chrono::microseconds(50));
  for (int i = 0; i < 65536 - 64; ++i) m.gpu->on_gather_burst(nop);

  // Ring is full: these CpWrites must go into overflow_ in strict order.
  for (u16 v = 1; v <= 7; ++v) m.write(0xCC000006, v);
  m.write(0xCC00000A, 0x5A);
  m.write(0xCC00000A, 0x42);

  std::thread releaser([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    out.block.store(false, std::memory_order_release);
  });
  // Next gather burst must wait_for_overflow(), then execute strictly after overflow_.
  m.token(0xBEEF);
  m.write(0xCC00000A, 0x77);
  releaser.join();

  CHECK(m.cp32(0x30) == 0);
  CHECK(m.read(0xCC000006) == 7);
  CHECK(m.read(0xCC00000A) == 0x77);
  CHECK(m.read(kPeToken) == 0xBEEF);

  // Verify flush() (via before_read()) waits for overflow_busy_ to complete as well.
  out.block.store(true, std::memory_order_release);
  int sent = 0;
  while (!out.blocked_now.load(std::memory_order_acquire)) {
    m.gpu->on_gather_burst(nop);
    ++sent;
    if (sent % 64 == 0) std::this_thread::sleep_for(std::chrono::microseconds(200));
  }
  for (int i = 0; i < 65536 - sent; ++i) m.gpu->on_gather_burst(nop);
  m.write(0xCC00000A, 0x99);
  std::thread releaser2([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    out.block.store(false, std::memory_order_release);
  });
  CHECK(m.read(0xCC00000A) == 0x99);
  releaser2.join();
  m.gpu->set_output(nullptr);
}
