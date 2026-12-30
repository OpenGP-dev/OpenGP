// SPDX-License-Identifier: GPL-3.0-or-later
//
// Based on Dolphin's DSP.cpp and DSPHLE (Copyright Dolphin Emulator Project,
// GPL-2.0-or-later).

#include "hw/dsp.h"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>

#include "dsp/ax.h"
#include "hw/ai.h"
#include "os/verbose.h"
#include "ppc/memory.h"

namespace hw {

namespace {

// DSP interface registers (offsets from 0xCC005000).
enum : u32 {
  MAIL_TO_DSP_HI = 0x00,
  MAIL_TO_DSP_LO = 0x02,
  MAIL_FROM_DSP_HI = 0x04,
  MAIL_FROM_DSP_LO = 0x06,
  CONTROL = 0x0A,
  AR_INFO = 0x12,
  AR_MODE = 0x16,
  AR_REFRESH = 0x1A,
  AR_DMA_MMADDR_H = 0x20,
  AR_DMA_MMADDR_L = 0x22,
  AR_DMA_ARADDR_H = 0x24,
  AR_DMA_ARADDR_L = 0x26,
  AR_DMA_CNT_H = 0x28,
  AR_DMA_CNT_L = 0x2A,
  AUDIO_DMA_START_HI = 0x30,
  AUDIO_DMA_START_LO = 0x32,
  AUDIO_DMA_CONTROL_LEN = 0x36,
  AUDIO_DMA_BLOCKS_LEFT = 0x3A,
};

// DSPCR bits
constexpr u16 CR_RESET = 0x0001;
constexpr u16 CR_HALT = 0x0004;
constexpr u16 CR_DMA_STATE = 0x0200;
constexpr u16 CR_INIT_CODE = 0x0400;
constexpr u16 CR_INIT = 0x0800;
constexpr u16 CR_INT_BITS = DspDevice::INT_AID | DspDevice::INT_ARAM | DspDevice::INT_DSP;
constexpr u16 CR_MASK_BITS = CR_INT_BITS << 1;

constexpr u32 kAramSize = 16 * 1024 * 1024;

// Hashes Dolphin uses for the boot ROM and init microcode (not real hashes).
constexpr u32 kCrcRom = 0x00000000;
constexpr u32 kCrcInit = 0x00000001;

// Dolphin's Common::HashEctor, which its DSP HLE uses to identify microcode.
u32 hash_ector(const u8* data, u32 len) {
  u32 crc = 0;
  for (u32 i = 0; i < len; ++i) {
    crc ^= data[i];
    crc = (crc << 3) | (crc >> 29);
  }
  return crc;
}

// A microcode that is not emulated. It announces itself the way the SDK's
// DSP task manager expects (DSP_INIT) and logs the mail it receives.
class TaskUcode : public DspUcode {
 public:
  using DspUcode::DspUcode;
  void initialize() override { dsp_.push_mail(DSP_INIT, true); }
  void handle_mail(u32 mail) override {
    if (logged_ < 32 && os::verbose()) {
      std::fprintf(stderr, "[dsp] ucode %08X: mail %08X (not emulated)\n", crc(), mail);
      ++logged_;
    }
  }
  const char* name() const override { return "not emulated"; }

 private:
  int logged_ = 0;
};

// The microcode __OSInitAudioSystem runs: it only says hello.
class InitUcode : public DspUcode {
 public:
  explicit InitUcode(DspDevice& dsp) : DspUcode(dsp, kCrcInit) {}
  void initialize() override { dsp_.push_mail(0x80544348); }
  void handle_mail(u32) override {}
  const char* name() const override { return "init"; }
};

// The DSP boot ROM: greets, then accepts a microcode upload sequence.
class RomUcode : public DspUcode {
 public:
  explicit RomUcode(DspDevice& dsp) : DspUcode(dsp, kCrcRom) {}
  void initialize() override { dsp_.push_mail(0x8071FEED); }
  const char* name() const override { return "rom"; }
  void handle_mail(u32 mail) override {
    if (next_ == 0) {
      if ((mail & 0xFFFF0000) != 0x80F30000) dsp_.push_mail(0xFEEE0000 | (mail & 0xFFFF));
      else next_ = mail;
      return;
    }
    switch (next_) {
      case 0x80F3A001: ram_address_ = mail; break;
      case 0x80F3A002: length_ = mail & 0xFFFF; break;
      case 0x80F3B002: dmem_length_ = mail & 0xFFFF; break;
      case 0x80F3C002: imem_address_ = mail & 0xFFFF; break;
      case 0x80F3D001:
        dsp_.boot_ucode(ram_address_, length_, imem_address_, dmem_length_, mail & 0xFFFF);
        return;  // this object has been replaced
      default: break;
    }
    next_ = 0;
  }

 private:
  u32 next_ = 0;
  u32 ram_address_ = 0, length_ = 0, dmem_length_ = 0, imem_address_ = 0;
};

}  // namespace

DspDevice::DspDevice(Hardware& hw) : Device(hw), aram_(kAramSize, 0) {
  dsp_control_ = CR_HALT | CR_INIT;
  set_ucode(std::make_unique<RomUcode>(*this));
}

// The replaced microcode may be the caller (switching from its mail
// handler), so it is kept alive until the next switch.
void DspDevice::set_ucode(std::unique_ptr<DspUcode> ucode) {
  mails_.clear();
  retired_ucode_ = std::move(ucode_);
  ucode_ = std::move(ucode);
  ucode_->initialize();
}

std::unique_ptr<DspUcode> DspDevice::make_ucode(u32 crc) {
  if (dsp::is_ax_ucode(crc)) return std::make_unique<dsp::AxUcode>(*this, crc);
  return std::make_unique<TaskUcode>(*this, crc);
}

void DspDevice::boot_ucode(u32 ram_address, u32 length, u32 imem_address, u32 dmem_length, u32 start_pc) {
  const u8* code = hw_.ram(ram_address, length);
  const u32 crc = code ? hash_ector(code, length) : 0;
  auto ucode = make_ucode(crc);
  if (os::verbose())
    std::fprintf(stderr, "[dsp] booting ucode: crc %08X (%s), %u bytes from %08X (imem %04X, dmem %u, pc %04X)\n",
               crc, ucode->name(), length, ram_address, imem_address, dmem_length, start_pc);
  set_ucode(std::move(ucode));
}

void DspDevice::swap_ucode(u32 crc) {
  mails_.clear();
  retired_ucode_ = std::move(ucode_);
  if (last_ucode_ && last_ucode_->crc() == crc) {
    ucode_ = std::move(last_ucode_);
    if (ucode_->needs_resume) {
      ucode_->needs_resume = false;
      push_mail(DspUcode::DSP_RESUME, true);
    }
    return;
  }
  if (!last_ucode_) last_ucode_ = std::move(retired_ucode_);
  ucode_ = make_ucode(crc);
  if (os::verbose()) std::fprintf(stderr, "[dsp] switching to ucode %08X (%s)\n", crc, ucode_->name());
  ucode_->initialize();
}

void DspDevice::reset_ucode() { set_ucode(std::make_unique<RomUcode>(*this)); }

void DspUcode::prepare_boot_ucode(u32 mail) {
  // The mails: MRAM destination, size and DRAM source (for saving DSP memory,
  // not emulated); IRAM source, size, destination and start PC; DRAM source,
  // size and destination.
  if (boot_steps_ == 3) boot_iram_addr_ = mail;
  if (boot_steps_ == 4) boot_iram_size_ = mail & 0xFFFF;
  if (++boot_steps_ < 10) return;
  boot_steps_ = 0;
  upload_in_progress_ = false;
  needs_resume = true;
  const u8* code = dsp_.ram(boot_iram_addr_, boot_iram_size_);
  dsp_.swap_ucode(code ? hash_ector(code, boot_iram_size_) : 0);
}

void DspDevice::push_mail(u32 mail, bool interrupt, u64 delay) {
  if (interrupt) {
    if (!mails_.empty()) mails_.front().second = true;
    else if (delay) hw_.schedule_after(delay, [this] { raise(INT_DSP); });
    else raise(INT_DSP);
  }
  mails_.emplace_back(mail, false);
}

void DspDevice::raise(u16 interrupt_bit) {
  control_ |= interrupt_bit & CR_INT_BITS;
  update_interrupts();
}

void DspDevice::update_interrupts() {
  const bool active = ((control_ >> 1) & control_ & CR_INT_BITS) != 0;
  hw_.set_interrupt(hw::INT_DSP, active);  // the PI cause, not DspDevice::INT_DSP
}

u16 DspDevice::read_control() {
  if ((dsp_control_ & CR_INIT_CODE) && hw_.timebase() >= init_code_clear_time_) dsp_control_ &= ~CR_INIT_CODE;
  return static_cast<u16>((control_ & ~kDspSideMask) | (dsp_control_ & kDspSideMask));
}

void DspDevice::write_control(u16 value) {
  // DSP side (Dolphin DSPHLE::DSP_WriteControlRegister).
  u16 dsp = value & kDspSideMask;
  halted_ = (dsp & CR_HALT) != 0;
  if (dsp & CR_RESET) {
    reset_ucode();
    dsp &= ~CR_RESET;
    audio_control_ = 0;
  }
  if ((dsp_control_ & CR_INIT) && !(dsp & CR_INIT)) {
    // Clearing DSPInit runs the init microcode copied to 0x81000000.
    set_ucode(std::make_unique<InitUcode>(*this));
    dsp |= CR_INIT_CODE;
    init_code_clear_time_ = hw_.timebase() + 130;
  }
  dsp_control_ = dsp;

  // CPU side: masks and DMA state are written; interrupt bits are cleared by writing 1.
  control_ = static_cast<u16>((control_ & (CR_INT_BITS | CR_DMA_STATE)) | (value & CR_MASK_BITS));
  control_ &= static_cast<u16>(~(value & CR_INT_BITS));
  update_interrupts();
}

u16 DspDevice::read16(u32 offset) {
  switch (offset) {
    case MAIL_TO_DSP_HI: return static_cast<u16>(cpu_mailbox_ >> 16);
    case MAIL_TO_DSP_LO: return static_cast<u16>(cpu_mailbox_);
    case MAIL_FROM_DSP_HI:
      if (!halted_ && !mails_.empty()) last_mail_ = mails_.front().first;
      return static_cast<u16>(last_mail_ >> 16);
    case MAIL_FROM_DSP_LO: {
      if (!halted_ && !mails_.empty()) {
        last_mail_ = mails_.front().first;
        const bool interrupt = mails_.front().second;
        mails_.pop_front();
        if (interrupt) raise(INT_DSP);
      }
      last_mail_ &= ~0x80000000u;  // the next high read shows no mail
      return static_cast<u16>(last_mail_);
    }
    case CONTROL: return read_control();
    case AR_INFO: return ar_info_;
    case AR_MODE: return ar_mode_;
    case AR_REFRESH: return ar_refresh_;
    case AR_DMA_MMADDR_H: return static_cast<u16>(ar_mmaddr_ >> 16);
    case AR_DMA_MMADDR_L: return static_cast<u16>(ar_mmaddr_);
    case AR_DMA_ARADDR_H: return static_cast<u16>(ar_araddr_ >> 16);
    case AR_DMA_ARADDR_L: return static_cast<u16>(ar_araddr_);
    case AR_DMA_CNT_H: return static_cast<u16>(ar_cnt_ >> 16);
    case AR_DMA_CNT_L: return static_cast<u16>(ar_cnt_);
    case AUDIO_DMA_START_HI: return static_cast<u16>(audio_source_ >> 16);
    case AUDIO_DMA_START_LO: return static_cast<u16>(audio_source_);
    case AUDIO_DMA_CONTROL_LEN: return audio_control_;
    case AUDIO_DMA_BLOCKS_LEFT: {
      // Zero-based count of blocks left in the current buffer.
      if (!(audio_control_ & 0x8000) || audio_blocks_left_ == 0) return 0;
      const u64 elapsed = (hw_.timebase() - audio_block_start_) / audio_block_ticks_;
      const u64 left = elapsed >= audio_blocks_left_ ? 0 : audio_blocks_left_ - elapsed;
      return static_cast<u16>(left > 0 ? left - 1 : 0);
    }
    default: return 0;
  }
}

void DspDevice::write16(u32 offset, u16 v) {
  switch (offset) {
    case MAIL_TO_DSP_HI: cpu_mailbox_ = (cpu_mailbox_ & 0xFFFF) | (u32{v} << 16); break;
    case MAIL_TO_DSP_LO:
      cpu_mailbox_ = (cpu_mailbox_ & 0xFFFF0000) | v;
      if (ucode_) ucode_->handle_mail(cpu_mailbox_);
      cpu_mailbox_ &= 0x7FFFFFFF;  // processed
      break;
    case CONTROL: write_control(v); break;
    case AR_INFO: ar_info_ = v & 0x7F; break;
    case AR_REFRESH: ar_refresh_ = v & 0x7FF; break;
    case AR_DMA_MMADDR_H: ar_mmaddr_ = (ar_mmaddr_ & 0xFFFF) | (u32{v & 0x3FFu} << 16); break;
    case AR_DMA_MMADDR_L: ar_mmaddr_ = (ar_mmaddr_ & 0xFFFF0000) | (v & 0xFFE0u); break;
    case AR_DMA_ARADDR_H: ar_araddr_ = (ar_araddr_ & 0xFFFF) | (u32{v & 0x3FFu} << 16); break;
    case AR_DMA_ARADDR_L: ar_araddr_ = (ar_araddr_ & 0xFFFF0000) | (v & 0xFFE0u); break;
    case AR_DMA_CNT_H: ar_cnt_ = (ar_cnt_ & 0xFFFF) | (u32{v & 0x83FFu} << 16); break;
    case AR_DMA_CNT_L:
      ar_cnt_ = (ar_cnt_ & 0xFFFF0000) | (v & 0xFFE0u);
      do_aram_dma();
      break;
    case AUDIO_DMA_START_HI: audio_source_ = (audio_source_ & 0xFFFF) | (u32{v & 0x3FFu} << 16); break;
    case AUDIO_DMA_START_LO: audio_source_ = (audio_source_ & 0xFFFF0000) | (v & 0xFFE0u); break;
    case AUDIO_DMA_CONTROL_LEN: {
      const bool was_enabled = audio_control_ & 0x8000;
      audio_control_ = v;
      if (!was_enabled && (v & 0x8000)) start_audio_dma();
      break;
    }
    default: break;
  }
}

u32 DspDevice::read(u32 offset, u32 size) {
  if (size == 4) return (u32{read16(offset)} << 16) | read16(offset + 2);
  return read16(offset & ~1u);
}

void DspDevice::write(u32 offset, u32 value, u32 size) {
  if (size == 4) {
    write16(offset, static_cast<u16>(value >> 16));
    write16(offset + 2, static_cast<u16>(value));
  } else {
    write16(offset & ~1u, static_cast<u16>(value));
  }
}

// ARAM DMA completes instantly; its interrupt is delivered at the next safe point.
void DspDevice::do_aram_dma() {
  const bool to_mram = ar_cnt_ & 0x80000000;
  const u32 count = ar_cnt_ & 0x03FFFFE0;
  const u32 mm = ar_mmaddr_ & 0x03FFFFFF;
  const u32 ar = ar_araddr_ & 0x03FFFFFF;
  const u32 mask = kAramSize - 1;
  const u32 mem1_size = hw_.mem1_size();
  if (count && mm < mem1_size) {
    // Clamp to the 32-byte blocks that fall within MEM1 (matches per-block hw_.ram checks).
    const u32 in_ram = std::min(count, (mem1_size - mm) & ~31u);
    if (u8* ram = in_ram ? hw_.ram(mm, in_ram) : nullptr) {
      u32 done = 0;
      while (done < in_ram) {
        const u32 ar_off = (ar + done) & mask;
        const u32 chunk = std::min(in_ram - done, kAramSize - ar_off);
        if (to_mram) std::memcpy(ram + done, aram_.data() + ar_off, chunk);
        else std::memcpy(aram_.data() + ar_off, ram + done, chunk);
        done += chunk;
      }
    }
  }
  ar_mmaddr_ = mm + count;
  ar_araddr_ = ar + count;
  ar_cnt_ &= 0x80000000;
  raise(INT_ARAM);
}

// The audio DMA plays a buffer of 32-byte blocks from main RAM. When a buffer
// starts, its address and length are latched and the AID interrupt fires, so
// the game can set up the next buffer; when it ends, the next one is latched.
void DspDevice::start_audio_dma() {
  if (audio_event_) hw_.cancel(audio_event_);
  // Dolphin: some games crash if this comes sooner than ~87 CPU cycles.
  hw_.schedule_after(8, [this] { raise(INT_AID); });
  latch_audio_dma(hw_.timebase());
}

void DspDevice::latch_audio_dma(u64 start) {
  if (!ai_) [[unlikely]] ai_ = hw_.device<AiDevice>();
  const u32 rate = ai_ ? ai_->dma_sample_rate() : 32000;
  audio_block_ticks_ = 8 * kTimebaseHz / rate;
  audio_blocks_left_ = audio_control_ & 0x7FFF;
  audio_block_start_ = start;
  // An empty buffer replays its first block.
  const u32 blocks = audio_blocks_left_ ? audio_blocks_left_ : 1;
  audio_buffer_end_ = start + audio_block_ticks_ * blocks;
  audio_event_ = hw_.schedule_at(audio_buffer_end_, [this] { audio_dma_done(); });

  // The buffer's contents are final once it starts: the game writes the next.
  if (!audio_sink_) return;
  const u32 frames = blocks * 8;
  const u8* src = hw_.ram(audio_source_, frames * 4);
  audio_samples_.resize(frames * 2);
  s16* dst = audio_samples_.data();
  if (src) {
    // Big-endian 16-bit samples, right channel first: [R_hi, R_lo, L_hi, L_lo].
    if constexpr (std::endian::native == std::endian::little) {
      // Byte-swapping each 32-bit frame yields (R << 16) | L, which in
      // little-endian memory is [L_lo, L_hi, R_lo, R_hi] = (left, right).
      for (u32 i = 0; i < frames; ++i) {
        const u32 lr = ppc::load_be<u32>(src + 4 * i);
        std::memcpy(dst + 2 * i, &lr, sizeof(lr));
      }
    } else {
      for (u32 i = 0; i < frames; ++i) {
        dst[2 * i + 0] = static_cast<s16>((src[4 * i + 2] << 8) | src[4 * i + 3]);
        dst[2 * i + 1] = static_cast<s16>((src[4 * i + 0] << 8) | src[4 * i + 1]);
      }
    }
  } else {
    std::memset(dst, 0, frames * 2 * sizeof(s16));
  }
  audio_sink_(dst, frames, rate);
}

void DspDevice::audio_dma_done() {
  audio_event_ = 0;
  if (!(audio_control_ & 0x8000)) return;
  raise(INT_AID);
  // The next buffer starts where this one ended, not when this event ran, so
  // that the timer thread's lateness does not add up (the sound would slow
  // down). After a long stall, start again from now.
  const u64 now = hw_.timebase();
  const bool stalled = now > audio_buffer_end_ + kTimebaseHz / 20;
  latch_audio_dma(stalled ? now : audio_buffer_end_);
}

}  // namespace hw
