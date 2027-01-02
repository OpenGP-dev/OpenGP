// SPDX-License-Identifier: GPL-3.0-or-later
//
// Based on Dolphin's CommandProcessor.cpp and PixelEngine.cpp (Copyright
// Dolphin Emulator Project, GPL-2.0-or-later).

#include "gx/gpu.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#elif defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

#include "os/activity.h"
#include "os/crash.h"
#include "os/thread_priority.h"

namespace gx {

namespace {

// CP registers.
enum : u32 {
  CP_STATUS = 0x00,
  CP_CTRL = 0x02,
  CP_CLEAR = 0x04,
  CP_PERF_SELECT = 0x06,
  CP_UNK_0A = 0x0A,
  CP_FIFO_BASE = 0x20,
  CP_FIFO_END = 0x24,
  CP_FIFO_HI_WATERMARK = 0x28,
  CP_FIFO_LO_WATERMARK = 0x2C,
  CP_FIFO_RW_DISTANCE = 0x30,
  CP_FIFO_WRITE_POINTER = 0x34,
  CP_FIFO_READ_POINTER = 0x38,
  CP_FIFO_BREAKPOINT = 0x3C,
  CP_CLKS_PER_VTX_OUT = 0x64,
};

// CP status bits.
constexpr u16 ST_OVERFLOW = 1u << 0;
constexpr u16 ST_UNDERFLOW = 1u << 1;
constexpr u16 ST_READ_IDLE = 1u << 2;
constexpr u16 ST_COMMAND_IDLE = 1u << 3;
constexpr u16 ST_BREAKPOINT = 1u << 4;

// CP control bits.
constexpr u16 CTRL_GP_READ_ENABLE = 1u << 0;
constexpr u16 CTRL_BP_ENABLE = 1u << 1;
constexpr u16 CTRL_OVERFLOW_INT = 1u << 2;
constexpr u16 CTRL_UNDERFLOW_INT = 1u << 3;
constexpr u16 CTRL_GP_LINK = 1u << 4;
constexpr u16 CTRL_BP_INT = 1u << 5;

// PE registers.
constexpr u32 PE_CTRL = 0x0A;
constexpr u32 PE_TOKEN = 0x0E;
constexpr u16 PE_TOKEN_ENABLE = 1u << 0;
constexpr u16 PE_FINISH_ENABLE = 1u << 1;
constexpr u16 PE_TOKEN_CLEAR = 1u << 2;
constexpr u16 PE_FINISH_CLEAR = 1u << 3;

constexpr u32 kFifoPointerMask = 0x03FFFFE0;

inline void cpu_pause() {
#if defined(__aarch64__) || defined(_M_ARM64)
  // On Apple Silicon, `yield` is a no-op; `isb` backs off cleanly for ~15-20 ns
  // without hammering the shared cache line.
  __asm__ volatile("isb" ::: "memory");
#elif defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
  _mm_pause();
#endif
}

// Reads/writes the low or high half of a 32-bit register.
u16 half(u32 reg, u32 offset) { return static_cast<u16>((offset & 2) ? reg >> 16 : reg); }
void set_half(u32& reg, u32 offset, u16 v, u32 mask) {
  reg = (offset & 2) ? ((reg & 0x0000FFFF) | (u32{v} << 16)) : ((reg & 0xFFFF0000) | v);
  reg &= mask;
}

}  // namespace

class CpDevice : public hw::Device {
 public:
  CpDevice(hw::Hardware& hw, Gpu& gpu) : Device(hw), gpu_(gpu) {}
  // The registers say how far the command processor has got: up to here.
  void before_read() override { gpu_.flush(); }
  u32 read(u32 offset, u32 size) override {
    if (size == 4) return (u32{gpu_.cp_reg_read(offset)} << 16) | gpu_.cp_reg_read(offset + 2);
    return gpu_.cp_reg_read(offset & ~1u);
  }
  void write(u32 offset, u32 value, u32 size) override {
    if (size == 4) {
      gpu_.enqueue_cp_write(offset, static_cast<u16>(value >> 16));
      gpu_.enqueue_cp_write(offset + 2, static_cast<u16>(value));
    } else {
      gpu_.enqueue_cp_write(offset & ~1u, static_cast<u16>(value));
    }
  }
  const char* name() const override { return "CP"; }

 private:
  Gpu& gpu_;
};

class PeDevice : public hw::Device {
 public:
  PeDevice(hw::Hardware& hw, Gpu& gpu) : Device(hw), gpu_(gpu) {}
  u32 read(u32 offset, u32 size) override {
    if (size == 4) return (u32{gpu_.pe_reg_read(offset)} << 16) | gpu_.pe_reg_read(offset + 2);
    return gpu_.pe_reg_read(offset & ~1u);
  }
  void write(u32 offset, u32 value, u32 size) override {
    if (size == 4) {
      gpu_.pe_reg_write(offset, static_cast<u16>(value >> 16));
      gpu_.pe_reg_write(offset + 2, static_cast<u16>(value));
    } else {
      gpu_.pe_reg_write(offset & ~1u, static_cast<u16>(value));
    }
  }
  const char* name() const override { return "PE"; }

 private:
  Gpu& gpu_;
};

Gpu::Gpu(hw::Hardware& hw)
    : hw_(hw),
      frontend_(&Gpu::read_memory, this),
      decoder_(*this, &Gpu::read_display_list, this),
      ring_bytes_(new BurstBytes[kMaxQueued]),
      ring_meta_(new u32[kMaxQueued]) {
  frontend_.set_ram(hw.ram(0, 0), hw.mem1_size());
  worker_ = std::thread([this] { worker_loop(); });
}

Gpu::~Gpu() {
  {
    std::lock_guard lock(wake_mutex_);
    stop_.store(true, std::memory_order_seq_cst);
  }
  worker_cv_.notify_one();
  worker_.join();
}

std::unique_ptr<hw::Device> Gpu::make_cp_device() { return std::make_unique<CpDevice>(hw_, *this); }
std::unique_ptr<hw::Device> Gpu::make_pe_device() { return std::make_unique<PeDevice>(hw_, *this); }

const u8* Gpu::read_memory(void* context, u32 address, u32 size) {
  return static_cast<Gpu*>(context)->hw_.ram(address, size);
}

std::span<const u8> Gpu::read_display_list(void* context, u32 address, u32 size) {
  auto* gpu = static_cast<Gpu*>(context);
  const u8* p = gpu->hw_.ram(address, size);
  if (!p) {
    std::fprintf(stderr, "[gx] display list out of range: %08X size %u\n", address, size);
    return {};
  }
  return {p, size};
}

// ---- Command processor -----------------------------------------------------------------------

u32 Gpu::distance() const { return rw_distance_; }

u16 Gpu::cp_reg_read(u32 offset) {
  switch (offset & ~3u) {
    case CP_FIFO_BASE: return half(base_, offset);
    case CP_FIFO_END: return half(end_, offset);
    case CP_FIFO_HI_WATERMARK: return half(hi_watermark_, offset);
    case CP_FIFO_LO_WATERMARK: return half(lo_watermark_, offset);
    case CP_FIFO_RW_DISTANCE: return half(rw_distance_, offset);
    case CP_FIFO_WRITE_POINTER: return half(wptr_, offset);
    case CP_FIFO_READ_POINTER: return half(rptr_, offset);
    case CP_FIFO_BREAKPOINT: return half(breakpoint_, offset);
    default: break;
  }
  switch (offset) {
    case CP_STATUS: {
      u16 status = 0;
      if (rw_distance_ > hi_watermark_) status |= ST_OVERFLOW;
      if (rw_distance_ < lo_watermark_) status |= ST_UNDERFLOW;
      if (rw_distance_ == 0 || rptr_ == wptr_) status |= ST_READ_IDLE;
      if (rw_distance_ == 0 || !(cp_ctrl_ & CTRL_GP_READ_ENABLE)) status |= ST_COMMAND_IDLE;
      if ((cp_ctrl_ & CTRL_BP_ENABLE) && rptr_ == breakpoint_) status |= ST_BREAKPOINT;
      return status;
    }
    case CP_CTRL: return cp_ctrl_;
    case CP_PERF_SELECT: return perf_select_;
    case CP_UNK_0A: return unk_0a_;
    case CP_CLKS_PER_VTX_OUT: return 4;
    default: return 0;  // metrics
  }
}

void Gpu::cp_reg_write(u32 offset, u16 v) {
  switch (offset & ~3u) {
    case CP_FIFO_BASE: set_half(base_, offset, v, kFifoPointerMask); return;
    case CP_FIFO_END: set_half(end_, offset, v, kFifoPointerMask); return;
    case CP_FIFO_HI_WATERMARK: set_half(hi_watermark_, offset, v, kFifoPointerMask); return;
    case CP_FIFO_LO_WATERMARK: set_half(lo_watermark_, offset, v, kFifoPointerMask); return;
    case CP_FIFO_RW_DISTANCE:
      set_half(rw_distance_, offset, v, kFifoPointerMask);
      if (offset & 2) run();
      return;
    case CP_FIFO_WRITE_POINTER: set_half(wptr_, offset, v, kFifoPointerMask); return;
    case CP_FIFO_READ_POINTER: set_half(rptr_, offset, v, kFifoPointerMask); return;
    case CP_FIFO_BREAKPOINT: set_half(breakpoint_, offset, v, kFifoPointerMask); return;
    default: break;
  }
  switch (offset) {
    case CP_CTRL:
      cp_ctrl_ = v & 0x3F;
      update_cp_interrupt();
      run();
      break;
    case CP_CLEAR: run(); break;  // clears overflow/underflow latches (not modelled)
    case CP_PERF_SELECT: perf_select_ = v & 7; break;
    case CP_UNK_0A: unk_0a_ = v & 0xFF; break;
    default: break;
  }
}

// ---- The worker's queue ----

void Gpu::wake_worker() {
  // Take and release wake_mutex_ so the worker cannot sit between checking its
  // predicate and entering worker_cv_.wait(). Never clear worker_sleeping_
  // here: only the worker clears it once awake and leaving wait(), preventing
  // a stale wake from leaving a re-sleeping worker with worker_sleeping_=false.
  {
    std::lock_guard lock(wake_mutex_);
  }
  worker_cv_.notify_one();
}

void Gpu::wait_for_room(u64 tail) {
  os::g_guest_wait.set("waiting for the GX thread to catch up");
  {
    std::unique_lock lock(wake_mutex_);
    guest_waiting_.store(true, std::memory_order_seq_cst);
    guest_cv_.wait(lock, [this, tail] {
      head_cache_ = head_.load(std::memory_order_seq_cst);
      return tail - head_cache_ < kMaxQueued;
    });
    guest_waiting_.store(false, std::memory_order_release);
  }
  os::g_guest_wait.set(nullptr);
}

void Gpu::wait_for_overflow() {
  os::g_guest_wait.set("waiting for the GX thread to catch up");
  {
    std::unique_lock lock(wake_mutex_);
    guest_waiting_.store(true, std::memory_order_seq_cst);
    guest_cv_.wait(lock, [this] { return !has_overflow_.load(std::memory_order_seq_cst); });
    guest_waiting_.store(false, std::memory_order_release);
  }
  os::g_guest_wait.set(nullptr);
}

void Gpu::enqueue_cp_write(u32 offset, u16 value) {
  // From a register write, with the hardware's lock held: it can't wait.
  if (!has_overflow_.load(std::memory_order_acquire)) [[likely]] {
    const u64 t = tail_.load(std::memory_order_relaxed);
    if (t - head_cache_ < kMaxQueued ||
        t - (head_cache_ = head_.load(std::memory_order_acquire)) < kMaxQueued) [[likely]] {
      ring_meta_[t & kRingMask] = kMetaCpWriteBit | ((offset & 0x3FFFu) << 16) | value;
      tail_.store(t + 1, std::memory_order_seq_cst);
      if (worker_sleeping_.load(std::memory_order_seq_cst)) [[unlikely]] wake_worker();
      return;
    }
  }
  // Rare fallback: ring is full (or overflow is active) while hardware lock is held.
  Op op{};
  op.kind = Op::Kind::CpWrite;
  op.offset = static_cast<u16>(offset);
  op.value = value;
  bool notify = false;
  {
    std::lock_guard lock(wake_mutex_);
    overflow_.push_back(op);
    has_overflow_.store(true, std::memory_order_seq_cst);
    notify = worker_sleeping_.load(std::memory_order_seq_cst);
  }
  if (notify) worker_cv_.notify_one();
}

void Gpu::on_gather_burst(const u8* bytes) {
  if (has_overflow_.load(std::memory_order_acquire)) [[unlikely]] wait_for_overflow();
  const u64 t = tail_.load(std::memory_order_relaxed);
  if (t - head_cache_ >= kMaxQueued) [[unlikely]] {
    head_cache_ = head_.load(std::memory_order_acquire);
    if (t - head_cache_ >= kMaxQueued) wait_for_room(t);
  }
  const std::size_t idx = static_cast<std::size_t>(t & kRingMask);
  ring_meta_[idx] = 0;
  if (bytes) std::memcpy(ring_bytes_[idx].data, bytes, 32);
  else std::memset(ring_bytes_[idx].data, 0, 32);
  tail_.store(t + 1, std::memory_order_seq_cst);
  if (worker_sleeping_.load(std::memory_order_seq_cst)) [[unlikely]] wake_worker();
}

void Gpu::set_skipping(bool on) {
  // Ordered strictly inline with FIFO bursts and CP writes; never blocks while
  // the hardware mutex may be held (falls back to overflow_ if the ring is full).
  if (!has_overflow_.load(std::memory_order_acquire)) [[likely]] {
    const u64 t = tail_.load(std::memory_order_relaxed);
    if (t - head_cache_ < kMaxQueued ||
        t - (head_cache_ = head_.load(std::memory_order_acquire)) < kMaxQueued) [[likely]] {
      ring_meta_[t & kRingMask] = kMetaSkipBit | (on ? 1u : 0u);
      tail_.store(t + 1, std::memory_order_seq_cst);
      if (worker_sleeping_.load(std::memory_order_seq_cst)) [[unlikely]] wake_worker();
      return;
    }
  }
  Op op{};
  op.kind = Op::Kind::Skip;
  op.value = on ? 1 : 0;
  bool notify = false;
  {
    std::lock_guard lock(wake_mutex_);
    overflow_.push_back(op);
    has_overflow_.store(true, std::memory_order_seq_cst);
    notify = worker_sleeping_.load(std::memory_order_seq_cst);
  }
  if (notify) worker_cv_.notify_one();
}

void Gpu::flush() {
  const u64 target = tail_.load(std::memory_order_relaxed);
  auto done = [this, target] {
    return head_.load(std::memory_order_acquire) == target &&
           !has_overflow_.load(std::memory_order_acquire) &&
           !overflow_busy_.load(std::memory_order_acquire);
  };
  if (done()) [[likely]] return;
  for (int spin = 0; spin < 64; ++spin) {
    cpu_pause();
    if (done()) return;
  }
  os::g_guest_wait.set("waiting for the GX thread to finish");
  {
    std::unique_lock lock(wake_mutex_);
    guest_waiting_.store(true, std::memory_order_seq_cst);
    guest_cv_.wait(lock, [this, target] {
      return head_.load(std::memory_order_seq_cst) == target &&
             !has_overflow_.load(std::memory_order_seq_cst) &&
             !overflow_busy_.load(std::memory_order_seq_cst);
    });
    guest_waiting_.store(false, std::memory_order_release);
  }
  os::g_guest_wait.set(nullptr);
}

void Gpu::worker_loop() {
  os::set_interactive_thread();
  os::prepare_thread_for_crashes();  // it reads what the game points it to
  pending_.reserve(16384);
  std::vector<Op> local_overflow;
  u64 h = 0;

  for (;;) {
    if (stop_.load(std::memory_order_acquire)) [[unlikely]] return;

    const u64 t = tail_.load(std::memory_order_acquire);
    if (h != t) {
      constexpr u64 kMaxBatch = 1024;
      const u64 limit = std::min(t, h + kMaxBatch);
      while (h < limit) {
        const u32 meta = ring_meta_[h & kRingMask];
        if (meta & kMetaCpWriteBit) {
          cp_reg_write((meta >> 16) & 0x3FFFu, static_cast<u16>(meta));
          ++h;
          continue;
        }
        if (meta & kMetaSkipBit) {
          frontend_.set_skipping((meta & 1u) != 0);
          ++h;
          continue;
        }
        u64 batch_end = h + 1;
        while (batch_end < limit && ring_meta_[batch_end & kRingMask] == 0) ++batch_end;
        process_burst_batch(h, batch_end);
        h = batch_end;
      }
      head_.store(h, std::memory_order_seq_cst);
      if (guest_waiting_.load(std::memory_order_seq_cst)) [[unlikely]] {
        std::lock_guard lock(wake_mutex_);
        guest_cv_.notify_all();
      }
      continue;
    }

    if (has_overflow_.load(std::memory_order_acquire)) [[unlikely]] {
      local_overflow.clear();
      {
        std::lock_guard lock(wake_mutex_);
        local_overflow.swap(overflow_);
        if (!local_overflow.empty()) overflow_busy_.store(true, std::memory_order_seq_cst);
        has_overflow_.store(false, std::memory_order_seq_cst);
        if (guest_waiting_.load(std::memory_order_seq_cst)) guest_cv_.notify_all();
      }
      if (!local_overflow.empty()) {
        for (const Op& op : local_overflow) {
          switch (op.kind) {
            case Op::Kind::Burst: process_burst(op.bytes); break;
            case Op::Kind::CpWrite: cp_reg_write(op.offset, op.value); break;
            case Op::Kind::Skip: frontend_.set_skipping(op.value != 0); break;
          }
        }
        overflow_busy_.store(false, std::memory_order_seq_cst);
        if (guest_waiting_.load(std::memory_order_seq_cst)) {
          std::lock_guard lock(wake_mutex_);
          guest_cv_.notify_all();
        }
        continue;
      }
    }

    std::unique_lock lock(wake_mutex_);
    if (stop_.load(std::memory_order_acquire)) return;
    worker_sleeping_.store(true, std::memory_order_seq_cst);
    if (tail_.load(std::memory_order_seq_cst) != h || has_overflow_.load(std::memory_order_seq_cst)) {
      worker_sleeping_.store(false, std::memory_order_release);
      continue;
    }
    if (guest_waiting_.load(std::memory_order_seq_cst)) guest_cv_.notify_all();
    worker_cv_.wait(lock, [this, h] {
      return stop_.load(std::memory_order_acquire) ||
             tail_.load(std::memory_order_acquire) != h ||
             has_overflow_.load(std::memory_order_acquire);
    });
    worker_sleeping_.store(false, std::memory_order_release);
  }
}

void Gpu::decode_pending() {
  const std::size_t avail = pending_.size() - pending_pos_;
  if (avail == 0) return;
  const std::size_t used = decoder_.run(std::span<const u8>{pending_.data() + pending_pos_, avail});
  pending_pos_ += used;
  if (pending_pos_ == pending_.size()) {
    pending_.clear();
    pending_pos_ = 0;
  } else if (pending_pos_ >= 4096 || (pending_pos_ >= 256 && pending_pos_ * 2 >= pending_.size())) {
    const std::size_t rem = pending_.size() - pending_pos_;
    std::memmove(pending_.data(), pending_.data() + pending_pos_, rem);
    pending_.resize(rem);
    pending_pos_ = 0;
  }
}

void Gpu::process_burst_batch(u64 start, u64 end) {
  while (start < end) {
    const bool bp_enabled = (cp_ctrl_ & CTRL_BP_ENABLE) != 0;
    if (!(cp_ctrl_ & CTRL_GP_LINK) || !(cp_ctrl_ & CTRL_GP_READ_ENABLE) || rw_distance_ >= 32 ||
        (bp_enabled && rptr_ == breakpoint_)) {
      process_burst(ring_bytes_[start & kRingMask].data);
      ++start;
      continue;
    }
    // Pace every 64 bursts and stay contiguous within ring_bytes_ (no wrap).
    const std::size_t idx = static_cast<std::size_t>(start & kRingMask);
    const u32 until_pace = 64u - (bursts_ & 63u);
    const u64 until_wrap = kMaxQueued - idx;
    const u64 max_run = std::min<u64>({end - start, until_pace, until_wrap});
    u64 count = 0;
    if (!bp_enabled) {
      count = max_run;
    } else {
      u32 r = rptr_;
      while (count < max_run && r != breakpoint_) {
        r = (r == end_) ? base_ : r + 32;
        ++count;
      }
    }
    if (count == 0) {
      process_burst(ring_bytes_[idx].data);
      ++start;
      continue;
    }
    // Advance write and read pointers for all `count` bursts.
    u32 w = wptr_, r = rptr_;
    if (base_ <= end_ && w >= base_ && w <= end_ && r >= base_ && r <= end_ && ((w - base_) & 31u) == 0 &&
        ((r - base_) & 31u) == 0 && ((end_ - base_) & 31u) == 0) {
      const u64 span = u64{end_ - base_} + 32u;
      const u64 bytes = count * 32u;
      w = base_ + static_cast<u32>((u64{w - base_} + bytes) % span);
      r = base_ + static_cast<u32>((u64{r - base_} + bytes) % span);
    } else {
      for (u64 k = 0; k < count; ++k) {
        w = (w == end_) ? base_ : w + 32;
        r = (r == end_) ? base_ : r + 32;
      }
    }
    wptr_ = w;
    rptr_ = r;
    bursts_ += static_cast<u32>(count);
    start += count;
    if ((bursts_ & 63u) == 0) frontend_.wait_for_output();

    const u8* src = ring_bytes_[idx].data;
    const std::size_t nbytes = static_cast<std::size_t>(count) * 32;
    if (pending_.empty()) {
      // Zero-copy decode directly from the contiguous ring buffer slice.
      const std::size_t used = decoder_.run(std::span<const u8>{src, nbytes});
      if (used < nbytes) {
        const std::size_t rem = nbytes - used;
        pending_.resize(rem);
        std::memcpy(pending_.data(), src + used, rem);
        pending_pos_ = 0;
      }
    } else {
      const std::size_t old_size = pending_.size();
      pending_.resize(old_size + nbytes);
      std::memcpy(pending_.data() + old_size, src, nbytes);
      decode_pending();
    }
    update_cp_interrupt();
  }
}

void Gpu::process_burst(const u8* bytes) {
  // Paces the game: the guest thread waits for this one at the end of a frame
  // (GXDrawDone). A frame is many bursts, so not at every one.
  if ((++bursts_ & 63u) == 0) frontend_.wait_for_output();
  if (!(cp_ctrl_ & CTRL_GP_LINK)) {
    run();
    return;
  }
  // Linked: the CPU is writing into the FIFO the GPU reads.
  const bool behind = rw_distance_ >= 32;  // earlier bursts wait in RAM (a breakpoint, reading off)
  wptr_ = wptr_ == end_ ? base_ : wptr_ + 32;
  rw_distance_ += 32;
  if (behind || !(cp_ctrl_ & CTRL_GP_READ_ENABLE) || ((cp_ctrl_ & CTRL_BP_ENABLE) && rptr_ == breakpoint_)) {
    run();
    return;
  }
  // The burst itself, not what is in RAM by now.
  const std::size_t old_size = pending_.size();
  pending_.resize(old_size + 32);
  std::memcpy(pending_.data() + old_size, bytes, 32);
  rptr_ = rptr_ == end_ ? base_ : rptr_ + 32;
  rw_distance_ -= 32;
  decode_pending();
  update_cp_interrupt();
}

void Gpu::run() {
  if (running_) return;
  running_ = true;
  const bool bp_enabled = (cp_ctrl_ & CTRL_BP_ENABLE) != 0;
  while ((cp_ctrl_ & CTRL_GP_READ_ENABLE) && rw_distance_ >= 32) {
    if (bp_enabled && rptr_ == breakpoint_) break;
    u32 batched = 0;
    while (batched < 64 && rw_distance_ >= 32 && !(bp_enabled && rptr_ == breakpoint_)) {
      const u8* src = hw_.ram(rptr_, 32);
      if (!src) {
        std::fprintf(stderr, "[gx] FIFO read pointer out of range: %08X\n", rptr_);
        rw_distance_ = 0;
        break;
      }
      const std::size_t old_size = pending_.size();
      pending_.resize(old_size + 32);
      std::memcpy(pending_.data() + old_size, src, 32);
      rptr_ = rptr_ == end_ ? base_ : rptr_ + 32;
      rw_distance_ -= 32;
      ++batched;
    }
    if (batched == 0) break;
    decode_pending();
  }
  update_cp_interrupt();
  running_ = false;
}

void Gpu::update_cp_interrupt() {
  const bool breakpoint = (cp_ctrl_ & CTRL_BP_ENABLE) && (cp_ctrl_ & CTRL_BP_INT) && rptr_ == breakpoint_;
  const bool overflow = (cp_ctrl_ & CTRL_OVERFLOW_INT) && rw_distance_ > hi_watermark_;
  const bool underflow = (cp_ctrl_ & CTRL_UNDERFLOW_INT) && rw_distance_ < lo_watermark_;
  const bool asserted = (breakpoint || overflow || underflow) && (cp_ctrl_ & CTRL_GP_READ_ENABLE);
  if (asserted != cp_interrupt_) {
    cp_interrupt_ = asserted;
    hw_.set_interrupt(hw::INT_CP, asserted);
  }
}

// ---- Pixel engine ----------------------------------------------------------------------------

u16 Gpu::pe_reg_read(u32 offset) {
  switch (offset) {
    case PE_CTRL: return pe_ctrl_;
    case PE_TOKEN: return token_;
    default: return offset < pe_regs_.size() * 2 ? pe_regs_[offset / 2] : 0;
  }
}

void Gpu::pe_reg_write(u32 offset, u16 v) {
  switch (offset) {
    case PE_CTRL:
      if (v & PE_TOKEN_CLEAR) token_signaled_ = false;
      if (v & PE_FINISH_CLEAR) finish_signaled_ = false;
      pe_ctrl_ = v & (PE_TOKEN_ENABLE | PE_FINISH_ENABLE);
      update_pe_interrupts();
      break;
    case PE_TOKEN: break;  // read-only
    default:
      if (offset < pe_regs_.size() * 2) pe_regs_[offset / 2] = v;
      break;
  }
}

void Gpu::update_pe_interrupts() {
  hw_.set_interrupt(hw::INT_PE_TOKEN, token_signaled_ && (pe_ctrl_ & PE_TOKEN_ENABLE));
  hw_.set_interrupt(hw::INT_PE_FINISH, finish_signaled_ && (pe_ctrl_ & PE_FINISH_ENABLE));
}

void Gpu::signal(bool finish, bool token_interrupt, u16 token) {
  // On the worker: the game's side reads and clears these with the lock held.
  std::lock_guard lock(hw_.mutex());
  if (!finish) token_ = token;
  if (token_interrupt) token_signaled_ = true;
  if (finish) finish_signaled_ = true;
  update_pe_interrupts();
}

void Gpu::bp_write(u8 reg, u32 value) {
  switch (reg) {
    case BP_SET_DRAW_DONE:
      if ((value & 0xFF) == 0x02) signal(true, false, 0);
      break;
    case BP_PE_TOKEN_INT: signal(false, true, static_cast<u16>(value)); break;
    case BP_PE_TOKEN: signal(false, false, static_cast<u16>(value)); break;
    case BP_TRIGGER_EFB_COPY:
      if (value & (1u << 14)) copies_.fetch_add(1, std::memory_order_relaxed);  // copy to the XFB
      break;
    default: break;
  }
  frontend_.bp_write(reg, value);
}

void Gpu::draw(u8 primitive, u8 vat, u16 count, std::span<const u8> vertices) {
  // Only the worker writes it: no locked add.
  draws_.store(draws_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
  frontend_.draw(primitive, vat, count, vertices, decoder_.cp_regs());
}

}  // namespace gx
