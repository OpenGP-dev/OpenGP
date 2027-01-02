// SPDX-License-Identifier: GPL-3.0-or-later
//
// The graphics processor's front end: the command processor (CP, 0xCC000000)
// that reads the GX FIFO, and the pixel engine (PE, 0xCC001000) registers
// with the draw-done ("finish") and token interrupts that games wait on.
//
// FIFO data is decoded as soon as the CPU writes it (the FIFO is normally
// linked to the CPU's write-gather pipe). Register loads and draws go to the
// rendering front end (gx/frontend.h), which builds frames for the renderer.
// Based on Dolphin's CommandProcessor.cpp and PixelEngine.cpp (Copyright
// Dolphin Emulator Project, GPL-2.0-or-later).
#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "gx/decoder.h"
#include "gx/frontend.h"
#include "hw/hardware.h"

namespace gx {

class Gpu : public Sink {
 public:
  explicit Gpu(hw::Hardware& hw);
  ~Gpu() override;

  // Register blocks to map at 0x0000 (CP) and 0x1000 (PE).
  std::unique_ptr<hw::Device> make_cp_device();
  std::unique_ptr<hw::Device> make_pe_device();

  // Called after each 32-byte burst of the write-gather pipe lands in RAM.
  // `bytes` is the burst.
  void on_gather_burst(const u8* bytes);

  u64 frames() const { return copies_.load(std::memory_order_relaxed); }  // EFB copies
  u64 draws() const { return draws_.load(std::memory_order_relaxed); }

  // CPU access to the EFB (0xC8000000-0xC8FFFFFF).
  u32 efb_read(u32 address) {
    flush();
    return frontend_.efb_read(address, pe_regs_[0x08 / 2] & 3);
  }
  void efb_write(u32 address, u32 value) {
    flush();
    frontend_.efb_write(address, value);
  }

  // Slow PC mode: Frontend::set_skipping(), once what the game has sent so far
  // is done, so that it is the frame the game means that is left out.
  void set_skipping(bool on);

  // Where rendered frames go (nullptr: register state only, nothing drawn).
  void set_output(FrameOutput* output) { frontend_.set_output(output); }
  Frontend& frontend() { return frontend_; }

  // Sink
  void bp_write(u8 reg, u32 value) override;
  void xf_write(u16 address, std::span<const u8> words) override { frontend_.xf_write(address, words); }
  void indexed_load(u8 opcode, u32 value) override { frontend_.indexed_load(opcode, value, decoder_.cp_regs()); }
  void draw(u8 primitive, u8 vat, u16 count, std::span<const u8> vertices) override;

 private:
  friend class CpDevice;
  friend class PeDevice;

  // CP
  u16 cp_reg_read(u32 offset);
  void cp_reg_write(u32 offset, u16 value);
  void run();  // consumes the FIFO from the read pointer
  void update_cp_interrupt();
  u32 distance() const;

  // PE
  u16 pe_reg_read(u32 offset);
  void pe_reg_write(u32 offset, u16 value);
  void update_pe_interrupts();
  void signal(bool finish, bool token_interrupt, u16 token);

  static std::span<const u8> read_display_list(void* context, u32 address, u32 size);
  static const u8* read_memory(void* context, u32 address, u32 size);

  hw::Hardware& hw_;
  Frontend frontend_;
  Decoder decoder_;
  bool running_ = false;                                 // guards against re-entry while decoding
  std::vector<u8, DefaultInitAllocator<u8>> pending_;    // FIFO bytes not yet forming a complete command
  std::size_t pending_pos_ = 0;                          // read cursor into pending_

  // CP registers
  u16 cp_ctrl_ = 0x0010;  // linked, reads disabled
  u16 perf_select_ = 0, unk_0a_ = 0;
  u32 base_ = 0, end_ = 0, hi_watermark_ = 0x03FFFFE0, lo_watermark_ = 0;
  u32 rw_distance_ = 0, wptr_ = 0, rptr_ = 0, breakpoint_ = 0;
  bool cp_interrupt_ = false;

  // PE registers
  std::array<u16, 0x30 / 2> pe_regs_{};
  u16 pe_ctrl_ = 0;  // token/finish interrupt enables
  u16 token_ = 0;
  bool token_signaled_ = false, finish_signaled_ = false;

  std::atomic<u64> copies_{0}, draws_{0};

  // The command processor runs on its own thread: the guest thread queues the
  // FIFO's bursts and the CP register writes, in order, and goes on with the
  // game while the worker decodes them and builds the frame. The worker owns
  // the CP state, the decoder and the front end; the guest thread touches them
  // only after flush(), when the worker has nothing left to do.
  //
  // The PE registers are not queued. The game acknowledges an interrupt by
  // writing PE_CTRL, and on hardware that clears the ones raised so far, not
  // the ones that commands still in the FIFO will raise. They are guarded by
  // the hardware's lock, which every register access holds.
  struct alignas(8) Op {
    enum class Kind : u8 { Burst, CpWrite, Skip };
    u8 bytes[32];
    u16 offset, value;
    Kind kind;
  };
  // Power-of-two SPSC ring buffer (2 MiB of 32-byte bursts). Separate
  // 32-byte-aligned payload and 4-byte metadata arrays eliminate cache-line
  // straddling and let the worker decode contiguous burst runs zero-copy.
  static constexpr std::size_t kMaxQueued = 65536;
  static constexpr std::size_t kRingMask = kMaxQueued - 1;
  static_assert((kMaxQueued & kRingMask) == 0);
  // Metadata word: 0 = Burst; bit 31 set = CpWrite ((offset << 16) | value);
  // bit 30 set = Skip (bit 0 = on).
  static constexpr u32 kMetaCpWriteBit = 1u << 31;
  static constexpr u32 kMetaSkipBit = 1u << 30;
  struct alignas(32) BurstBytes {
    u8 data[32];
  };

  void enqueue_cp_write(u32 offset, u16 value);
  void wake_worker();
  void wait_for_room(u64 tail);
  void wait_for_overflow();
  // Waits until the worker has done everything queued. Never with the
  // hardware's lock held: the worker takes it to raise interrupts.
  void flush();
  void worker_loop();
  void process_burst(const u8* bytes);
  void process_burst_batch(u64 start, u64 end);
  void decode_pending();

  std::unique_ptr<BurstBytes[]> ring_bytes_;
  std::unique_ptr<u32[]> ring_meta_;

  // Producer-owned cache line (guest thread; 128B avoids false sharing on Apple Silicon).
  alignas(128) std::atomic<u64> tail_{0};
  u64 head_cache_ = 0;

  // Consumer-owned cache line (GX worker thread).
  alignas(128) std::atomic<u64> head_{0};

  // Sleep/wake and rare overflow synchronization.
  alignas(128) std::atomic<bool> worker_sleeping_{false};
  std::atomic<bool> guest_waiting_{false};
  std::atomic<bool> has_overflow_{false};
  std::atomic<bool> overflow_busy_{false};
  std::atomic<bool> stop_{false};
  std::mutex wake_mutex_;
  std::condition_variable worker_cv_, guest_cv_;
  std::vector<Op> overflow_;
  u32 bursts_ = 0;
  std::thread worker_;  // last: it uses all of the above
};

}  // namespace gx
