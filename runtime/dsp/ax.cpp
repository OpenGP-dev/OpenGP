// SPDX-License-Identifier: GPL-3.0-or-later
//
// Ported from Dolphin's Core/HW/DSPHLE/UCodes/AX.cpp, AXVoice.h and
// AXStructs.h (Copyright 2008 Dolphin Emulator Project, GPL-2.0-or-later).

#include "dsp/ax.h"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>

#include "ppc/memory.h"

namespace dsp {

namespace {

// AX versions whose command lists and PB layout this implementation handles
// (Dolphin's UCodeFactory).
constexpr u32 kCrcOldAx = 0x4E8A8B21;  // no low-pass filter in the PB, older mixer control bits

// The mixer_control field of a PB means different things in different AX
// versions; it is converted to these bits.
enum : u32 {
  MIX_MAIN_L = 0x000001,
  MIX_MAIN_L_RAMP = 0x000002,
  MIX_MAIN_R = 0x000004,
  MIX_MAIN_R_RAMP = 0x000008,
  MIX_MAIN_S = 0x000010,
  MIX_MAIN_S_RAMP = 0x000020,
  MIX_AUXA_L = 0x000040,
  MIX_AUXA_L_RAMP = 0x000080,
  MIX_AUXA_R = 0x000100,
  MIX_AUXA_R_RAMP = 0x000200,
  MIX_AUXA_S = 0x000400,
  MIX_AUXA_S_RAMP = 0x000800,
  MIX_AUXB_L = 0x001000,
  MIX_AUXB_L_RAMP = 0x002000,
  MIX_AUXB_R = 0x004000,
  MIX_AUXB_R_RAMP = 0x008000,
  MIX_AUXB_S = 0x010000,
  MIX_AUXB_S_RAMP = 0x020000,
  MIX_ALL_RAMPS = 0xAAAAAA,
};

// Command list opcodes.
enum : u16 {
  CMD_SETUP = 0x00,
  CMD_DL_AND_VOL_MIX = 0x01,
  CMD_PB_ADDR = 0x02,
  CMD_PROCESS = 0x03,
  CMD_MIX_AUXA = 0x04,
  CMD_MIX_AUXB = 0x05,
  CMD_UPLOAD_LRS = 0x06,
  CMD_SET_LR = 0x07,
  CMD_UNK_08 = 0x08,
  CMD_MIX_AUXB_NOWRITE = 0x09,
  CMD_UNK_0A = 0x0A,
  CMD_UNK_0B = 0x0B,
  CMD_UNK_0C = 0x0C,
  CMD_MORE = 0x0D,
  CMD_OUTPUT = 0x0E,
  CMD_END = 0x0F,
  CMD_MIX_AUXB_LR = 0x10,
  CMD_SET_OPPOSITE_LR = 0x11,
  CMD_COMPRESSOR = 0x12,
  CMD_SEND_AUX_AND_MIX = 0x13,
};

constexpr u32 MAIL_CMDLIST = 0xBABE0000;
constexpr u32 MAIL_CMDLIST_MASK = 0xFFFF0000;

enum : u16 { SRCTYPE_POLYPHASE = 0, SRCTYPE_LINEAR = 1, SRCTYPE_NEAREST = 2 };

// Time from a command list to the DSP's "done" mail: the empty-list cost
// (Dolphin: 2500 CPU cycles), in time base ticks.
constexpr u64 kCmdListTicks = 2500 * hw::kTimebaseHz / 486000000;

inline s32 clamp16_i32(s32 v) {
  return (static_cast<s16>(v) != v) ? (0x7FFF ^ (v >> 31)) : v;
}

inline s16 clamp16_s32(s32 v) { return static_cast<s16>(clamp16_i32(v)); }

enum : u16 { SIZE_4BIT = 0, SIZE_8BIT = 1, SIZE_16BIT = 2 };
enum : u16 { DECODE_ADPCM = 0, DECODE_MMIO_PCM_NO_INC = 1, DECODE_PCM = 2, DECODE_MMIO_PCM_INC = 3 };

inline u16 load16(const u8* base, size_t byte_off) { return ppc::load_be<u16>(base + byte_off); }
inline void store16(u8* base, size_t byte_off, u16 v) { ppc::store_be<u16>(base + byte_off, v); }

}  // namespace

bool is_ax_ucode(u32 crc) {
  switch (crc) {
    case 0x3AD3B7AC:  // Mario Kart Arcade GP 2 (MusyX); Naruto 3, Paper Mario: TTYD
    case 0x3DAF59B9:  // Alien Hominid
    case 0x4E8A8B21:  // older AX: Crazy Taxi, Monkey Ball, Smash Bros. Melee, ...
    case 0x07F88145:  // F-Zero GX, Ikaruga, Soul Calibur 2, ...
    case 0xE2136399:  // Billy Hatcher, Mario Party 5, 1080 Avalanche, ...
      return true;
    default: return false;
  }
}

// --- Parameter blocks --------------------------------------------------------------------

struct VolumeData {
  u16 volume;
  u16 volume_delta;
};

// One voice's parameter block, as u16 words (byte-swapped on load). Update
// lists patch it by word offset.
struct AxUcode::Pb {
  u16 next_pb_hi, next_pb_lo;
  u16 this_pb_hi, this_pb_lo;
  u16 src_type;  // sample rate converter: polyphase, linear, none
  u16 coef_select;
  u16 mixer_control;
  u16 running;    // 1 = playing
  u16 is_stream;  // 1 = stream, else one-shot

  // The odd order of the surround volumes lets the microcode mix two at once.
  struct {
    VolumeData main_left, main_right;
    VolumeData auxA_left, auxA_right;
    VolumeData auxB_left, auxB_right;
    VolumeData auxB_surround, main_surround, auxA_surround;
  } mixer;
  struct {
    u16 on, addr_hi, addr_lo, offset_left, offset_right, target_left, target_right;
  } initial_time_delay;
  // Per-millisecond parameter updates (for MIDI timing within a frame).
  struct {
    u16 num_updates[5];
    u16 data_hi, data_lo;  // in main RAM: pairs of (word offset, value)
  } updates;
  // Last sample of each mix, for de-popping voices that stop.
  struct {
    s16 main_left, auxA_left, auxB_left;
    s16 main_right, auxA_right, auxB_right;
    s16 main_surround, auxA_surround, auxB_surround;
  } dpop;
  struct {
    s16 cur_volume;        // volume at the start of the frame
    s16 cur_volume_delta;  // per sample
  } vol_env;
  u16 unknown3[3];
  struct {
    u16 looping;
    u16 sample_format;
    u16 loop_addr_hi, loop_addr_lo;
    u16 end_addr_hi, end_addr_lo;  // inclusive
    u16 cur_addr_hi, cur_addr_lo;
  } audio_addr;
  struct {
    s16 coefs[16];
    u16 gain;
    u16 pred_scale;
    s16 yn1, yn2;
  } adpcm;
  struct {
    u16 ratio_hi, ratio_lo;  // input/output ratio, 16.16
    u16 cur_addr_frac;
    s16 last_samples[4];
  } src;
  struct {
    u16 pred_scale;
    u16 yn1, yn2;
  } adpcm_loop_info;
  struct {
    u16 on;
    s16 yn1;
    u16 a0;
    s16 b0;
  } lpf;  // not in the older AX layout
  u16 loop_counter;
  u16 padding[24];
};

#define HILO(name) ((u32{name##_hi} << 16) | name##_lo)

// Direct inline ARAM accelerator for AX voices: avoids per-sample virtual
// dispatch and decodes contiguous ADPCM frames and PCM16/PCM8 runs in batches
// while preserving bit-exact hardware/Accelerator semantics.
struct AxUcode::FastAccelerator {
  const u8* aram;
  u32 aram_size;
  u32 aram_mask;
  u32 start_addr;
  u32 end_addr;
  u32 cur_addr;
  u16 format;
  s16 gain;
  s16 yn1;
  s16 yn2;
  u16 pred_scale;
  bool reads_stopped;
  Pb* pb;

  void on_end() {
    if (pb->audio_addr.looping) {
      pred_scale = pb->adpcm_loop_info.pred_scale & 0x7F;
      if (pb->is_stream != 1) {
        yn1 = static_cast<s16>(pb->adpcm_loop_info.yn1);
        yn2 = static_cast<s16>(pb->adpcm_loop_info.yn2);
      } else {
        // Streams keep their history; rewriting YN2 resumes the reads.
        pb->loop_counter++;
      }
      reads_stopped = false;
    } else {
      pb->running = 0;
    }
  }

  u16 current_sample_generic() const {
    switch (format & 3) {
      case SIZE_4BIT: {
        const u16 byte = aram[(cur_addr >> 1) & aram_mask];
        return (cur_addr & 1) ? (byte & 0xF) : (byte >> 4);
      }
      case SIZE_8BIT: return aram[cur_addr & aram_mask];
      case SIZE_16BIT:
        return static_cast<u16>((u16{aram[(cur_addr * 2) & aram_mask]} << 8) |
                                aram[(cur_addr * 2 + 1) & aram_mask]);
      default: return 0;
    }
  }

  u16 read_sample_generic(const s16* coefs) {
    if (reads_stopped) return 0;

    const u16 decode = (format >> 2) & 3;
    s16 raw = (decode == DECODE_MMIO_PCM_NO_INC || decode == DECODE_MMIO_PCM_INC)
                  ? 0
                  : static_cast<s16>(current_sample_generic());
    const int coef_idx = (pred_scale >> 4) & 7;
    const s32 coef1 = coefs[coef_idx * 2 + 0];
    const s32 coef2 = coefs[coef_idx * 2 + 1];

    u16 val = 0;
    u8 step_size = 0;
    if (decode == DECODE_ADPCM) {
      raw &= 0xF;
      if (raw >= 8) raw -= 16;
      const int scale = 1 << (pred_scale & 0xF);
      val = static_cast<u16>(clamp16_s32(scale * raw + ((0x400 + coef1 * yn1 + coef2 * yn2) >> 11)));
      step_size = 2;
      yn2 = yn1;
      yn1 = static_cast<s16>(val);
      cur_addr += 1;

      if ((end_addr & 0xF) == 0x0 && cur_addr == end_addr) {
        cur_addr = start_addr + 1;
      } else if ((end_addr & 0xF) == 0x1 && cur_addr == end_addr - 1) {
        cur_addr = start_addr;
      } else if ((cur_addr & 15) == 0) {
        pred_scale = aram[((cur_addr & ~15u) >> 1) & aram_mask];
        cur_addr += 2;
        step_size += 2;
      }
    } else {
      int gain_shift = 0;
      switch ((format >> 4) & 3) {
        case 0: gain_shift = 11; break;
        case 1: gain_shift = 0; break;
        case 2: gain_shift = 16; break;
        default: break;
      }
      const s32 val32 = ((static_cast<s32>(gain) * raw) >> gain_shift) +
                        (((coef1 * yn1) >> gain_shift) + ((coef2 * yn2) >> gain_shift));
      val = static_cast<u16>(val32);
      yn2 = yn1;
      yn1 = static_cast<s16>(val);
      step_size = 2;
      if (decode != DECODE_MMIO_PCM_NO_INC) cur_addr += 1;
    }

    if (cur_addr == end_addr + step_size - 1) {
      cur_addr = start_addr;
      reads_stopped = true;
      on_end();
    }

    cur_addr &= 0xBFFFFFFF;
    return val;
  }

  s16 read_adpcm_step(const s16* coefs) {
    const u8 byte = aram[(cur_addr >> 1) & aram_mask];
    const s32 raw = (cur_addr & 1u) ? (static_cast<s8>(byte << 4) >> 4) : (static_cast<s8>(byte) >> 4);
    const int coef_idx = (pred_scale >> 4) & 7;
    const s32 c1 = coefs[coef_idx * 2 + 0];
    const s32 c2 = coefs[coef_idx * 2 + 1];
    const s32 scale = 1 << (pred_scale & 0xF);
    const s16 val = clamp16_s32(scale * raw + ((0x400 + c1 * yn1 + c2 * yn2) >> 11));
    u8 step_size = 2;
    yn2 = yn1;
    yn1 = val;
    cur_addr += 1;

    if ((end_addr & 0xF) == 0x0 && cur_addr == end_addr) {
      cur_addr = start_addr + 1;
    } else if ((end_addr & 0xF) == 0x1 && cur_addr == end_addr - 1) {
      cur_addr = start_addr;
    } else if ((cur_addr & 15) == 0) {
      pred_scale = aram[((cur_addr & ~15u) >> 1) & aram_mask];
      cur_addr += 2;
      step_size += 2;
    }

    if (cur_addr == end_addr + step_size - 1) {
      cur_addr = start_addr;
      reads_stopped = true;
      on_end();
    }

    cur_addr &= 0xBFFFFFFF;
    return val;
  }

  void read_batch_adpcm(const s16* __restrict coefs, s16* __restrict dst, u32 count) {
    const u8* const aram_ptr = aram;
    const u32 mask = aram_mask;
    const u32 end = end_addr;
    u32 cur = cur_addr;
    u16 ps = pred_scale;
    s32 y1 = yn1;
    s32 y2 = yn2;

    u32 out_idx = 0;
    while (out_idx < count) {
      if (reads_stopped) {
        std::memset(dst + out_idx, 0, (count - out_idx) * sizeof(s16));
        break;
      }
      if (cur <= end) {
        // Full 14-sample ADPCM frame burst: cur is at nibble 2, and end
        // lies strictly beyond the next frame's header so no end/loop quirk fires.
        if ((cur & 15u) == 2u && count - out_idx >= 14u && end >= (cur | 15u) + 3u) {
          do {
            const u8* fp = aram_ptr + ((cur >> 1) & mask);
            const int coef_idx = (ps >> 4) & 7;
            const s32 c1 = coefs[coef_idx * 2 + 0];
            const s32 c2 = coefs[coef_idx * 2 + 1];
            const int shift = ps & 0xF;
            s16* out = dst + out_idx;
            if (shift <= 12 && static_cast<u32>(c1 + 16384) < 32768u && static_cast<u32>(c2 + 16384) < 32768u) {
              const int shift11 = shift + 11;
              for (int b = 0; b < 7; ++b) {
                const u8 byte = fp[b];
                // Fold (n << shift) and 0x400 into pre = ((n << (shift+11)) + 0x400) + c2 * y2
                // so the critical path from y1 is only a single madd + asr #11 + clamp16.
                const s32 pre0 = (((static_cast<s8>(byte) >> 4) << shift11) + 0x400) + c2 * y2;
                const s32 v0 = clamp16_i32((pre0 + c1 * y1) >> 11);
                y2 = y1;
                y1 = v0;
                out[b * 2 + 0] = static_cast<s16>(v0);

                const s32 pre1 = (((static_cast<s8>(byte << 4) >> 4) << shift11) + 0x400) + c2 * y2;
                const s32 v1 = clamp16_i32((pre1 + c1 * y1) >> 11);
                y2 = y1;
                y1 = v1;
                out[b * 2 + 1] = static_cast<s16>(v1);
              }
            } else {
              for (int b = 0; b < 7; ++b) {
                const u8 byte = fp[b];
                const s32 n0 = (static_cast<s8>(byte) >> 4) << shift;
                const s32 n1 = (static_cast<s8>(byte << 4) >> 4) << shift;
                const s32 v0 = clamp16_i32(n0 + ((0x400 + c1 * y1 + c2 * y2) >> 11));
                y2 = y1;
                y1 = v0;
                out[b * 2 + 0] = static_cast<s16>(v0);
                const s32 v1 = clamp16_i32(n1 + ((0x400 + c1 * y1 + c2 * y2) >> 11));
                y2 = y1;
                y1 = v1;
                out[b * 2 + 1] = static_cast<s16>(v1);
              }
            }
            out_idx += 14;
            cur += 14;
            ps = aram_ptr[(cur >> 1) & mask];
            cur += 2;
          } while (count - out_idx >= 14u && cur <= end && end >= (cur | 15u) + 3u);
          if (out_idx >= count) break;
        }
        // Interior nibbles of the current frame before nibble 15 and before end.
        const u32 nib = cur & 15u;
        if (cur < end && nib < 15u) {
          u32 safe = std::min({count - out_idx, 15u - nib, end - cur});
          const int coef_idx = (ps >> 4) & 7;
          const s32 c1 = coefs[coef_idx * 2 + 0];
          const s32 c2 = coefs[coef_idx * 2 + 1];
          const int shift = ps & 0xF;
          if ((cur & 1u) && safe > 0) {
            const u8 byte = aram_ptr[(cur >> 1) & mask];
            const s32 n1 = (static_cast<s8>(byte << 4) >> 4) << shift;
            const s32 v = clamp16_i32(n1 + (((0x400 + c2 * y2) + c1 * y1) >> 11));
            y2 = y1;
            y1 = v;
            dst[out_idx++] = static_cast<s16>(v);
            ++cur;
            --safe;
          }
          while (safe >= 2u) {
            const u8 byte = aram_ptr[(cur >> 1) & mask];
            const s32 n0 = (static_cast<s8>(byte) >> 4) << shift;
            const s32 n1 = (static_cast<s8>(byte << 4) >> 4) << shift;
            const s32 v0 = clamp16_i32(n0 + (((0x400 + c2 * y2) + c1 * y1) >> 11));
            y2 = y1;
            y1 = v0;
            dst[out_idx++] = static_cast<s16>(v0);
            const s32 v1 = clamp16_i32(n1 + (((0x400 + c2 * y2) + c1 * y1) >> 11));
            y2 = y1;
            y1 = v1;
            dst[out_idx++] = static_cast<s16>(v1);
            cur += 2u;
            safe -= 2u;
          }
          if (safe == 1u) {
            const u8 byte = aram_ptr[(cur >> 1) & mask];
            const s32 n0 = (static_cast<s8>(byte) >> 4) << shift;
            const s32 v = clamp16_i32(n0 + (((0x400 + c2 * y2) + c1 * y1) >> 11));
            y2 = y1;
            y1 = v;
            dst[out_idx++] = static_cast<s16>(v);
            ++cur;
          }
          if (out_idx >= count) break;
        }
      }
      // Flush local state, execute exact single ADPCM boundary step, reload locals.
      cur_addr = cur;
      pred_scale = ps;
      yn1 = static_cast<s16>(y1);
      yn2 = static_cast<s16>(y2);
      dst[out_idx++] = read_adpcm_step(coefs);
      cur = cur_addr;
      ps = pred_scale;
      y1 = yn1;
      y2 = yn2;
    }

    cur_addr = cur;
    pred_scale = ps;
    yn1 = static_cast<s16>(y1);
    yn2 = static_cast<s16>(y2);
  }

  void read_batch_pcm16(const s16* coefs, s16* __restrict dst, u32 count, int gain_shift) {
    const bool identity_gain = (gain_shift == 11 && gain == 0x0800);
    const s32 g = gain;
    u32 out_idx = 0;
    while (out_idx < count) {
      if (reads_stopped) {
        std::memset(dst + out_idx, 0, (count - out_idx) * sizeof(s16));
        return;
      }
      if (cur_addr > end_addr) {
        dst[out_idx++] = static_cast<s16>(read_sample_generic(coefs));
        continue;
      }
      const u32 avail = end_addr - cur_addr + 1u;
      const u32 n = std::min(count - out_idx, avail);
      u32 done = 0;
      while (done < n) {
        const u32 byte_off = ((cur_addr + done) * 2u) & aram_mask;
        const u32 chunk = std::min(n - done, (aram_size - byte_off) >> 1);
        const u8* p = aram + byte_off;
        s16* out = dst + out_idx + done;
        if (identity_gain) {
          for (u32 i = 0; i < chunk; ++i) out[i] = static_cast<s16>(ppc::load_be<u16>(p + i * 2));
        } else {
          for (u32 i = 0; i < chunk; ++i) {
            const s16 raw = static_cast<s16>(ppc::load_be<u16>(p + i * 2));
            out[i] = static_cast<s16>(static_cast<u16>((g * raw) >> gain_shift));
          }
        }
        done += chunk;
      }
      if (n >= 2u) {
        yn2 = dst[out_idx + n - 2u];
        yn1 = dst[out_idx + n - 1u];
      } else {
        yn2 = yn1;
        yn1 = dst[out_idx];
      }
      out_idx += n;
      cur_addr += n;
      if (n == avail) {
        cur_addr = start_addr;
        reads_stopped = true;
        on_end();
      }
      cur_addr &= 0xBFFFFFFF;
    }
  }

  void read_batch_pcm8(const s16* coefs, s16* __restrict dst, u32 count, int gain_shift) {
    const bool shift8_gain = (gain_shift == 0 && gain == 0x0100);
    const s32 g = gain;
    u32 out_idx = 0;
    while (out_idx < count) {
      if (reads_stopped) {
        std::memset(dst + out_idx, 0, (count - out_idx) * sizeof(s16));
        return;
      }
      if (cur_addr > end_addr) {
        dst[out_idx++] = static_cast<s16>(read_sample_generic(coefs));
        continue;
      }
      const u32 avail = end_addr - cur_addr + 1u;
      const u32 n = std::min(count - out_idx, avail);
      u32 done = 0;
      while (done < n) {
        const u32 byte_off = (cur_addr + done) & aram_mask;
        const u32 chunk = std::min(n - done, aram_size - byte_off);
        const u8* p = aram + byte_off;
        s16* out = dst + out_idx + done;
        if (shift8_gain) {
          for (u32 i = 0; i < chunk; ++i) out[i] = static_cast<s16>(static_cast<u16>(p[i]) << 8);
        } else {
          for (u32 i = 0; i < chunk; ++i) out[i] = static_cast<s16>(static_cast<u16>((g * s32{p[i]}) >> gain_shift));
        }
        done += chunk;
      }
      if (n >= 2u) {
        yn2 = dst[out_idx + n - 2u];
        yn1 = dst[out_idx + n - 1u];
      } else {
        yn2 = yn1;
        yn1 = dst[out_idx];
      }
      out_idx += n;
      cur_addr += n;
      if (n == avail) {
        cur_addr = start_addr;
        reads_stopped = true;
        on_end();
      }
      cur_addr &= 0xBFFFFFFF;
    }
  }

  void read_batch(const s16* coefs, s16* __restrict dst, u32 count) {
    if (format == 0x00) {
      read_batch_adpcm(coefs, dst, count);
      return;
    }
    const u16 decode = (format >> 2) & 3;
    if (decode == DECODE_PCM) {
      const int idx0 = (pred_scale >> 4) & 7;
      const int idxL = (pb->adpcm_loop_info.pred_scale >> 4) & 7;
      const bool zero_coefs =
          (coefs[idx0 * 2] | coefs[idx0 * 2 + 1]) == 0 &&
          (!pb->audio_addr.looping || (coefs[idxL * 2] | coefs[idxL * 2 + 1]) == 0);
      if (zero_coefs) {
        const u16 gc = (format >> 4) & 3;
        const int gain_shift = (gc == 0) ? 11 : (gc == 2 ? 16 : 0);
        const u16 sz = format & 3;
        if (sz == SIZE_16BIT) {
          read_batch_pcm16(coefs, dst, count, gain_shift);
          return;
        }
        if (sz == SIZE_8BIT) {
          read_batch_pcm8(coefs, dst, count, gain_shift);
          return;
        }
      }
    }
    for (u32 i = 0; i < count; ++i) dst[i] = static_cast<s16>(read_sample_generic(coefs));
  }

  // Decodes one full 14-sample ADPCM frame across 4 independent voices in
  // parallel so the CPU's out-of-order integer pipelines overlap all 4 serial
  // ADPCM recurrences simultaneously without platform-specific intrinsics.
  static void decode_adpcm_14_x4(const u8* const* __restrict fp, const s32* __restrict c1_in,
                                 const s32* __restrict c2_in, const s32* __restrict shift_in, s32* __restrict y1_io,
                                 s32* __restrict y2_io, s16* const* __restrict out) {
    const u8* __restrict f0 = fp[0];
    const u8* __restrict f1 = fp[1];
    const u8* __restrict f2 = fp[2];
    const u8* __restrict f3 = fp[3];
    s16* __restrict o0 = out[0];
    s16* __restrict o1 = out[1];
    s16* __restrict o2 = out[2];
    s16* __restrict o3 = out[3];

    alignas(16) s32 c1[4] = {c1_in[0], c1_in[1], c1_in[2], c1_in[3]};
    alignas(16) s32 c2[4] = {c2_in[0], c2_in[1], c2_in[2], c2_in[3]};
    alignas(16) s32 sh[4] = {shift_in[0], shift_in[1], shift_in[2], shift_in[3]};
    alignas(16) s32 y1[4] = {y1_io[0], y1_io[1], y1_io[2], y1_io[3]};
    alignas(16) s32 y2[4] = {y2_io[0], y2_io[1], y2_io[2], y2_io[3]};

    for (int b = 0; b < 7; ++b) {
      const u8 b0 = f0[b], b1 = f1[b], b2 = f2[b], b3 = f3[b];
      alignas(16) const s32 n0[4] = {static_cast<s8>(b0) >> 4, static_cast<s8>(b1) >> 4, static_cast<s8>(b2) >> 4,
                                     static_cast<s8>(b3) >> 4};
      alignas(16) const s32 n1[4] = {static_cast<s8>(b0 << 4) >> 4, static_cast<s8>(b1 << 4) >> 4,
                                     static_cast<s8>(b2 << 4) >> 4, static_cast<s8>(b3 << 4) >> 4};

      alignas(16) s32 next0[4];
      for (int v = 0; v < 4; ++v) {
        const s32 p = (n0[v] << sh[v]) + ((0x400 + c1[v] * y1[v] + c2[v] * y2[v]) >> 11);
        next0[v] = std::clamp<s32>(p, -0x8000, 0x7FFF);
      }
      o0[b * 2 + 0] = static_cast<s16>(next0[0]);
      o1[b * 2 + 0] = static_cast<s16>(next0[1]);
      o2[b * 2 + 0] = static_cast<s16>(next0[2]);
      o3[b * 2 + 0] = static_cast<s16>(next0[3]);

      alignas(16) s32 next1[4];
      for (int v = 0; v < 4; ++v) {
        const s32 p = (n1[v] << sh[v]) + ((0x400 + c1[v] * next0[v] + c2[v] * y1[v]) >> 11);
        next1[v] = std::clamp<s32>(p, -0x8000, 0x7FFF);
      }
      o0[b * 2 + 1] = static_cast<s16>(next1[0]);
      o1[b * 2 + 1] = static_cast<s16>(next1[1]);
      o2[b * 2 + 1] = static_cast<s16>(next1[2]);
      o3[b * 2 + 1] = static_cast<s16>(next1[3]);

      for (int v = 0; v < 4; ++v) {
        y2[v] = next0[v];
        y1[v] = next1[v];
      }
    }

    for (int v = 0; v < 4; ++v) {
      y1_io[v] = y1[v];
      y2_io[v] = y2[v];
    }
  }

  static void read_batch_adpcm_x4(FastAccelerator acc[4], const s16* const coefs[4], s16* const dst[4],
                                  const u32 count[4]) {
    u32 done[4] = {0, 0, 0, 0};
    for (;;) {
      bool all_ready = true;
      for (int v = 0; v < 4; ++v) {
        if (done[v] >= count[v]) {
          all_ready = false;
          continue;
        }
        while (done[v] < count[v]) {
          if (acc[v].reads_stopped) {
            std::memset(dst[v] + done[v], 0, (count[v] - done[v]) * sizeof(s16));
            done[v] = count[v];
            break;
          }
          if (acc[v].cur_addr <= acc[v].end_addr && (acc[v].cur_addr & 15u) == 2u && count[v] - done[v] >= 14u &&
              acc[v].end_addr >= (acc[v].cur_addr | 15u) + 3u) {
            break;
          }
          if (acc[v].cur_addr < acc[v].end_addr && (acc[v].cur_addr & 15u) < 15u) {
            const u32 step =
                std::min({count[v] - done[v], 15u - (acc[v].cur_addr & 15u), acc[v].end_addr - acc[v].cur_addr});
            acc[v].read_batch_adpcm(coefs[v], dst[v] + done[v], step);
            done[v] += step;
          } else {
            dst[v][done[v]++] = acc[v].read_adpcm_step(coefs[v]);
          }
        }
        if (done[v] >= count[v] || count[v] - done[v] < 14u) all_ready = false;
      }
      if (!all_ready) break;

      s32 y1[4], y2[4];
      for (int v = 0; v < 4; ++v) {
        y1[v] = acc[v].yn1;
        y2[v] = acc[v].yn2;
      }
      for (;;) {
        const u8* fp[4];
        s32 c1[4], c2[4], shift[4];
        s16* out[4];
        for (int v = 0; v < 4; ++v) {
          fp[v] = acc[v].aram + ((acc[v].cur_addr >> 1) & acc[v].aram_mask);
          const int idx = (acc[v].pred_scale >> 4) & 7;
          c1[v] = coefs[v][idx * 2 + 0];
          c2[v] = coefs[v][idx * 2 + 1];
          shift[v] = acc[v].pred_scale & 0xF;
          out[v] = dst[v] + done[v];
        }
        decode_adpcm_14_x4(fp, c1, c2, shift, y1, y2, out);
        bool cont = true;
        for (int v = 0; v < 4; ++v) {
          done[v] += 14;
          acc[v].cur_addr += 14;
          acc[v].pred_scale = acc[v].aram[(acc[v].cur_addr >> 1) & acc[v].aram_mask];
          acc[v].cur_addr += 2;
          if (count[v] - done[v] < 14u || acc[v].cur_addr > acc[v].end_addr ||
              acc[v].end_addr < (acc[v].cur_addr | 15u) + 3u) {
            cont = false;
          }
        }
        if (!cont) break;
      }
      for (int v = 0; v < 4; ++v) {
        acc[v].yn1 = static_cast<s16>(y1[v]);
        acc[v].yn2 = static_cast<s16>(y2[v]);
      }
    }
    for (int v = 0; v < 4; ++v) {
      if (done[v] < count[v]) acc[v].read_batch_adpcm(coefs[v], dst[v] + done[v], count[v] - done[v]);
    }
  }
};

// --- Mail -----------------------------------------------------------------------------------

AxUcode::AxUcode(hw::DspDevice& dsp, u32 crc) : DspUcode(dsp, crc), crc_(crc) {}

AxUcode::~AxUcode() = default;

void AxUcode::initialize() { dsp_.push_mail(DSP_INIT, true); }

void AxUcode::handle_mail(u32 mail) {
  if (upload_in_progress_) {
    prepare_boot_ucode(mail);
    return;
  }
  switch (mail_state_) {
    case MailState::CmdListSize:
      if ((mail & MAIL_CMDLIST_MASK) == MAIL_CMDLIST) {
        cmdlist_size_ = static_cast<u16>(mail);
        mail_state_ = MailState::CmdListAddress;
      } else {
        std::fprintf(stderr, "[dsp] AX: unexpected mail %08X (expected a command list)\n", mail);
      }
      break;
    case MailState::CmdListAddress:
      if (copy_cmdlist(mail, cmdlist_size_)) handle_cmdlist();
      cmdlist_size_ = 0;
      dsp_.push_mail(DSP_YIELD, true, kCmdListTicks);
      mail_state_ = MailState::NextTask;
      break;
    case MailState::NextTask:
      // The microcode does not check the CDD1 prefix.
      switch (TASK_MAIL_TO_DSP | (mail & 0xFFFF)) {
        case MAIL_RESUME:
          dsp_.push_mail(DSP_RESUME, true);
          mail_state_ = MailState::CmdListSize;
          break;
        case MAIL_NEW_UCODE:
          upload_in_progress_ = true;
          mail_state_ = MailState::CmdListSize;
          break;
        case MAIL_RESET: dsp_.reset_ucode(); return;  // this object has been replaced
        case MAIL_CONTINUE: mail_state_ = MailState::CmdListSize; break;
        default: std::fprintf(stderr, "[dsp] AX: unknown task mail %08X\n", mail); break;
      }
      break;
  }
}

bool AxUcode::copy_cmdlist(u32 addr, u16 size) {
  if (size == 0 || size >= std::size(cmdlist_)) {
    std::fprintf(stderr, "[dsp] AX: command list at %08X has a bad size (%u words)\n", addr, size);
    return false;
  }
  if (!read_be16(addr, cmdlist_, size)) {
    std::fprintf(stderr, "[dsp] AX: command list at %08X is outside memory\n", addr);
    return false;
  }
  return true;
}

// --- Guest memory ------------------------------------------------------------------------

bool AxUcode::read_be16(u32 addr, u16* dst, u32 count) {
  const u8* p = dsp_.ram(addr, count * 2);
  if (!p) return false;
  for (u32 i = 0; i < count; ++i) dst[i] = ppc::load_be<u16>(p + i * 2);
  return true;
}

bool AxUcode::write_be16(u32 addr, const u16* src, u32 count) {
  u8* p = dsp_.ram(addr, count * 2);
  if (!p) return false;
  for (u32 i = 0; i < count; ++i) ppc::store_be<u16>(p + i * 2, src[i]);
  return true;
}

bool AxUcode::read_be32(u32 addr, int* dst, u32 count) {
  const u8* p = dsp_.ram(addr, count * 4);
  if (!p) return false;
  for (u32 i = 0; i < count; ++i) dst[i] = static_cast<int>(ppc::load_be<u32>(p + i * 4));
  return true;
}

bool AxUcode::write_be32(u32 addr, const int* src, u32 count) {
  u8* p = dsp_.ram(addr, count * 4);
  if (!p) return false;
  for (u32 i = 0; i < count; ++i) ppc::store_be<u32>(p + i * 4, static_cast<u32>(src[i]));
  return true;
}

// --- Command lists ----------------------------------------------------------------------

void AxUcode::handle_cmdlist() {
  u32 pb_addr = 0;
  u32 idx = 0;
  auto next = [&] { return idx < std::size(cmdlist_) ? cmdlist_[idx++] : u16{CMD_END}; };
  auto next32 = [&] {
    const u32 hi = next();
    return (hi << 16) | next();
  };
  // A list that keeps chaining to itself (CMD_MORE) ends after this many
  // commands, rather than holding the game's thread for ever.
  for (int commands = 0; commands < 65536; ++commands) {
    const u16 cmd = next();
    switch (cmd) {
      case CMD_SETUP: setup_processing(next32()); break;
      case CMD_DL_AND_VOL_MIX: {
        const u32 addr = next32();
        const u16 vol_main = next(), vol_auxa = next(), vol_auxb = next();
        download_and_mix_with_volume(addr, vol_main, vol_auxa, vol_auxb);
        break;
      }
      case CMD_PB_ADDR: pb_addr = next32(); break;
      case CMD_PROCESS: process_pb_list(pb_addr); break;
      case CMD_MIX_AUXA:
      case CMD_MIX_AUXB: {
        const u32 write_addr = next32();
        const u32 read_addr = next32();
        mix_aux(cmd - CMD_MIX_AUXA, write_addr, read_addr);
        break;
      }
      case CMD_UPLOAD_LRS: upload_lrs(next32()); break;
      case CMD_SET_LR: set_main_lr(next32()); break;
      case CMD_UNK_08: idx += 10; break;
      case CMD_MIX_AUXB_NOWRITE: mix_aux(1, 0, next32()); break;
      case CMD_UNK_0A:
      case CMD_UNK_0B:
      case CMD_UNK_0C: break;  // no-ops
      case CMD_MORE: {
        const u32 addr = next32();
        const u16 size = next();
        // A list it cannot copy ends here (replaying the old one would loop
        // for ever on the game's thread).
        if (!copy_cmdlist(addr, size)) return;
        idx = 0;
        break;
      }
      case CMD_OUTPUT: {
        const u32 surround_addr = next32();
        const u32 lr_addr = next32();
        output_samples(lr_addr, surround_addr);
        break;
      }
      case CMD_END: return;
      case CMD_MIX_AUXB_LR: {
        const u32 ul_addr = next32();
        const u32 dl_addr = next32();
        mix_auxb_lr(ul_addr, dl_addr);
        break;
      }
      case CMD_SET_OPPOSITE_LR: set_opposite_lr(next32()); break;
      case CMD_COMPRESSOR: {
        const u16 threshold = next();
        const u16 frames = next();
        run_compressor(threshold, frames, next32());
        break;
      }
      case CMD_SEND_AUX_AND_MIX: {
        u32 a[6];
        for (u32& v : a) v = next32();
        send_aux_and_mix(a[0], a[1], a[2], a[3], a[4], a[5]);
        break;
      }
      default: std::fprintf(stderr, "[dsp] AX: unknown command %04X\n", cmd); return;
    }
  }
}

u32 AxUcode::mixer_control(u32 mc) const {
  u32 ret = 0;
  if (crc_ == kCrcOldAx) {
    if (mc & 0x0010) {
      // Dolby Pro Logic II
      ret |= MIX_MAIN_L | MIX_MAIN_R;
      if ((mc & 0x0006) == 0) ret |= MIX_AUXB_L | MIX_AUXB_R;
      if ((mc & 0x0007) == 1) ret |= MIX_AUXA_L | MIX_AUXA_R | MIX_AUXA_S;
    } else {
      ret |= MIX_MAIN_L | MIX_MAIN_R;
      if (mc & 0x0001) ret |= MIX_AUXA_L | MIX_AUXA_R;
      if (mc & 0x0002) ret |= MIX_AUXB_L | MIX_AUXB_R;
      if (mc & 0x0004) {
        ret |= MIX_MAIN_S;
        if (ret & MIX_AUXA_L) ret |= MIX_AUXA_S;
        if (ret & MIX_AUXB_L) ret |= MIX_AUXB_S;
      }
    }
    if (mc & 0x0008) ret |= MIX_ALL_RAMPS;
    return ret;
  }
  if (mc & 0x0001) ret |= MIX_MAIN_L;
  if (mc & 0x0002) ret |= MIX_MAIN_R;
  if (mc & 0x0004) ret |= MIX_MAIN_S;
  if (mc & 0x0008) ret |= MIX_MAIN_L_RAMP | MIX_MAIN_R_RAMP | MIX_MAIN_S_RAMP;
  if (mc & 0x0010) ret |= MIX_AUXA_L;
  if (mc & 0x0020) ret |= MIX_AUXA_R;
  if (mc & 0x0040) ret |= MIX_AUXA_L_RAMP | MIX_AUXA_R_RAMP;
  if (mc & 0x0080) ret |= MIX_AUXA_S;
  if (mc & 0x0100) ret |= MIX_AUXA_S_RAMP;
  if (mc & 0x0200) ret |= MIX_AUXB_L;
  if (mc & 0x0400) ret |= MIX_AUXB_R;
  if (mc & 0x0800) ret |= MIX_AUXB_L_RAMP | MIX_AUXB_R_RAMP;
  if (mc & 0x1000) ret |= MIX_AUXB_S;
  if (mc & 0x2000) ret |= MIX_AUXB_S_RAMP;
  // 0x4000 (Dolby Pro Logic II surround for AUXB) needs initial time delay support.
  return ret;
}

// Initial values for the 9 buses: a start value and a per-sample delta each.
void AxUcode::setup_processing(u32 init_addr) {
  const u8* p = dsp_.ram(init_addr, 3 * kBuses * 2);
  if (!p) return;
  for (u32 b = 0; b < kBuses; ++b) {
    const s32 value = static_cast<s32>(ppc::load_be<u32>(p + (3 * b) * 2));
    if (value == 0) {
      std::memset(buses_[b], 0, sizeof(buses_[b]));
    } else {
      const s16 delta = static_cast<s16>(ppc::load_be<u16>(p + (3 * b + 2) * 2));
      if (delta == 0) {
        std::fill_n(buses_[b], kFrameSamples, value);
      } else {
        for (u32 i = 0; i < kFrameSamples; ++i) buses_[b][i] = value + static_cast<int>(i) * delta;
      }
    }
  }
}

// Mixes one downloaded L/R/S frame into the main, aux A and aux B buses, each
// with its own volume.
void AxUcode::download_and_mix_with_volume(u32 addr, u16 vol_main, u16 vol_auxa, u16 vol_auxb) {
  int in[3 * kFrameSamples];
  if (!read_be32(addr, in, std::size(in))) return;
  const u16 volumes[3] = {vol_main, vol_auxa, vol_auxb};
  for (u32 b = 0; b < kBuses; ++b) {
    const s64 volume = volumes[b / 3];
    const int* src = in + (b % 3) * kFrameSamples;
    for (u32 i = 0; i < kFrameSamples; ++i) buses_[b][i] += static_cast<s32>((s64{src[i]} * volume) >> 15);
  }
}

// --- Voices -------------------------------------------------------------------------------

void AxUcode::process_pb_list(u32 pb_addr) {
  static_assert(sizeof(Pb) == 122 * 2, "AX PB size mismatch");
  static_assert(offsetof(Pb, running) < offsetof(Pb, lpf));
  static_assert(offsetof(Pb, updates) < offsetof(Pb, lpf));
  static_assert(offsetof(Pb, src) < offsetof(Pb, lpf));
  static_assert(offsetof(Pb, adpcm_loop_info) < offsetof(Pb, lpf));
  const bool has_lpf = crc_ != kCrcOldAx;
  constexpr u32 kWords = sizeof(Pb) / 2;
  constexpr u32 kLpfWord = offsetof(Pb, lpf) / 2;
  constexpr u32 kAfterLpfWord = offsetof(Pb, loop_counter) / 2;
  // The older layout has no low-pass filter: the words after it move up.
  const u32 stored_words = has_lpf ? kWords : kWords - (kAfterLpfWord - kLpfWord);
  const size_t loop_counter_off = has_lpf ? offsetof(Pb, loop_counter) : offsetof(Pb, lpf);

  int* frame_buffers[kBuses];
  for (u32 b = 0; b < kBuses; ++b) frame_buffers[b] = buses_[b];

  // Queue up to 4 independent looping ADPCM voices (without updates) so their
  // ADPCM decode and optional LPF recurrences execute 4-wide in SIMD.
  struct QueuedAdpcm {
    Pb pb;
    u8* pb_mem = nullptr;
    u32 mixer = 0;
    bool track_loop_counter = false;
  };
  QueuedAdpcm batch[4];
  int batch_count = 0;

  auto writeback_fast_pb = [&](u8* pb_mem, const Pb& pb, u32 mixer, bool track_loop_counter) {
    if (pb.running != 1) store16(pb_mem, offsetof(Pb, running), pb.running);

    auto store_bus = [&](u32 on, u32 ramp, const VolumeData& vd, size_t vol_off, s16 dpop, size_t dpop_off) {
      if (mixer & on) {
        store16(pb_mem, dpop_off, static_cast<u16>(dpop));
        if ((mixer & ramp) && vd.volume_delta != 0) store16(pb_mem, vol_off, vd.volume);
      }
    };
    if (mixer & (MIX_MAIN_L | MIX_MAIN_R | MIX_MAIN_S)) {
      store_bus(MIX_MAIN_L, MIX_MAIN_L_RAMP, pb.mixer.main_left, offsetof(Pb, mixer.main_left.volume),
                pb.dpop.main_left, offsetof(Pb, dpop.main_left));
      store_bus(MIX_MAIN_R, MIX_MAIN_R_RAMP, pb.mixer.main_right, offsetof(Pb, mixer.main_right.volume),
                pb.dpop.main_right, offsetof(Pb, dpop.main_right));
      store_bus(MIX_MAIN_S, MIX_MAIN_S_RAMP, pb.mixer.main_surround, offsetof(Pb, mixer.main_surround.volume),
                pb.dpop.main_surround, offsetof(Pb, dpop.main_surround));
    }
    if (mixer & (MIX_AUXA_L | MIX_AUXA_R | MIX_AUXA_S)) {
      store_bus(MIX_AUXA_L, MIX_AUXA_L_RAMP, pb.mixer.auxA_left, offsetof(Pb, mixer.auxA_left.volume),
                pb.dpop.auxA_left, offsetof(Pb, dpop.auxA_left));
      store_bus(MIX_AUXA_R, MIX_AUXA_R_RAMP, pb.mixer.auxA_right, offsetof(Pb, mixer.auxA_right.volume),
                pb.dpop.auxA_right, offsetof(Pb, dpop.auxA_right));
      store_bus(MIX_AUXA_S, MIX_AUXA_S_RAMP, pb.mixer.auxA_surround, offsetof(Pb, mixer.auxA_surround.volume),
                pb.dpop.auxA_surround, offsetof(Pb, dpop.auxA_surround));
    }
    if (mixer & (MIX_AUXB_L | MIX_AUXB_R | MIX_AUXB_S)) {
      store_bus(MIX_AUXB_L, MIX_AUXB_L_RAMP, pb.mixer.auxB_left, offsetof(Pb, mixer.auxB_left.volume),
                pb.dpop.auxB_left, offsetof(Pb, dpop.auxB_left));
      store_bus(MIX_AUXB_R, MIX_AUXB_R_RAMP, pb.mixer.auxB_right, offsetof(Pb, mixer.auxB_right.volume),
                pb.dpop.auxB_right, offsetof(Pb, dpop.auxB_right));
      store_bus(MIX_AUXB_S, MIX_AUXB_S_RAMP, pb.mixer.auxB_surround, offsetof(Pb, mixer.auxB_surround.volume),
                pb.dpop.auxB_surround, offsetof(Pb, dpop.auxB_surround));
    }

    if (pb.vol_env.cur_volume_delta != 0)
      store16(pb_mem, offsetof(Pb, vol_env.cur_volume), static_cast<u16>(pb.vol_env.cur_volume));

    store16(pb_mem, offsetof(Pb, audio_addr.cur_addr_hi), pb.audio_addr.cur_addr_hi);
    store16(pb_mem, offsetof(Pb, audio_addr.cur_addr_lo), pb.audio_addr.cur_addr_lo);
    store16(pb_mem, offsetof(Pb, adpcm.pred_scale), pb.adpcm.pred_scale);
    store16(pb_mem, offsetof(Pb, adpcm.yn1), static_cast<u16>(pb.adpcm.yn1));
    store16(pb_mem, offsetof(Pb, adpcm.yn2), static_cast<u16>(pb.adpcm.yn2));
    store16(pb_mem, offsetof(Pb, src.cur_addr_frac), pb.src.cur_addr_frac);
    for (u32 i = 0; i < 4; ++i)
      store16(pb_mem, offsetof(Pb, src.last_samples) + i * 2, static_cast<u16>(pb.src.last_samples[i]));
    if (has_lpf && pb.lpf.on) store16(pb_mem, offsetof(Pb, lpf.yn1), static_cast<u16>(pb.lpf.yn1));
    if (track_loop_counter) store16(pb_mem, loop_counter_off, pb.loop_counter);
  };

  auto flush_batch = [&] {
    if (batch_count == 4) {
      Pb* pbs[4] = {&batch[0].pb, &batch[1].pb, &batch[2].pb, &batch[3].pb};
      const u32 mixers[4] = {batch[0].mixer, batch[1].mixer, batch[2].mixer, batch[3].mixer};
      process_adpcm_batch4(pbs, mixers, frame_buffers);
      for (int i = 0; i < 4; ++i)
        writeback_fast_pb(batch[i].pb_mem, batch[i].pb, batch[i].mixer, batch[i].track_loop_counter);
    } else {
      for (int i = 0; i < batch_count; ++i) {
        process_voice(batch[i].pb, frame_buffers, batch[i].mixer, kFrameSamples);
        writeback_fast_pb(batch[i].pb_mem, batch[i].pb, batch[i].mixer, batch[i].track_loop_counter);
      }
    }
    batch_count = 0;
  };

  auto overlaps_batch = [&](const u8* pb_mem) {
    const std::ptrdiff_t span = static_cast<std::ptrdiff_t>(stored_words * 2);
    for (int i = 0; i < batch_count; ++i) {
      const std::ptrdiff_t diff = pb_mem - batch[i].pb_mem;
      if (diff > -span && diff < span) return true;
    }
    return false;
  };

  // Guard against lists that loop back on themselves.
  for (int guard = 0; pb_addr && guard < 1024; ++guard) {
    u8* pb_mem = dsp_.ram(pb_addr, stored_words * 2);
    if (!pb_mem) break;
    if (batch_count > 0 && overlaps_batch(pb_mem)) flush_batch();

    const u16 running = load16(pb_mem, offsetof(Pb, running));
    u64 upd0_3;
    u16 upd4;
    std::memcpy(&upd0_3, pb_mem + offsetof(Pb, updates.num_updates), 8);
    std::memcpy(&upd4, pb_mem + offsetof(Pb, updates.num_updates) + 8, 2);
    const bool has_any_updates = (upd0_3 | upd4) != 0;

    // Fast skip for inactive voices with no scheduled parameter updates.
    if (running != 1 && !has_any_updates) {
      pb_addr = ppc::load_be<u32>(pb_mem);
      continue;
    }

    // Fast path for active voices without per-ms parameter updates: selectively
    // load only fields used by voice synthesis and write back only fields
    // mutated during the frame.
    if (!has_any_updates) {
      Pb& pb = batch[batch_count].pb;
      const u32 next_pb_addr = ppc::load_be<u32>(pb_mem);
      pb.src_type = load16(pb_mem, offsetof(Pb, src_type));
      pb.mixer_control = load16(pb_mem, offsetof(Pb, mixer_control));
      pb.running = running;
      pb.is_stream = load16(pb_mem, offsetof(Pb, is_stream));

      const u32 mixer = mixer_control(pb.mixer_control);
      auto load_vol = [&](u32 on, VolumeData& vd, size_t off) {
        if (mixer & on) {
          vd.volume = load16(pb_mem, off);
          vd.volume_delta = load16(pb_mem, off + 2);
        }
      };
      if (mixer & (MIX_MAIN_L | MIX_MAIN_R | MIX_MAIN_S)) {
        load_vol(MIX_MAIN_L, pb.mixer.main_left, offsetof(Pb, mixer.main_left));
        load_vol(MIX_MAIN_R, pb.mixer.main_right, offsetof(Pb, mixer.main_right));
        load_vol(MIX_MAIN_S, pb.mixer.main_surround, offsetof(Pb, mixer.main_surround));
      }
      if (mixer & (MIX_AUXA_L | MIX_AUXA_R | MIX_AUXA_S)) {
        load_vol(MIX_AUXA_L, pb.mixer.auxA_left, offsetof(Pb, mixer.auxA_left));
        load_vol(MIX_AUXA_R, pb.mixer.auxA_right, offsetof(Pb, mixer.auxA_right));
        load_vol(MIX_AUXA_S, pb.mixer.auxA_surround, offsetof(Pb, mixer.auxA_surround));
      }
      if (mixer & (MIX_AUXB_L | MIX_AUXB_R | MIX_AUXB_S)) {
        load_vol(MIX_AUXB_L, pb.mixer.auxB_left, offsetof(Pb, mixer.auxB_left));
        load_vol(MIX_AUXB_R, pb.mixer.auxB_right, offsetof(Pb, mixer.auxB_right));
        load_vol(MIX_AUXB_S, pb.mixer.auxB_surround, offsetof(Pb, mixer.auxB_surround));
      }

      pb.vol_env.cur_volume = static_cast<s16>(load16(pb_mem, offsetof(Pb, vol_env.cur_volume)));
      pb.vol_env.cur_volume_delta = static_cast<s16>(load16(pb_mem, offsetof(Pb, vol_env.cur_volume_delta)));

      pb.audio_addr.looping = load16(pb_mem, offsetof(Pb, audio_addr.looping));
      pb.audio_addr.sample_format = load16(pb_mem, offsetof(Pb, audio_addr.sample_format));
      pb.audio_addr.loop_addr_hi = load16(pb_mem, offsetof(Pb, audio_addr.loop_addr_hi));
      pb.audio_addr.loop_addr_lo = load16(pb_mem, offsetof(Pb, audio_addr.loop_addr_lo));
      pb.audio_addr.end_addr_hi = load16(pb_mem, offsetof(Pb, audio_addr.end_addr_hi));
      pb.audio_addr.end_addr_lo = load16(pb_mem, offsetof(Pb, audio_addr.end_addr_lo));
      pb.audio_addr.cur_addr_hi = load16(pb_mem, offsetof(Pb, audio_addr.cur_addr_hi));
      pb.audio_addr.cur_addr_lo = load16(pb_mem, offsetof(Pb, audio_addr.cur_addr_lo));

      pb.adpcm.gain = load16(pb_mem, offsetof(Pb, adpcm.gain));
      pb.adpcm.pred_scale = load16(pb_mem, offsetof(Pb, adpcm.pred_scale));
      pb.adpcm.yn1 = static_cast<s16>(load16(pb_mem, offsetof(Pb, adpcm.yn1)));
      pb.adpcm.yn2 = static_cast<s16>(load16(pb_mem, offsetof(Pb, adpcm.yn2)));

      if (pb.audio_addr.looping) {
        pb.adpcm_loop_info.pred_scale = load16(pb_mem, offsetof(Pb, adpcm_loop_info.pred_scale));
        pb.adpcm_loop_info.yn1 = load16(pb_mem, offsetof(Pb, adpcm_loop_info.yn1));
        pb.adpcm_loop_info.yn2 = load16(pb_mem, offsetof(Pb, adpcm_loop_info.yn2));
      } else {
        pb.adpcm_loop_info.pred_scale = 0;
      }

      if (((pb.audio_addr.sample_format >> 2) & 3) == DECODE_PCM) {
        const int idx0 = (pb.adpcm.pred_scale >> 4) & 7;
        pb.adpcm.coefs[idx0 * 2 + 0] =
            static_cast<s16>(load16(pb_mem, offsetof(Pb, adpcm.coefs) + static_cast<size_t>(idx0 * 4)));
        pb.adpcm.coefs[idx0 * 2 + 1] =
            static_cast<s16>(load16(pb_mem, offsetof(Pb, adpcm.coefs) + static_cast<size_t>(idx0 * 4 + 2)));
        if (pb.audio_addr.looping) {
          const int idxL = (pb.adpcm_loop_info.pred_scale >> 4) & 7;
          if (idxL != idx0) {
            pb.adpcm.coefs[idxL * 2 + 0] =
                static_cast<s16>(load16(pb_mem, offsetof(Pb, adpcm.coefs) + static_cast<size_t>(idxL * 4)));
            pb.adpcm.coefs[idxL * 2 + 1] =
                static_cast<s16>(load16(pb_mem, offsetof(Pb, adpcm.coefs) + static_cast<size_t>(idxL * 4 + 2)));
          }
        }
      } else {
        for (u32 i = 0; i < 16; ++i)
          pb.adpcm.coefs[i] = static_cast<s16>(load16(pb_mem, offsetof(Pb, adpcm.coefs) + i * 2));
      }

      pb.src.ratio_hi = load16(pb_mem, offsetof(Pb, src.ratio_hi));
      pb.src.ratio_lo = load16(pb_mem, offsetof(Pb, src.ratio_lo));
      pb.src.cur_addr_frac = load16(pb_mem, offsetof(Pb, src.cur_addr_frac));
      for (u32 i = 0; i < 4; ++i)
        pb.src.last_samples[i] = static_cast<s16>(load16(pb_mem, offsetof(Pb, src.last_samples) + i * 2));

      if (has_lpf) {
        pb.lpf.on = load16(pb_mem, offsetof(Pb, lpf.on));
        if (pb.lpf.on) {
          pb.lpf.yn1 = static_cast<s16>(load16(pb_mem, offsetof(Pb, lpf.yn1)));
          pb.lpf.a0 = load16(pb_mem, offsetof(Pb, lpf.a0));
          pb.lpf.b0 = static_cast<s16>(load16(pb_mem, offsetof(Pb, lpf.b0)));
        }
      } else {
        pb.lpf.on = 0;
      }

      const bool track_loop_counter = pb.audio_addr.looping && pb.is_stream == 1;
      if (track_loop_counter) pb.loop_counter = load16(pb_mem, loop_counter_off);

      const u32 ratio = HILO(pb.src.ratio);
      const bool fits_batch = (pb.src_type == SRCTYPE_NEAREST || ratio <= 0x40000u);
      if (pb.audio_addr.sample_format == 0x00 && pb.audio_addr.looping != 0 && fits_batch) {
        batch[batch_count].pb_mem = pb_mem;
        batch[batch_count].mixer = mixer;
        batch[batch_count].track_loop_counter = track_loop_counter;
        if (++batch_count == 4) flush_batch();
        pb_addr = next_pb_addr;
        continue;
      }

      bool whole_frame = fits_batch && pb.audio_addr.looping != 0;
      if (!whole_frame && !pb.audio_addr.looping && fits_batch &&
          ((pb.audio_addr.sample_format >> 2) & 3) == DECODE_PCM) {
        const u32 cur = HILO(pb.audio_addr.cur_addr) & 0xBFFFFFFFu;
        const u32 end = HILO(pb.audio_addr.end_addr) & 0x3FFFFFFFu;
        const u32 total_inputs = pb.src_type == SRCTYPE_NEAREST
                                     ? kFrameSamples
                                     : static_cast<u32>((u64{pb.src.cur_addr_frac} + kFrameSamples * u64{ratio}) >> 16);
        if (cur <= end && total_inputs <= end - cur) whole_frame = true;
      }

      if (whole_frame) {
        process_voice(pb, frame_buffers, mixer, kFrameSamples);
      } else {
        int* buffers[kBuses];
        for (u32 b = 0; b < kBuses; ++b) buffers[b] = buses_[b];
        for (int ms = 0; ms < 5; ++ms) {
          process_voice(pb, buffers, mixer, 32);
          if (pb.running != 1) break;
          for (int*& p : buffers) p += 32;
        }
      }

      writeback_fast_pb(pb_mem, pb, mixer, track_loop_counter);
      pb_addr = next_pb_addr;
      continue;
    }

    if (batch_count > 0) flush_batch();

    // Full PB load/store path when per-ms parameter updates are present.
    Pb pb{};
    u16* words = reinterpret_cast<u16*>(&pb);
    if (has_lpf) {
      for (u32 i = 0; i < kWords; ++i) words[i] = load16(pb_mem, i * 2);
    } else {
      for (u32 i = 0; i < kLpfWord; ++i) words[i] = load16(pb_mem, i * 2);
      for (u32 i = kAfterLpfWord; i < kWords; ++i)
        words[i] = load16(pb_mem, (i - (kAfterLpfWord - kLpfWord)) * 2);
    }

    // Parameter updates for each millisecond of the frame.
    struct Update {
      u16 offset, value;
    } updates[32]{};
    // Not applied if the list is outside memory (zeroed updates would write
    // word 0, the link to the next voice).
    const bool have_updates = read_be16(HILO(pb.updates.data), reinterpret_cast<u16*>(updates), 64);

    int* buffers[kBuses];
    for (u32 b = 0; b < kBuses; ++b) buffers[b] = buses_[b];
    for (int ms = 0; ms < 5; ++ms) {
      // The counts are read live: an update may change them.
      u32 first = 0;
      for (int i = 0; i < ms; ++i) first += pb.updates.num_updates[i];
      const u32 count = pb.updates.num_updates[ms];
      if (first < std::size(updates) && count <= std::size(updates) - first) {
        for (u32 i = first; i < first + count; ++i)
          if (have_updates && updates[i].offset < kWords) words[updates[i].offset] = updates[i].value;
      }

      process_voice(pb, buffers, mixer_control(pb.mixer_control), 32);
      for (int*& p : buffers) p += 32;
    }

    if (has_lpf) {
      for (u32 i = 0; i < kWords; ++i) store16(pb_mem, i * 2, words[i]);
    } else {
      for (u32 i = 0; i < kLpfWord; ++i) store16(pb_mem, i * 2, words[i]);
      for (u32 i = kAfterLpfWord; i < kWords; ++i)
        store16(pb_mem, (i - (kAfterLpfWord - kLpfWord)) * 2, words[i]);
    }
    pb_addr = HILO(pb.next_pb);
  }
  if (batch_count > 0) flush_batch();
}

namespace {

// Streaming fallback resampler for extreme ratios (>4x) that exceed the stack buffer.
template <typename Input>
u32 resample_streaming(Input input, s16* output, u32 count, s16* last_samples, u32 pos, u32 ratio) {
  s16 temp[4];
  u32 idx = 0;
  for (int i = 0; i < 4; ++i) temp[idx++ & 3] = last_samples[i];
  for (u32 i = 0; i < count; ++i) {
    pos += ratio;
    while (pos >= 0x10000) {
      temp[idx++ & 3] = static_cast<s16>(input());
      pos -= 0x10000;
    }
    const u16 frac = pos & 0xFFFF;
    const u16 inv_frac = static_cast<u16>(-frac);
    if (frac) {
      const s32 s0 = temp[idx++ & 3];
      const s32 s1 = temp[idx++ & 3];
      output[i] = static_cast<s16>((s0 * inv_frac + s1 * frac) >> 16);
      idx += 2;
    } else {
      output[i] = temp[idx++ & 3];
      idx += 3;
    }
  }
  for (int i = 3; i >= 0; --i) last_samples[i] = temp[--idx & 3];
  return pos;
}

void mix_add(int* __restrict out, const s16* __restrict input, u32 count, VolumeData& vd, s16& dpop, bool ramp) {
  if (!ramp || vd.volume_delta == 0) {
    const u16 vol = vd.volume;
    if (vol == 0) {
      dpop = 0;
      return;
    }
    const s32 v = vol;
    if (vol <= 0x8000u) {
      for (u32 i = 0; i < count; ++i) out[i] += (s32{input[i]} * v) >> 15;
      dpop = static_cast<s16>((s32{input[count - 1]} * v) >> 15);
    } else {
      for (u32 i = 0; i < count; ++i) out[i] += clamp16_s32((s32{input[i]} * v) >> 15);
      dpop = clamp16_s32((s32{input[count - 1]} * v) >> 15);
    }
    return;
  }

  const u16 vol0 = vd.volume;
  const u16 delta = vd.volume_delta;
  const s32 sdelta = static_cast<s16>(delta);
  const s32 v_end = s32{vol0} + sdelta * static_cast<s32>(count - 1);
  if (vol0 <= 0x8000u && v_end >= 0 && v_end <= 0x8000) {
    const s32 v0 = vol0;
    for (u32 i = 0; i < count; ++i) out[i] += (s32{input[i]} * (v0 + static_cast<s32>(i) * sdelta)) >> 15;
    dpop = static_cast<s16>((s32{input[count - 1]} * v_end) >> 15);
  } else {
    for (u32 i = 0; i < count; ++i) {
      const s32 v = static_cast<u16>(vol0 + static_cast<u16>(i * delta));
      out[i] += clamp16_s32((s32{input[i]} * v) >> 15);
    }
    const s32 v_last = static_cast<u16>(vol0 + static_cast<u16>((count - 1) * delta));
    dpop = clamp16_s32((s32{input[count - 1]} * v_last) >> 15);
  }
  vd.volume = static_cast<u16>(vol0 + static_cast<u16>(count * delta));
}

void mix_add_pair_noramp_noclamp(int* __restrict out0, int* __restrict out1, const s16* __restrict input, u32 count,
                                 u16 vol0, u16 vol1, s16& dpop0, s16& dpop1) {
  const s32 v0 = vol0;
  const s32 v1 = vol1;
  for (u32 i = 0; i < count; ++i) {
    const s32 s = input[i];
    out0[i] += (s * v0) >> 15;
    out1[i] += (s * v1) >> 15;
  }
  const s32 last = input[count - 1];
  dpop0 = static_cast<s16>((last * v0) >> 15);
  dpop1 = static_cast<s16>((last * v1) >> 15);
}

void apply_vol_env(s16* __restrict samples, u32 count, s16& cur_volume, s16 cur_volume_delta) {
  if (cur_volume_delta == 0) {
    const s32 vol = cur_volume;
    if (vol == 0) {
      std::memset(samples, 0, count * sizeof(s16));
    } else if (vol != -32768) {
      for (u32 i = 0; i < count; ++i) samples[i] = static_cast<s16>((s32{samples[i]} * vol) >> 15);
    } else {
      for (u32 i = 0; i < count; ++i) samples[i] = clamp16_s32((s32{samples[i]} * vol) >> 15);
    }
    return;
  }

  const s32 v0 = cur_volume;
  const s32 d = cur_volume_delta;
  const s32 v_end = v0 + d * static_cast<s32>(count - 1);
  if (v0 >= -32767 && v0 <= 32767 && v_end >= -32767 && v_end <= 32767) {
    for (u32 i = 0; i < count; ++i)
      samples[i] = static_cast<s16>((s32{samples[i]} * (v0 + static_cast<s32>(i) * d)) >> 15);
    cur_volume = static_cast<s16>(v0 + static_cast<s32>(count) * d);
  } else {
    s16 vol = cur_volume;
    for (u32 i = 0; i < count; ++i) {
      samples[i] = clamp16_s32((s32{samples[i]} * vol) >> 15);
      vol = static_cast<s16>(vol + cur_volume_delta);
    }
    cur_volume = vol;
  }
}

}  // namespace

void AxUcode::mix_voice_buses(Pb& pb, const s16* samples, u32 count, int* const* buffers, u32 mixer) {
  // Fast 2-bus stereo path (main L + main R, no ramps).
  if (mixer == (MIX_MAIN_L | MIX_MAIN_R)) {
    const u16 vl = pb.mixer.main_left.volume;
    const u16 vr = pb.mixer.main_right.volume;
    if (vl <= 0x8000u && vr <= 0x8000u && vl != 0 && vr != 0) {
      mix_add_pair_noramp_noclamp(buffers[MAIN_L], buffers[MAIN_R], samples, count, vl, vr, pb.dpop.main_left,
                                  pb.dpop.main_right);
    } else {
      mix_add(buffers[MAIN_L], samples, count, pb.mixer.main_left, pb.dpop.main_left, false);
      mix_add(buffers[MAIN_R], samples, count, pb.mixer.main_right, pb.dpop.main_right, false);
    }
    return;
  }

  auto mix = [&](u32 on, u32 ramp, int bus, VolumeData& vd, s16& dpop) {
    if (mixer & on) mix_add(buffers[bus], samples, count, vd, dpop, (mixer & ramp) != 0);
  };
  if (mixer & (MIX_MAIN_L | MIX_MAIN_R | MIX_MAIN_S)) {
    mix(MIX_MAIN_L, MIX_MAIN_L_RAMP, MAIN_L, pb.mixer.main_left, pb.dpop.main_left);
    mix(MIX_MAIN_R, MIX_MAIN_R_RAMP, MAIN_R, pb.mixer.main_right, pb.dpop.main_right);
    mix(MIX_MAIN_S, MIX_MAIN_S_RAMP, MAIN_S, pb.mixer.main_surround, pb.dpop.main_surround);
  }
  if (mixer & (MIX_AUXA_L | MIX_AUXA_R | MIX_AUXA_S)) {
    mix(MIX_AUXA_L, MIX_AUXA_L_RAMP, AUXA_L, pb.mixer.auxA_left, pb.dpop.auxA_left);
    mix(MIX_AUXA_R, MIX_AUXA_R_RAMP, AUXA_R, pb.mixer.auxA_right, pb.dpop.auxA_right);
    mix(MIX_AUXA_S, MIX_AUXA_S_RAMP, AUXA_S, pb.mixer.auxA_surround, pb.dpop.auxA_surround);
  }
  if (mixer & (MIX_AUXB_L | MIX_AUXB_R | MIX_AUXB_S)) {
    mix(MIX_AUXB_L, MIX_AUXB_L_RAMP, AUXB_L, pb.mixer.auxB_left, pb.dpop.auxB_left);
    mix(MIX_AUXB_R, MIX_AUXB_R_RAMP, AUXB_R, pb.mixer.auxB_right, pb.dpop.auxB_right);
    mix(MIX_AUXB_S, MIX_AUXB_S_RAMP, AUXB_S, pb.mixer.auxB_surround, pb.dpop.auxB_surround);
  }
}

// Renders `count` samples (32 for 1 ms, or 160 for a whole frame) of a voice into the buses.
void AxUcode::process_voice(Pb& pb, int* const* buffers, u32 mixer, u32 count) {
  if (pb.running != 1) return;

  FastAccelerator acc{
      dsp_.aram(),
      dsp_.aram_size(),
      dsp_.aram_size() - 1u,
      HILO(pb.audio_addr.loop_addr) & 0x3FFFFFFFu,
      HILO(pb.audio_addr.end_addr) & 0x3FFFFFFFu,
      HILO(pb.audio_addr.cur_addr) & 0xBFFFFFFFu,
      pb.audio_addr.sample_format,
      static_cast<s16>(pb.adpcm.gain),
      pb.adpcm.yn1,
      pb.adpcm.yn2,
      static_cast<u16>(pb.adpcm.pred_scale & 0x7Fu),
      false,
      &pb,
  };

  constexpr u32 kMaxBatchInputs = 644;  // > 160 * 4.0 + 1
  alignas(16) s16 in_buf_storage[8 + kMaxBatchInputs];
  s16* in_buf = in_buf_storage + 7;  // in_buf + 1 is 16-byte aligned
  alignas(16) s16 samples_storage[kFrameSamples];
  s16* samples = samples_storage;

  const s16* coefs = pb.adpcm.coefs;
  const u32 ratio = HILO(pb.src.ratio);
  const u32 pos = pb.src.cur_addr_frac;

  auto decode_inputs = [&](s16* dst, u32 n_total, u32 n_before_ms4) {
    if (count == kFrameSamples && acc.format == 0x00) {
      // Preserve per-ms pred_scale &= 0x7F before ms 4 in case an ARAM header byte has bit 7 set.
      if (n_before_ms4) acc.read_batch(coefs, dst, n_before_ms4);
      acc.pred_scale &= 0x7F;
      if (n_total > n_before_ms4) acc.read_batch(coefs, dst + n_before_ms4, n_total - n_before_ms4);
    } else if (n_total) {
      acc.read_batch(coefs, dst, n_total);
    }
  };

  if (pb.src_type == SRCTYPE_NEAREST) {
    decode_inputs(samples, count, 128);
    std::memcpy(pb.src.last_samples, samples + count - 4, 4 * sizeof(s16));
  } else if (ratio == 0x10000u) {
    std::memcpy(in_buf, pb.src.last_samples, 4 * sizeof(s16));
    decode_inputs(in_buf + 4, count, 128);
    std::memcpy(pb.src.last_samples, in_buf + count, 4 * sizeof(s16));
    if (pos == 0) {
      // 1:1 zero-copy path: output[i] == in_buf[i + 1].
      samples = in_buf + 1;
    } else {
      const s32 frac = static_cast<s32>(pos);
      const s32 inv_frac = 0x10000 - frac;
      const s16* __restrict src_p = in_buf + 1;
      for (u32 i = 0; i < count; ++i)
        samples[i] = static_cast<s16>((s32{src_p[i]} * inv_frac + s32{src_p[i + 1]} * frac) >> 16);
    }
  } else {
    const u64 total_pos = u64{pos} + u64{count} * u64{ratio};
    const u64 total_inputs64 = total_pos >> 16;
    if (ratio <= 0x100000u && total_inputs64 <= kMaxBatchInputs) {
      const u32 total_inputs = static_cast<u32>(total_inputs64);
      const u32 n_before_ms4 = static_cast<u32>((u64{pos} + 128u * u64{ratio}) >> 16);
      std::memcpy(in_buf, pb.src.last_samples, 4 * sizeof(s16));
      decode_inputs(in_buf + 4, total_inputs, n_before_ms4);
      u32 p = pos;
      for (u32 i = 0; i < count; ++i) {
        p += ratio;
        const u32 k = p >> 16;
        const s32 frac = static_cast<s32>(p & 0xFFFFu);
        const s32 inv_frac = 0x10000 - frac;
        samples[i] = static_cast<s16>((s32{in_buf[k]} * inv_frac + s32{in_buf[k + 1]} * frac) >> 16);
      }
      std::memcpy(pb.src.last_samples, in_buf + total_inputs, 4 * sizeof(s16));
      pb.src.cur_addr_frac = static_cast<u16>(p);
    } else {
      pb.src.cur_addr_frac = static_cast<u16>(resample_streaming(
          [&] { return acc.read_sample_generic(coefs); }, samples, count, pb.src.last_samples, pos, ratio));
    }
  }

  pb.audio_addr.cur_addr_hi = static_cast<u16>(acc.cur_addr >> 16);
  pb.audio_addr.cur_addr_lo = static_cast<u16>(acc.cur_addr);
  pb.adpcm.yn1 = acc.yn1;
  pb.adpcm.yn2 = acc.yn2;
  pb.adpcm.pred_scale = acc.pred_scale;

  // Volume envelope (signed on the GameCube).
  apply_vol_env(samples, count, pb.vol_env.cur_volume, pb.vol_env.cur_volume_delta);

  // One-pole low-pass filter.
  if (pb.lpf.on) {
    const s32 a0 = pb.lpf.a0;
    const s32 b0 = pb.lpf.b0;
    s32 yn1 = pb.lpf.yn1;
    for (u32 i = 0; i < count; ++i) {
      yn1 = clamp16_i32(((a0 * s32{samples[i]}) + b0 * yn1) >> 15);
      samples[i] = static_cast<s16>(yn1);
    }
    pb.lpf.yn1 = static_cast<s16>(yn1);
  }

  mix_voice_buses(pb, samples, count, buffers, mixer);
  // Initial time delay (a phase shift for 3D sound) is not emulated.
}

// Renders a full 5 ms frame (160 samples) for 4 independent looping ADPCM
// voices in parallel, vectorizing the ADPCM and optional LPF recurrences across
// all 4 voices while keeping every sample bit-identical to process_voice().
void AxUcode::process_adpcm_batch4(Pb* pbs[4], const u32 mixers[4], int* const* buffers) {
  constexpr u32 kMaxBatchInputs = 644;
  alignas(16) s16 in_buf_storage[4][8 + kMaxBatchInputs];
  s16* in_buf[4];
  alignas(16) s16 samples_storage[4][kFrameSamples];
  s16* samples[4];

  FastAccelerator acc[4];
  const s16* coefs[4];
  u32 total_inputs[4];
  u32 n_before_ms4[4];
  u32 n_ms4[4];
  s16* dst_before[4];
  s16* dst_ms4[4];

  const u8* const aram = dsp_.aram();
  const u32 aram_size = dsp_.aram_size();
  const u32 aram_mask = aram_size - 1u;

  for (int v = 0; v < 4; ++v) {
    Pb& pb = *pbs[v];
    in_buf[v] = in_buf_storage[v] + 7;
    samples[v] = samples_storage[v];
    acc[v] = FastAccelerator{
        aram,
        aram_size,
        aram_mask,
        HILO(pb.audio_addr.loop_addr) & 0x3FFFFFFFu,
        HILO(pb.audio_addr.end_addr) & 0x3FFFFFFFu,
        HILO(pb.audio_addr.cur_addr) & 0xBFFFFFFFu,
        0x00,
        static_cast<s16>(pb.adpcm.gain),
        pb.adpcm.yn1,
        pb.adpcm.yn2,
        static_cast<u16>(pb.adpcm.pred_scale & 0x7Fu),
        false,
        &pb,
    };
    coefs[v] = pb.adpcm.coefs;
    const u32 ratio = HILO(pb.src.ratio);
    const u32 pos = pb.src.cur_addr_frac;
    if (pb.src_type == SRCTYPE_NEAREST) {
      total_inputs[v] = kFrameSamples;
      n_before_ms4[v] = 128;
      dst_before[v] = samples[v];
    } else {
      std::memcpy(in_buf[v], pb.src.last_samples, 4 * sizeof(s16));
      total_inputs[v] = static_cast<u32>((u64{pos} + kFrameSamples * u64{ratio}) >> 16);
      n_before_ms4[v] = static_cast<u32>((u64{pos} + 128u * u64{ratio}) >> 16);
      dst_before[v] = in_buf[v] + 4;
    }
    n_ms4[v] = total_inputs[v] - n_before_ms4[v];
    dst_ms4[v] = dst_before[v] + n_before_ms4[v];
  }

  // Decode ms 0..3 inputs across all 4 voices in parallel, mask pred_scale
  // bit 7 before ms 4 (matching per-ms set_pred_scale), then decode ms 4.
  FastAccelerator::read_batch_adpcm_x4(acc, coefs, dst_before, n_before_ms4);
  for (int v = 0; v < 4; ++v) acc[v].pred_scale &= 0x7F;
  FastAccelerator::read_batch_adpcm_x4(acc, coefs, dst_ms4, n_ms4);

  // Resample, store accelerator state, and apply volume envelope for each voice.
  bool all_lpf = true;
  for (int v = 0; v < 4; ++v) {
    Pb& pb = *pbs[v];
    const u32 ratio = HILO(pb.src.ratio);
    const u32 pos = pb.src.cur_addr_frac;
    if (pb.src_type == SRCTYPE_NEAREST) {
      std::memcpy(pb.src.last_samples, samples[v] + kFrameSamples - 4, 4 * sizeof(s16));
    } else if (ratio == 0x10000u) {
      std::memcpy(pb.src.last_samples, in_buf[v] + kFrameSamples, 4 * sizeof(s16));
      if (pos == 0) {
        samples[v] = in_buf[v] + 1;
      } else {
        const s32 frac = static_cast<s32>(pos);
        const s32 inv_frac = 0x10000 - frac;
        const s16* __restrict src_p = in_buf[v] + 1;
        s16* __restrict dst_p = samples[v];
        for (u32 i = 0; i < kFrameSamples; ++i)
          dst_p[i] = static_cast<s16>((s32{src_p[i]} * inv_frac + s32{src_p[i + 1]} * frac) >> 16);
      }
    } else {
      u32 p = pos;
      const s16* __restrict src_p = in_buf[v];
      s16* __restrict dst_p = samples[v];
      for (u32 i = 0; i < kFrameSamples; ++i) {
        p += ratio;
        const u32 k = p >> 16;
        const s32 frac = static_cast<s32>(p & 0xFFFFu);
        const s32 inv_frac = 0x10000 - frac;
        dst_p[i] = static_cast<s16>((s32{src_p[k]} * inv_frac + s32{src_p[k + 1]} * frac) >> 16);
      }
      std::memcpy(pb.src.last_samples, in_buf[v] + total_inputs[v], 4 * sizeof(s16));
      pb.src.cur_addr_frac = static_cast<u16>(p);
    }

    pb.audio_addr.cur_addr_hi = static_cast<u16>(acc[v].cur_addr >> 16);
    pb.audio_addr.cur_addr_lo = static_cast<u16>(acc[v].cur_addr);
    pb.adpcm.yn1 = acc[v].yn1;
    pb.adpcm.yn2 = acc[v].yn2;
    pb.adpcm.pred_scale = acc[v].pred_scale;

    apply_vol_env(samples[v], kFrameSamples, pb.vol_env.cur_volume, pb.vol_env.cur_volume_delta);

    if (!pb.lpf.on) all_lpf = false;
  }

  // One-pole low-pass filter: interleave all 4 voices so the CPU's parallel
  // integer pipelines execute all 4 serial recurrences simultaneously.
  if (all_lpf) {
    s16* __restrict s0 = samples[0];
    s16* __restrict s1 = samples[1];
    s16* __restrict s2 = samples[2];
    s16* __restrict s3 = samples[3];
    const s32 a0[4] = {pbs[0]->lpf.a0, pbs[1]->lpf.a0, pbs[2]->lpf.a0, pbs[3]->lpf.a0};
    const s32 b0[4] = {pbs[0]->lpf.b0, pbs[1]->lpf.b0, pbs[2]->lpf.b0, pbs[3]->lpf.b0};
    s32 yn1[4] = {pbs[0]->lpf.yn1, pbs[1]->lpf.yn1, pbs[2]->lpf.yn1, pbs[3]->lpf.yn1};
    for (u32 i = 0; i < kFrameSamples; ++i) {
      const s32 in_s[4] = {s0[i], s1[i], s2[i], s3[i]};
      for (int v = 0; v < 4; ++v)
        yn1[v] = std::clamp<s32>((a0[v] * in_s[v] + b0[v] * yn1[v]) >> 15, -0x8000, 0x7FFF);
      s0[i] = static_cast<s16>(yn1[0]);
      s1[i] = static_cast<s16>(yn1[1]);
      s2[i] = static_cast<s16>(yn1[2]);
      s3[i] = static_cast<s16>(yn1[3]);
    }
    for (int v = 0; v < 4; ++v) pbs[v]->lpf.yn1 = static_cast<s16>(yn1[v]);
  } else {
    for (int v = 0; v < 4; ++v) {
      Pb& pb = *pbs[v];
      if (!pb.lpf.on) continue;
      const s32 a0 = pb.lpf.a0;
      const s32 b0 = pb.lpf.b0;
      s32 yn1 = pb.lpf.yn1;
      s16* __restrict sv = samples[v];
      for (u32 i = 0; i < kFrameSamples; ++i) {
        yn1 = clamp16_i32(((a0 * s32{sv[i]}) + b0 * yn1) >> 15);
        sv[i] = static_cast<s16>(yn1);
      }
      pb.lpf.yn1 = static_cast<s16>(yn1);
    }
  }

  // Mix all 4 voices into the buses.
  for (int v = 0; v < 4; ++v) mix_voice_buses(*pbs[v], samples[v], kFrameSamples, buffers, mixers[v]);
}

// --- Buses --------------------------------------------------------------------------------

// Sends an aux bus to the CPU (for its effects), then mixes the CPU's
// returned samples into the main bus.
void AxUcode::mix_aux(int aux_id, u32 write_addr, u32 read_addr) {
  const int first = aux_id == 0 ? AUXA_L : AUXB_L;
  if (write_addr) {
    for (int b = 0; b < 3; ++b) write_be32(write_addr + b * kFrameSamples * 4, buses_[first + b], kFrameSamples);
  }
  int in[3 * kFrameSamples];
  if (!read_be32(read_addr, in, std::size(in))) return;
  for (int b = 0; b < 3; ++b)
    for (u32 i = 0; i < kFrameSamples; ++i) buses_[MAIN_L + b][i] += in[b * kFrameSamples + i];
}

void AxUcode::upload_lrs(u32 dst_addr) {
  for (int b = 0; b < 3; ++b) write_be32(dst_addr + b * kFrameSamples * 4, buses_[MAIN_L + b], kFrameSamples);
}

void AxUcode::set_main_lr(u32 src_addr) {
  int in[kFrameSamples];
  if (!read_be32(src_addr, in, kFrameSamples)) return;
  for (u32 i = 0; i < kFrameSamples; ++i) {
    buses_[MAIN_L][i] = in[i];
    buses_[MAIN_R][i] = in[i];
    buses_[MAIN_S][i] = 0;
  }
}

void AxUcode::run_compressor(u16 threshold, u16 release_frames, u32 table_addr) {
  bool triggered = false;
  for (u32 i = 0; i < kFrameSamples && !triggered; ++i)
    triggered = std::abs(buses_[MAIN_L][i]) > int{threshold} || std::abs(buses_[MAIN_R][i]) > int{threshold};

  constexpr u32 kFrameBytes = kFrameSamples * 2;
  u32 table_offset = 0;
  if (triggered) {
    // One attack frame, chosen by where the previous release got to.
    table_offset = compressor_pos_ * kFrameBytes;
    compressor_pos_ = release_frames;
  } else if (compressor_pos_) {
    // Release ramps follow the 11 attack ramps.
    --compressor_pos_;
    table_offset = (11 + compressor_pos_) * kFrameBytes;
  } else {
    return;
  }
  u16 ramp[kFrameSamples];
  if (!read_be16(table_addr + table_offset, ramp, kFrameSamples)) return;
  for (u32 i = 0; i < kFrameSamples; ++i) {
    buses_[MAIN_L][i] = static_cast<int>((s64{buses_[MAIN_L][i]} * ramp[i]) >> 15);
    buses_[MAIN_R][i] = static_cast<int>((s64{buses_[MAIN_R][i]} * ramp[i]) >> 15);
  }
}

// The final mix: surround to `surround_addr`, and stereo 16-bit samples,
// right then left, to `lr_addr` for the audio DMA.
void AxUcode::output_samples(u32 lr_addr, u32 surround_addr) {
  write_be32(surround_addr, buses_[MAIN_S], kFrameSamples);
  u8* p = dsp_.ram(lr_addr, kFrameSamples * 4);
  if (!p) return;
  const int* __restrict main_r = buses_[MAIN_R];
  const int* __restrict main_l = buses_[MAIN_L];
  for (u32 i = 0; i < kFrameSamples; ++i) {
    const u16 r = static_cast<u16>(clamp16_s32(main_r[i]));
    const u16 l = static_cast<u16>(clamp16_s32(main_l[i]));
    ppc::store_be<u32>(p + i * 4, (u32{r} << 16) | l);
  }
}

void AxUcode::mix_auxb_lr(u32 ul_addr, u32 dl_addr) {
  write_be32(ul_addr, buses_[AUXB_L], kFrameSamples);
  write_be32(ul_addr + kFrameSamples * 4, buses_[AUXB_R], kFrameSamples);
  int in[2 * kFrameSamples];
  if (!read_be32(dl_addr, in, std::size(in))) return;
  for (u32 i = 0; i < kFrameSamples; ++i) {
    buses_[AUXB_L][i] = in[i];
    buses_[MAIN_L][i] += in[i];
    buses_[AUXB_R][i] = in[kFrameSamples + i];
    buses_[MAIN_R][i] += in[kFrameSamples + i];
  }
}

void AxUcode::set_opposite_lr(u32 src_addr) {
  int in[kFrameSamples];
  if (!read_be32(src_addr, in, kFrameSamples)) return;
  for (u32 i = 0; i < kFrameSamples; ++i) {
    buses_[MAIN_L][i] = -in[i];
    buses_[MAIN_R][i] = in[i];
    buses_[MAIN_S][i] = 0;
  }
}

// Sends aux A (all three channels) and aux B surround to the CPU, then mixes
// the CPU's samples into main L/R and aux B L/R.
void AxUcode::send_aux_and_mix(u32 auxa_lrs_up, u32 auxb_s_up, u32 main_l_dl, u32 main_r_dl, u32 auxb_l_dl,
                               u32 auxb_r_dl) {
  for (int b = 0; b < 3; ++b) write_be32(auxa_lrs_up + b * kFrameSamples * 4, buses_[AUXA_L + b], kFrameSamples);
  write_be32(auxb_s_up, buses_[AUXB_S], kFrameSamples);
  const int dl_buses[4] = {MAIN_L, MAIN_R, AUXB_L, AUXB_R};
  const u32 dl_addrs[4] = {main_l_dl, main_r_dl, auxb_l_dl, auxb_r_dl};
  for (int i = 0; i < 4; ++i) {
    int in[kFrameSamples];
    if (!read_be32(dl_addrs[i], in, kFrameSamples)) continue;
    for (u32 j = 0; j < kFrameSamples; ++j) buses_[dl_buses[i]][j] += in[j];
  }
}

}  // namespace dsp
