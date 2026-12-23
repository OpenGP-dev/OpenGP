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
