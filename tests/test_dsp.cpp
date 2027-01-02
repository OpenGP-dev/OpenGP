// SPDX-License-Identifier: GPL-3.0-or-later
//
// The DSP: the ARAM accelerator's sample decoding and the AX microcode's
// voice mixing, on hand-made voices (no game data).

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <vector>

#include "dsp/accelerator.h"
#include "dsp/ax.h"
#include "hw/ai.h"
#include "hw/dsp.h"
#include "hw/hardware.h"
#include "ppc/memory.h"

using namespace gekko;

namespace {

class TestAccelerator : public dsp::Accelerator {
 public:
  std::vector<u8> memory = std::vector<u8>(256, 0);
  int ends = 0;

 protected:
  void on_sample_read_end() override { ++ends; }
  u8 read_memory(u32 address) override { return memory[address % memory.size()]; }
};

// The same decoding, written out plainly.
s16 adpcm_reference(int nibble, int scale, s32 c1, s32 c2, s16 yn1, s16 yn2) {
  if (nibble >= 8) nibble -= 16;
  const s32 v = (nibble << scale) + ((0x400 + c1 * yn1 + c2 * yn2) >> 11);
  return static_cast<s16>(std::clamp(v, -0x8000, 0x7FFF));
}

// A machine with just memory and the DSP.
struct Rig {
  ppc::GuestMemory memory;
  std::unique_ptr<hw::Hardware> hw;
  hw::DspDevice* dsp = nullptr;

  Rig() {
    REQUIRE(memory.init(ppc::MEM1_SIZE_GAMECUBE));
    hw = std::make_unique<hw::Hardware>(memory.base(), memory.mem1_size());
    auto device = std::make_unique<hw::DspDevice>(*hw);
    dsp = device.get();
    hw->map(0x5000, 0x1000, std::move(device));
    dsp->write(0x0A, 0x0800, 2);  // out of halt (keeping DSPInit set: no init microcode)
    CHECK(mail() == 0x8071FEED);  // the boot ROM's greeting
  }
  void w16(u32 addr, u16 v) { ppc::store_be<u16>(hw->ram(addr, 2), v); }
  u16 r16(u32 addr) { return ppc::load_be<u16>(hw->ram(addr, 2)); }
  u32 mail() { return (u32{static_cast<u16>(dsp->read(0x04, 2))} << 16) | static_cast<u16>(dsp->read(0x06, 2)); }
};

// Word offsets into an AX parameter block.
enum : u32 {
  PB_NEXT_HI = 0,
  PB_THIS_HI = 2,
  PB_SRC_TYPE = 4,
  PB_MIXER_CONTROL = 6,
  PB_RUNNING = 7,
  PB_IS_STREAM = 8,
  PB_MAIN_LEFT = 9,  // volume, delta
  PB_MAIN_RIGHT = 11,
  PB_AUXA_LEFT = 13,
  PB_AUXA_RIGHT = 15,
  PB_AUXB_LEFT = 17,
  PB_AUXB_RIGHT = 19,
  PB_AUXB_SURROUND = 21,
  PB_MAIN_SURROUND = 23,
  PB_AUXA_SURROUND = 25,
  PB_UPDATES = 34,  // 5 counts, then the address
  PB_DPOP = 41,     // 9 words
  PB_VOL_ENV = 50,
  PB_LOOPING = 55,
  PB_FORMAT = 56,
  PB_LOOP_ADDR = 57,
  PB_END_ADDR = 59,
  PB_CUR_ADDR = 61,
  PB_ADPCM_COEFS = 63,
  PB_GAIN = 79,
  PB_PRED_SCALE = 80,
  PB_YN1 = 81,
  PB_YN2 = 82,
  PB_RATIO = 83,
  PB_CUR_ADDR_FRAC = 85,
  PB_LAST_SAMPLES = 86,
  PB_LOOP_PRED_SCALE = 90,
  PB_LOOP_YN1 = 91,
  PB_LOOP_YN2 = 92,
  PB_LPF_ON = 93,
  PB_LPF_YN1 = 94,
  PB_LPF_A0 = 95,
  PB_LPF_B0 = 96,
  PB_LOOP_COUNTER = 97,
  PB_WORDS = 122,
};

constexpr u32 kPb = 0x00010000;
constexpr u32 kInit = 0x00011000;  // 27 zero words: the buses start silent
constexpr u32 kCmdList = 0x00012000;
constexpr u32 kOut = 0x00013000;
constexpr u32 kSurround = 0x00014000;
constexpr u32 kUpdates = 0x00015000;

// A 16-bit PCM voice at ARAM sample address `start` .. `end`, mixed to main
// left (volume 1.0) and right (0.5), no resampling.
void write_pcm_voice(Rig& rig, u32 start, u32 end, bool looping) {
  auto pb = [&](u32 word, u16 v) { rig.w16(kPb + word * 2, v); };
  auto pb32 = [&](u32 word, u32 v) {
    pb(word, static_cast<u16>(v >> 16));
    pb(word + 1, static_cast<u16>(v));
  };
  pb32(PB_NEXT_HI, 0);
  pb(PB_SRC_TYPE, 2);          // none
  pb(PB_MIXER_CONTROL, 0x3);   // main L and R
  pb(PB_RUNNING, 1);
  pb(PB_MAIN_LEFT, 0x8000);
  pb(PB_MAIN_RIGHT, 0x4000);
  pb(PB_VOL_ENV, 0x7FFF);
  pb(PB_LOOPING, looping ? 1 : 0);
  pb(PB_FORMAT, 0x0A);  // 16-bit PCM
  pb32(PB_LOOP_ADDR, start);
  pb32(PB_END_ADDR, end);
  pb32(PB_CUR_ADDR, start);
  pb(PB_GAIN, 0x800);
  pb32(PB_UPDATES + 5, kUpdates);
}

// Runs one frame: SETUP, the voice, OUTPUT.
void run_frame(Rig& rig, dsp::AxUcode& ax) {
  auto hi = [](u32 v) { return static_cast<u16>(v >> 16); };
  auto lo = [](u32 v) { return static_cast<u16>(v); };
  const u16 list[] = {0x0000, hi(kInit),     lo(kInit),     0x0002,  hi(kPb),  lo(kPb), 0x0003,
                      0x000E, hi(kSurround), lo(kSurround), hi(kOut), lo(kOut), 0x000F};
  for (u32 i = 0; i < std::size(list); ++i) rig.w16(kCmdList + i * 2, list[i]);
  ax.handle_mail(0xBABE0000 | static_cast<u32>(std::size(list)));
  ax.handle_mail(kCmdList);
}

s16 env(s16 sample) { return static_cast<s16>((s32{sample} * 0x7FFF) >> 15); }
s16 out_left(Rig& rig, u32 i) { return static_cast<s16>(rig.r16(kOut + i * 4 + 2)); }
s16 out_right(Rig& rig, u32 i) { return static_cast<s16>(rig.r16(kOut + i * 4)); }

}  // namespace

TEST_CASE("ADPCM: one frame decodes like the reference, then the end of the sample loops") {
  TestAccelerator acc;
  s16 coefs[16] = {};
  coefs[2 * 2] = 1800;  // predictor 2
  coefs[2 * 2 + 1] = -700;
  // Frame at byte 0: header (predictor 2, scale 3), then 14 nibbles.
  const u8 frame[8] = {0x23, 0x17, 0xF8, 0x3C, 0x90, 0x5A, 0xE2, 0x46};
  std::copy(std::begin(frame), std::end(frame), acc.memory.begin());
  acc.memory[8] = 0x23;  // the next frame's header
  acc.set_sample_format(0);  // ADPCM
  acc.set_start_address(2);  // nibble addresses: after the header
  acc.set_end_address(15);
  acc.set_current_address(2);
  acc.set_pred_scale(0x23);
  acc.set_yn1(0);
  acc.set_yn2(0);

  s16 yn1 = 0, yn2 = 0;
  for (int i = 0; i < 14; ++i) {
    const u8 byte = frame[1 + i / 2];
    const int nibble = (i & 1) ? (byte & 0xF) : (byte >> 4);
    const s16 expected = adpcm_reference(nibble, 3, 1800, -700, yn1, yn2);
    CHECK(static_cast<s16>(acc.read_sample(coefs)) == expected);
    yn2 = yn1;
    yn1 = expected;
  }
  CHECK(acc.ends == 1);
  CHECK(acc.current_address() == 2);
  // Until the loop state is reloaded (YN2 written), reads return silence.
  CHECK(acc.read_sample(coefs) == 0);
  acc.set_yn2(0);
  CHECK(acc.read_sample(coefs) != 0);
}

TEST_CASE("AX: a looping PCM voice is mixed to the output, right channel first") {
  Rig rig;
  const u32 start = 0x1000;  // in 16-bit samples
  for (u32 i = 0; i < 16; ++i) ppc::store_be<u16>(rig.dsp->aram() + (start + i) * 2, static_cast<u16>(i * 1000 - 7000));
  write_pcm_voice(rig, start, start + 15, true);

  dsp::AxUcode ax(*rig.dsp, 0x3AD3B7AC);
  run_frame(rig, ax);

  for (u32 i = 0; i < dsp::AxUcode::kFrameSamples; ++i) {
    const s16 s = env(static_cast<s16>((i % 16) * 1000 - 7000));
    INFO("sample ", i);
    REQUIRE(out_left(rig, i) == s);
    REQUIRE(out_right(rig, i) == static_cast<s16>((s32{s} * 0x4000) >> 15));
  }
  // 160 samples is 10 times round the loop: back at the start, still playing.
  CHECK(rig.r16(kPb + PB_RUNNING * 2) == 1);
  CHECK(rig.r16(kPb + (PB_CUR_ADDR + 1) * 2) == start);
  // The microcode reports the frame done.
  CHECK(rig.mail() == hw::DspUcode::DSP_YIELD);
}

TEST_CASE("AX: a one-shot voice stops at its end") {
  Rig rig;
  const u32 start = 0x2000;
  for (u32 i = 0; i < 40; ++i) ppc::store_be<u16>(rig.dsp->aram() + (start + i) * 2, 3000);
  write_pcm_voice(rig, start, start + 39, false);

  dsp::AxUcode ax(*rig.dsp, 0x3AD3B7AC);
  run_frame(rig, ax);
  CHECK(out_left(rig, 39) == env(3000));
  CHECK(out_left(rig, 40) == 0);
  CHECK(out_left(rig, 159) == 0);
  CHECK(rig.r16(kPb + PB_RUNNING * 2) == 0);
}

TEST_CASE("AX: parameter updates apply at their millisecond") {
  Rig rig;
  const u32 start = 0x3000;
  for (u32 i = 0; i < 16; ++i) ppc::store_be<u16>(rig.dsp->aram() + (start + i) * 2, 2000);
  write_pcm_voice(rig, start, start + 15, true);
  // In the third millisecond (samples 64-95), main left's volume becomes 0.
  rig.w16(kPb + (PB_UPDATES + 2) * 2, 1);
  rig.w16(kUpdates, PB_MAIN_LEFT);
  rig.w16(kUpdates + 2, 0);

  dsp::AxUcode ax(*rig.dsp, 0x3AD3B7AC);
  run_frame(rig, ax);
  CHECK(out_left(rig, 63) == env(2000));
  CHECK(out_left(rig, 64) == 0);
  CHECK(out_left(rig, 159) == 0);
  CHECK(out_right(rig, 159) == env(2000) / 2);
}

namespace {

// Plain, unoptimized reference implementation of AX PB-list voice mixing built
// directly on dsp::Accelerator, used for bit-exact differential verification.
struct RefVolumeData {
  u16 volume;
  u16 volume_delta;
};

struct RefPb {
  u16 next_pb_hi, next_pb_lo;
  u16 this_pb_hi, this_pb_lo;
  u16 src_type, coef_select, mixer_control, running, is_stream;
  struct {
    RefVolumeData main_left, main_right;
    RefVolumeData auxA_left, auxA_right;
    RefVolumeData auxB_left, auxB_right;
    RefVolumeData auxB_surround, main_surround, auxA_surround;
  } mixer;
  u16 initial_time_delay[7];
  struct {
    u16 num_updates[5];
    u16 data_hi, data_lo;
  } updates;
  struct {
    s16 main_left, auxA_left, auxB_left;
    s16 main_right, auxA_right, auxB_right;
    s16 main_surround, auxA_surround, auxB_surround;
  } dpop;
  struct {
    s16 cur_volume, cur_volume_delta;
  } vol_env;
  u16 unknown3[3];
  struct {
    u16 looping, sample_format;
    u16 loop_addr_hi, loop_addr_lo;
    u16 end_addr_hi, end_addr_lo;
    u16 cur_addr_hi, cur_addr_lo;
  } audio_addr;
  struct {
    s16 coefs[16];
    u16 gain, pred_scale;
    s16 yn1, yn2;
  } adpcm;
  struct {
    u16 ratio_hi, ratio_lo, cur_addr_frac;
    s16 last_samples[4];
  } src;
  struct {
    u16 pred_scale, yn1, yn2;
  } adpcm_loop_info;
  struct {
    u16 on;
    s16 yn1;
    u16 a0;
    s16 b0;
  } lpf;
  u16 loop_counter;
  u16 padding[24];
};
static_assert(sizeof(RefPb) == PB_WORDS * 2);

class RefAccelerator final : public dsp::Accelerator {
 public:
  RefAccelerator(const u8* aram, u32 size) : aram_(aram), mask_(size - 1) {}
  RefPb* pb = nullptr;

 protected:
  void on_sample_read_end() override {
    if (pb->audio_addr.looping) {
      set_pred_scale(pb->adpcm_loop_info.pred_scale);
      if (pb->is_stream != 1) {
        set_yn1(static_cast<s16>(pb->adpcm_loop_info.yn1));
        set_yn2(static_cast<s16>(pb->adpcm_loop_info.yn2));
      } else {
        set_yn1(yn1());
        set_yn2(yn2());
        pb->loop_counter++;
      }
    } else {
      pb->running = 0;
    }
  }
  u8 read_memory(u32 address) override { return aram_[address & mask_]; }

 private:
  const u8* aram_;
  u32 mask_;
};

s16 ref_clamp16(s64 v) { return static_cast<s16>(std::clamp<s64>(v, -0x8000, 0x7FFF)); }

u32 ref_hilo(u16 hi, u16 lo) { return (u32{hi} << 16) | lo; }

u32 ref_mixer_control(u32 crc, u32 mc) {
  enum : u32 {
    ML = 0x000001, MLR = 0x000002, MR = 0x000004, MRR = 0x000008, MS = 0x000010, MSR = 0x000020,
    AL = 0x000040, ALR = 0x000080, AR = 0x000100, ARR = 0x000200, AS = 0x000400, ASR = 0x000800,
    BL = 0x001000, BLR = 0x002000, BR = 0x004000, BRR = 0x008000, BS = 0x010000, BSR = 0x020000,
  };
  u32 ret = 0;
  if (crc == 0x4E8A8B21u) {
    if (mc & 0x0010) {
      ret |= ML | MR;
      if ((mc & 0x0006) == 0) ret |= BL | BR;
      if ((mc & 0x0007) == 1) ret |= AL | AR | AS;
    } else {
      ret |= ML | MR;
      if (mc & 0x0001) ret |= AL | AR;
      if (mc & 0x0002) ret |= BL | BR;
      if (mc & 0x0004) {
        ret |= MS;
        if (ret & AL) ret |= AS;
        if (ret & BL) ret |= BS;
      }
    }
    if (mc & 0x0008) ret |= 0xAAAAAAu;
    return ret;
  }
  if (mc & 0x0001) ret |= ML;
  if (mc & 0x0002) ret |= MR;
  if (mc & 0x0004) ret |= MS;
  if (mc & 0x0008) ret |= MLR | MRR | MSR;
  if (mc & 0x0010) ret |= AL;
  if (mc & 0x0020) ret |= AR;
  if (mc & 0x0040) ret |= ALR | ARR;
  if (mc & 0x0080) ret |= AS;
  if (mc & 0x0100) ret |= ASR;
  if (mc & 0x0200) ret |= BL;
  if (mc & 0x0400) ret |= BR;
  if (mc & 0x0800) ret |= BLR | BRR;
  if (mc & 0x1000) ret |= BS;
  if (mc & 0x2000) ret |= BSR;
  return ret;
}

void ref_run_frame(hw::Hardware& hw, const u8* aram, u32 aram_size, u32 crc, u32 pb_addr,
                   u32 auxa_out, u32 auxb_out, u32 surr_out, u32 lr_out) {
  constexpr u32 kS = dsp::AxUcode::kFrameSamples;
  int buses[9][kS]{};
  const bool has_lpf = crc != 0x4E8A8B21u;
  constexpr u32 kLpfWord = offsetof(RefPb, lpf) / 2;
  constexpr u32 kAfterLpfWord = offsetof(RefPb, loop_counter) / 2;
  const u32 stored_words = has_lpf ? PB_WORDS : PB_WORDS - (kAfterLpfWord - kLpfWord);
  RefAccelerator acc(aram, aram_size);

  auto read_be16 = [&](u32 addr, u16* dst, u32 n) {
    const u8* p = hw.ram(addr, n * 2);
    if (!p) return false;
    for (u32 i = 0; i < n; ++i) dst[i] = ppc::load_be<u16>(p + i * 2);
    return true;
  };
  auto write_be16 = [&](u32 addr, const u16* src, u32 n) {
    u8* p = hw.ram(addr, n * 2);
    if (!p) return;
    for (u32 i = 0; i < n; ++i) ppc::store_be<u16>(p + i * 2, src[i]);
  };
  auto write_be32 = [&](u32 addr, const int* src, u32 n) {
    u8* p = hw.ram(addr, n * 4);
    if (!p) return;
    for (u32 i = 0; i < n; ++i) ppc::store_be<u32>(p + i * 4, static_cast<u32>(src[i]));
  };

  for (int guard = 0; pb_addr && guard < 1024; ++guard) {
    RefPb pb{};
    u16* words = reinterpret_cast<u16*>(&pb);
    u16 raw[PB_WORDS];
    if (!read_be16(pb_addr, raw, stored_words)) break;
    if (has_lpf) {
      std::memcpy(words, raw, sizeof(raw));
    } else {
      std::memcpy(words, raw, kLpfWord * 2);
      std::memcpy(words + kAfterLpfWord, raw + kLpfWord, (PB_WORDS - kAfterLpfWord) * 2);
    }

    struct Upd {
      u16 offset, value;
    } updates[32]{};
    const bool have_updates =
        read_be16(ref_hilo(pb.updates.data_hi, pb.updates.data_lo), reinterpret_cast<u16*>(updates), 64);

    int* buffers[9];
    for (int b = 0; b < 9; ++b) buffers[b] = buses[b];

    for (int ms = 0; ms < 5; ++ms) {
      u32 first = 0;
      for (int i = 0; i < ms; ++i) first += pb.updates.num_updates[i];
      const u32 count = pb.updates.num_updates[ms];
      if (first < 32 && count <= 32 - first) {
        for (u32 i = first; i < first + count; ++i)
          if (have_updates && updates[i].offset < PB_WORDS) words[updates[i].offset] = updates[i].value;
      }

      if (pb.running == 1) {
        acc.pb = &pb;
        acc.set_start_address(ref_hilo(pb.audio_addr.loop_addr_hi, pb.audio_addr.loop_addr_lo));
        acc.set_end_address(ref_hilo(pb.audio_addr.end_addr_hi, pb.audio_addr.end_addr_lo));
        acc.set_current_address(ref_hilo(pb.audio_addr.cur_addr_hi, pb.audio_addr.cur_addr_lo));
        acc.set_sample_format(pb.audio_addr.sample_format);
        acc.set_yn1(pb.adpcm.yn1);
        acc.set_yn2(pb.adpcm.yn2);
        acc.set_gain(static_cast<s16>(pb.adpcm.gain));
        acc.set_pred_scale(pb.adpcm.pred_scale);

        s16 samples[32];
        if (pb.src_type == 2) {
          for (u32 i = 0; i < 32; ++i) samples[i] = static_cast<s16>(acc.read_sample(pb.adpcm.coefs));
          std::memcpy(pb.src.last_samples, samples + 28, 4 * sizeof(s16));
        } else {
          s16 temp[4];
          u32 idx = 0;
          for (int i = 0; i < 4; ++i) temp[idx++ & 3] = pb.src.last_samples[i];
          u32 pos = pb.src.cur_addr_frac;
          const u32 ratio = ref_hilo(pb.src.ratio_hi, pb.src.ratio_lo);
          for (u32 i = 0; i < 32; ++i) {
            pos += ratio;
            while (pos >= 0x10000) {
              temp[idx++ & 3] = static_cast<s16>(acc.read_sample(pb.adpcm.coefs));
              pos -= 0x10000;
            }
            const u16 frac = pos & 0xFFFF;
            const u16 inv_frac = static_cast<u16>(-frac);
            if (frac) {
              const s32 s0 = temp[idx++ & 3];
              const s32 s1 = temp[idx++ & 3];
              samples[i] = static_cast<s16>((s0 * inv_frac + s1 * frac) >> 16);
              idx += 2;
            } else {
              samples[i] = temp[idx++ & 3];
              idx += 3;
            }
          }
          for (int i = 3; i >= 0; --i) pb.src.last_samples[i] = temp[--idx & 3];
          pb.src.cur_addr_frac = static_cast<u16>(pos);
        }

        pb.audio_addr.cur_addr_hi = static_cast<u16>(acc.current_address() >> 16);
        pb.audio_addr.cur_addr_lo = static_cast<u16>(acc.current_address());
        pb.adpcm.yn1 = acc.yn1();
        pb.adpcm.yn2 = acc.yn2();
        pb.adpcm.pred_scale = acc.pred_scale();

        for (s16& s : samples) {
          s = ref_clamp16((s32{s} * pb.vol_env.cur_volume) >> 15);
          pb.vol_env.cur_volume = static_cast<s16>(pb.vol_env.cur_volume + pb.vol_env.cur_volume_delta);
        }
        if (pb.lpf.on) {
          for (s16& s : samples) {
            pb.lpf.yn1 = ref_clamp16((s32{pb.lpf.a0} * s + s32{pb.lpf.b0} * pb.lpf.yn1) >> 15);
            s = pb.lpf.yn1;
          }
        }

        const u32 mixer = ref_mixer_control(crc, pb.mixer_control);
        auto mix_bus = [&](u32 on, u32 ramp, int b, RefVolumeData& vd, s16& dpop) {
          if (!(mixer & on)) return;
          const u16 delta = (mixer & ramp) ? vd.volume_delta : 0;
          for (u32 i = 0; i < 32; ++i) {
            const s16 sample = ref_clamp16((s64{samples[i]} * vd.volume) >> 15);
            buffers[b][i] += sample;
            vd.volume = static_cast<u16>(vd.volume + delta);
            dpop = sample;
          }
        };
        mix_bus(0x000001, 0x000002, 0, pb.mixer.main_left, pb.dpop.main_left);
        mix_bus(0x000004, 0x000008, 1, pb.mixer.main_right, pb.dpop.main_right);
        mix_bus(0x000010, 0x000020, 2, pb.mixer.main_surround, pb.dpop.main_surround);
        mix_bus(0x000040, 0x000080, 3, pb.mixer.auxA_left, pb.dpop.auxA_left);
        mix_bus(0x000100, 0x000200, 4, pb.mixer.auxA_right, pb.dpop.auxA_right);
        mix_bus(0x000400, 0x000800, 5, pb.mixer.auxA_surround, pb.dpop.auxA_surround);
        mix_bus(0x001000, 0x002000, 6, pb.mixer.auxB_left, pb.dpop.auxB_left);
        mix_bus(0x004000, 0x008000, 7, pb.mixer.auxB_right, pb.dpop.auxB_right);
        mix_bus(0x010000, 0x020000, 8, pb.mixer.auxB_surround, pb.dpop.auxB_surround);
      }

      for (int*& p : buffers) p += 32;
    }

    if (has_lpf) {
      std::memcpy(raw, words, sizeof(raw));
    } else {
      std::memcpy(raw, words, kLpfWord * 2);
      std::memcpy(raw + kLpfWord, words + kAfterLpfWord, (PB_WORDS - kAfterLpfWord) * 2);
    }
    write_be16(pb_addr, raw, stored_words);
    pb_addr = ref_hilo(pb.next_pb_hi, pb.next_pb_lo);
  }

  for (int b = 0; b < 3; ++b) write_be32(auxa_out + b * kS * 4, buses[3 + b], kS);
  for (int b = 0; b < 3; ++b) write_be32(auxb_out + b * kS * 4, buses[6 + b], kS);
  write_be32(surr_out, buses[2], kS);
  u16 out[2 * kS];
  for (u32 i = 0; i < kS; ++i) {
    out[2 * i + 0] = static_cast<u16>(ref_clamp16(buses[1][i]));
    out[2 * i + 1] = static_cast<u16>(ref_clamp16(buses[0][i]));
  }
  write_be16(lr_out, out, 2 * kS);
}

u32 test_rng(u32& state) {
  state ^= state << 13;
  state ^= state >> 17;
  state ^= state << 5;
  return state;
}

void run_ax_full_cmdlist(Rig& rig, dsp::AxUcode& ax, u32 pb_head, u32 init_addr, u32 auxa_out, u32 auxb_out,
                         u32 aux_zero_in, u32 surr_out, u32 lr_out) {
  auto hi = [](u32 v) { return static_cast<u16>(v >> 16); };
  auto lo = [](u32 v) { return static_cast<u16>(v); };
  const u16 list[] = {
      0x0000, hi(init_addr),   lo(init_addr),
      0x0002, hi(pb_head),     lo(pb_head),
      0x0003,
      0x0004, hi(auxa_out),    lo(auxa_out),    hi(aux_zero_in), lo(aux_zero_in),
      0x0005, hi(auxb_out),    lo(auxb_out),    hi(aux_zero_in), lo(aux_zero_in),
      0x000E, hi(surr_out),    lo(surr_out),    hi(lr_out),      lo(lr_out),
      0x000F,
  };
  for (u32 i = 0; i < std::size(list); ++i) rig.w16(kCmdList + i * 2, list[i]);
  ax.handle_mail(0xBABE0000u | static_cast<u32>(std::size(list)));
  ax.handle_mail(kCmdList);
  ax.handle_mail(hw::DspUcode::MAIL_CONTINUE);
}

void compare_ax_against_reference(u32 crc, int frames,
                                  const std::function<void(Rig&, u32 pb_base, u32 pb_stride, int& num_voices,
                                                           u32 updates_base)>& populate) {
  constexpr u32 kPbBase = 0x00040000;
  constexpr u32 kPbStride = 0x200;
  constexpr u32 kInitZero = 0x00020000;
  constexpr u32 kAuxAOut = 0x00021000;
  constexpr u32 kAuxBOut = 0x00023000;
  constexpr u32 kAuxZeroIn = 0x00025000;
  constexpr u32 kSurrOut = 0x00027000;
  constexpr u32 kLrOut = 0x00028000;
  constexpr u32 kUpdatesBase = 0x00029000;

  Rig rig_opt;
  Rig rig_ref;

  // Fill both ARAMs with identical deterministic ADPCM/PCM/edge-case data.
  u32 rng = 0x51A7BEEFu;
  u8* aram_opt = rig_opt.dsp->aram();
  const u32 aram_size = rig_opt.dsp->aram_size();
  for (u32 off = 0; off < 0x100000; off += 8) {
    const u32 r = test_rng(rng);
    // Deliberately set bit 7 on some frame headers to test pred_scale masking.
    const u8 bit7 = ((off & 0x38) == 0x18) ? 0x80u : 0u;
    aram_opt[off] = static_cast<u8>(bit7 | ((r & 7) << 4) | ((r >> 4) % 15));
    for (u32 j = 1; j < 8; ++j) aram_opt[off + j] = static_cast<u8>(test_rng(rng));
  }
  // Fill near the very end of ARAM (16 MiB boundary) to test wraparound!
  for (u32 off = aram_size - 4096; off < aram_size; ++off) aram_opt[off] = static_cast<u8>(test_rng(rng));
  std::memcpy(rig_ref.dsp->aram(), aram_opt, aram_size);

  int num_voices = 0;
  populate(rig_opt, kPbBase, kPbStride, num_voices, kUpdatesBase);
  int num_voices_ref = 0;
  populate(rig_ref, kPbBase, kPbStride, num_voices_ref, kUpdatesBase);
  REQUIRE(num_voices == num_voices_ref);

  dsp::AxUcode ax(*rig_opt.dsp, crc);
  for (int f = 0; f < frames; ++f) {
    run_ax_full_cmdlist(rig_opt, ax, kPbBase, kInitZero, kAuxAOut, kAuxBOut, kAuxZeroIn, kSurrOut, kLrOut);
    ref_run_frame(*rig_ref.hw, rig_ref.dsp->aram(), aram_size, crc, kPbBase, kAuxAOut, kAuxBOut, kSurrOut, kLrOut);

    INFO("frame ", f, " crc ", std::hex, crc);
    REQUIRE(std::memcmp(rig_opt.hw->ram(kLrOut, 160 * 4), rig_ref.hw->ram(kLrOut, 160 * 4), 160 * 4) == 0);
    REQUIRE(std::memcmp(rig_opt.hw->ram(kSurrOut, 160 * 4), rig_ref.hw->ram(kSurrOut, 160 * 4), 160 * 4) == 0);
    REQUIRE(std::memcmp(rig_opt.hw->ram(kAuxAOut, 3 * 160 * 4), rig_ref.hw->ram(kAuxAOut, 3 * 160 * 4),
                        3 * 160 * 4) == 0);
    REQUIRE(std::memcmp(rig_opt.hw->ram(kAuxBOut, 3 * 160 * 4), rig_ref.hw->ram(kAuxBOut, 3 * 160 * 4),
                        3 * 160 * 4) == 0);
    for (int v = 0; v < num_voices; ++v) {
      const u32 addr = kPbBase + static_cast<u32>(v) * kPbStride;
      INFO("voice ", v);
      REQUIRE(std::memcmp(rig_opt.hw->ram(addr, PB_WORDS * 2), rig_ref.hw->ram(addr, PB_WORDS * 2), PB_WORDS * 2) == 0);
    }
  }
}

}  // namespace

TEST_CASE("AX differential: 64-voice stress across ADPCM, PCM16, PCM8, pitches, LPF, ramps, loops, and quirks") {
  auto populate = [](Rig& rig, u32 pb_base, u32 pb_stride, int& num_voices, u32 updates_base) {
    num_voices = 64;
    u32 rng = 0x13579BDFu;
    for (int v = 0; v < num_voices; ++v) {
      const u32 addr = pb_base + static_cast<u32>(v) * pb_stride;
      const u32 next = (v + 1 < num_voices) ? (pb_base + static_cast<u32>(v + 1) * pb_stride) : 0;
      auto pb = [&](u32 w, u16 val) { rig.w16(addr + w * 2, val); };
      auto pb32 = [&](u32 w, u32 val) {
        pb(w, static_cast<u16>(val >> 16));
        pb(w + 1, static_cast<u16>(val));
      };

      pb32(PB_NEXT_HI, next);
      pb32(PB_THIS_HI, addr);

      // Mix of inactive voices interleaved with active voices.
      if (v % 9 == 8) {
        pb(PB_RUNNING, 0);
        // Voice 17 wakes up via per-ms parameter update at ms 2!
        if (v == 17) {
          const u32 upd_addr = updates_base + 0x100;
          pb(PB_UPDATES + 2, 2);
          pb32(PB_UPDATES + 5, upd_addr);
          rig.w16(upd_addr + 0, PB_RUNNING);
          rig.w16(upd_addr + 2, 1);
          rig.w16(upd_addr + 4, PB_MAIN_LEFT);
          rig.w16(upd_addr + 6, 0x7000);
          pb(PB_FORMAT, 0x0A);
          pb(PB_LOOPING, 1);
          pb32(PB_LOOP_ADDR, 0x100);
          pb32(PB_END_ADDR, 0x1FF);
          pb32(PB_CUR_ADDR, 0x100);
          pb(PB_GAIN, 0x0800);
          pb(PB_MIXER_CONTROL, 0x0003);
          pb(PB_VOL_ENV, 0x7FFF);
          pb32(PB_RATIO, 0x10000);
        }
        continue;
      }

      pb(PB_RUNNING, 1);
      pb(PB_IS_STREAM, (v % 7 == 0) ? 1 : 0);

      // Vary src_type: polyphase(0), linear(1), nearest(2)
      const u16 src_type = (v % 11 == 0) ? 2 : (v & 1);
      pb(PB_SRC_TYPE, src_type);

      // Vary pitch across 0.5x, 1.0x (zero & non-zero frac), 1.14x, 2.25x, 4.0x, and 6.5x (>4x fallback)
      constexpr u32 kRatios[] = {0x10000, 0x123D7, 0x24000, 0x40000, 0x08000, 0x68000, 0x10000, 0x17ABC};
      const u32 ratio = kRatios[v % std::size(kRatios)];
      pb32(PB_RATIO, ratio);
      pb(PB_CUR_ADDR_FRAC, (v % 4 == 0) ? 0 : static_cast<u16>((v * 0x2345) & 0xFFFF));
      for (int i = 0; i < 4; ++i) pb(PB_LAST_SAMPLES + i, static_cast<u16>(static_cast<s16>(test_rng(rng))));

      // Vary bus routing: 2-bus, 6-bus+ramps, all 9 buses with negative/wrapping ramps and vol > 0x8000
      if (v % 3 == 0) {
        pb(PB_MIXER_CONTROL, 0x0003);  // Main L+R no ramp
        pb(PB_MAIN_LEFT, static_cast<u16>(v == 0 ? 0xC000 : 0x5000));
        pb(PB_MAIN_RIGHT, static_cast<u16>(v == 3 ? 0x0000 : 0x4000));
      } else {
        pb(PB_MIXER_CONTROL, 0x3FFF);  // All 9 buses + all ramps
        for (u32 w = PB_MAIN_LEFT; w <= PB_AUXA_SURROUND; w += 2) {
          pb(w, static_cast<u16>((test_rng(rng) & 0xBFFF)));
          pb(w + 1, static_cast<u16>(static_cast<s16>(static_cast<int>(test_rng(rng) % 512) - 256)));
        }
      }

      // Volume envelope: constant, ramping, zero, and -32768 saturation edge case
      if (v == 5) {
        pb(PB_VOL_ENV, static_cast<u16>(-32768));
        pb(PB_VOL_ENV + 1, 0);
      } else if (v == 6) {
        pb(PB_VOL_ENV, 0x7FF0);
        pb(PB_VOL_ENV + 1, 8);  // wraps s16 mid-frame!
      } else if (v == 7) {
        pb(PB_VOL_ENV, 0);
        pb(PB_VOL_ENV + 1, 0);
      } else {
        pb(PB_VOL_ENV, 0x6000);
        pb(PB_VOL_ENV + 1, (v & 1) ? 5 : 0);
      }

      // LPF on/off (including 4 consecutive LPF-on ADPCM voices to exercise 4-wide LPF!)
      if ((v >= 0 && v < 8) || (v % 5 == 0)) {
        pb(PB_LPF_ON, 1);
        pb(PB_LPF_YN1, static_cast<u16>(static_cast<s16>(v * 123)));
        pb(PB_LPF_A0, 0x2400);
        pb(PB_LPF_B0, 0x5C00);
      }

      // Assign voice formats:
      // 0..31: ADPCM (including tiny 16-sample loops, one-shot mid-frame stops, (end&0xF)==0/1 quirks, high coefs)
      // 32..47: PCM16 (standard gain, non-standard gain, ARAM wraparound, non-zero coefs fallback, one-shot stop)
      // 48..63: PCM8 (standard 0x19 gain 0x0100, custom gain 0x09, ARAM wraparound, one-shot stop)
      if (v < 32) {
        pb(PB_FORMAT, 0x00);
        const bool looping = (v % 6 != 5);
        pb(PB_LOOPING, looping ? 1 : 0);
        const u32 base_frame = static_cast<u32>(v) * 256;
        const u32 start_nib = base_frame * 16 + 2;
        u32 end_nib = (base_frame + 120) * 16 + 15;
        if (v >= 0 && v < 4) {
          // Rapid tiny 16-sample ADPCM loop (4 consecutive -> tests 4-wide ADPCM batch + tiny loop!)
          end_nib = base_frame * 16 + 16 + 3;
        } else if (v == 10) {
          end_nib = (base_frame + 4) * 16 + 0;  // hardware quirk: (end & 0xF) == 0
        } else if (v == 11) {
          end_nib = (base_frame + 4) * 16 + 1;  // hardware quirk: (end & 0xF) == 1
        } else if (!looping) {
          end_nib = base_frame * 16 + 16 * 3 + 7;  // stops mid-frame
        }
        pb32(PB_LOOP_ADDR, start_nib);
        pb32(PB_END_ADDR, end_nib);
        pb32(PB_CUR_ADDR, (v % 5 == 1) ? (start_nib + 5) : start_nib);  // also test mid-frame start alignment!
        for (int c = 0; c < 8; ++c) {
          const s16 c1 = (v == 12) ? static_cast<s16>(24000) : static_cast<s16>(static_cast<int>(test_rng(rng) % 2600) - 500);
          const s16 c2 = (v == 12) ? static_cast<s16>(-20000) : static_cast<s16>(static_cast<int>(test_rng(rng) % 1800) - 1100);
          pb(PB_ADPCM_COEFS + c * 2, static_cast<u16>(c1));
          pb(PB_ADPCM_COEFS + c * 2 + 1, static_cast<u16>(c2));
        }
        const u8 hdr = rig.dsp->aram()[(start_nib & ~15u) >> 1];
        pb(PB_PRED_SCALE, hdr);
        pb(PB_LOOP_PRED_SCALE, hdr);
        pb(PB_YN1, static_cast<u16>(static_cast<s16>(v * 17)));
        pb(PB_YN2, static_cast<u16>(static_cast<s16>(-v * 13)));
        pb(PB_LOOP_YN1, static_cast<u16>(static_cast<s16>(v * 5)));
        pb(PB_LOOP_YN2, static_cast<u16>(static_cast<s16>(-v * 3)));
      } else if (v < 48) {
        const bool custom_gain = (v == 34 || v == 35);
        const bool wrap_aram = (v == 36);
        const bool nonzero_coefs = (v == 37);
        const bool looping = (v != 38 && v != 39);
        pb(PB_FORMAT, custom_gain ? 0x2A : 0x0A);  // 16-bit PCM (shift 16 vs shift 11)
        pb(PB_LOOPING, looping ? 1 : 0);
        const u32 aram_samples = rig.dsp->aram_size() / 2;
        const u32 start = wrap_aram ? (aram_samples - 48) : (0x1000 + static_cast<u32>(v - 32) * 512);
        const u32 end = wrap_aram ? (aram_samples + 200) : (looping ? (start + 300) : (start + 45));
        pb32(PB_LOOP_ADDR, start);
        pb32(PB_END_ADDR, end);
        pb32(PB_CUR_ADDR, start);
        pb(PB_GAIN, custom_gain ? 0x4000 : 0x0800);
        pb(PB_PRED_SCALE, nonzero_coefs ? 0x20 : 0x00);
        pb(PB_LOOP_PRED_SCALE, nonzero_coefs ? 0x20 : 0x00);
        if (nonzero_coefs) {
          pb(PB_ADPCM_COEFS + 4, 500);
          pb(PB_ADPCM_COEFS + 5, static_cast<u16>(-200));
        }
      } else {
        const bool custom_gain = (v == 50);
        const bool wrap_aram = (v == 51);
        const bool looping = (v != 52);
        pb(PB_FORMAT, custom_gain ? 0x09 : 0x19);  // 8-bit PCM
        pb(PB_LOOPING, looping ? 1 : 0);
        const u32 aram_bytes = rig.dsp->aram_size();
        const u32 start = wrap_aram ? (aram_bytes - 48) : (0x2000 + static_cast<u32>(v - 48) * 512);
        const u32 end = wrap_aram ? (aram_bytes + 200) : (looping ? (start + 300) : (start + 50));
        pb32(PB_LOOP_ADDR, start);
        pb32(PB_END_ADDR, end);
        pb32(PB_CUR_ADDR, start);
        pb(PB_GAIN, custom_gain ? 0x4000 : 0x0100);
      }
    }
  };

  // Standard AX ucode (with LPF) across 6 consecutive 5 ms frames
  compare_ax_against_reference(0x3AD3B7ACu, 6, populate);
  // Older AX ucode (0x4E8A8B21, no LPF, legacy mixer_control bits)
  compare_ax_against_reference(0x4E8A8B21u, 4, populate);
}

TEST_CASE("DSP: ARAM DMA bulk transfers, 16 MiB wraparound, and MEM1 boundary clamping") {
  Rig rig;
  const u32 aram_size = rig.dsp->aram_size();
  const u32 mem1_size = rig.hw->mem1_size();

  auto do_dma = [&](u32 mm, u32 ar, u32 len, bool to_mram) {
    rig.dsp->write(0x20, static_cast<u16>(mm >> 16), 2);
    rig.dsp->write(0x22, static_cast<u16>(mm), 2);
    rig.dsp->write(0x24, static_cast<u16>(ar >> 16), 2);
    rig.dsp->write(0x26, static_cast<u16>(ar), 2);
    const u32 cnt = (to_mram ? 0x80000000u : 0u) | len;
    rig.dsp->write(0x28, static_cast<u16>(cnt >> 16), 2);
    rig.dsp->write(0x2A, static_cast<u16>(cnt), 2);
  };

  // Fill 256 KiB of MEM1 with deterministic pattern and transfer across 16 MiB ARAM wrap boundary.
  constexpr u32 kLen = 256 * 1024;
  constexpr u32 kSrcMm = 0x00100000;
  constexpr u32 kDstMm = 0x00200000;
  const u32 kWrapAr = aram_size - 64 * 1024;  // 64 KiB before end, wraps 192 KiB into start of ARAM
  u8* src = rig.hw->ram(kSrcMm, kLen);
  u8* dst = rig.hw->ram(kDstMm, kLen);
  for (u32 i = 0; i < kLen; ++i) src[i] = static_cast<u8>((i * 131 + 17) & 0xFF);
  std::memset(dst, 0, kLen);

  // MRAM -> ARAM wrapping
  do_dma(kSrcMm, kWrapAr, kLen, false);
  REQUIRE(std::memcmp(rig.dsp->aram() + kWrapAr, src, 64 * 1024) == 0);
  REQUIRE(std::memcmp(rig.dsp->aram(), src + 64 * 1024, 192 * 1024) == 0);
  CHECK(((u32{static_cast<u16>(rig.dsp->read(0x20, 2))} << 16) | static_cast<u16>(rig.dsp->read(0x22, 2))) ==
        kSrcMm + kLen);
  CHECK(((u32{static_cast<u16>(rig.dsp->read(0x24, 2))} << 16) | static_cast<u16>(rig.dsp->read(0x26, 2))) ==
        kWrapAr + kLen);

  // ARAM -> MRAM wrapping back
  do_dma(kDstMm, kWrapAr, kLen, true);
  REQUIRE(std::memcmp(dst, src, kLen) == 0);

  // Partial MEM1-boundary DMA: starts 4 KiB before end of MEM1, requests 8 KiB.
  const u32 tail_mm = mem1_size - 4096;
  u8* tail_ram = rig.hw->ram(tail_mm, 4096);
  for (u32 i = 0; i < 4096; ++i) tail_ram[i] = static_cast<u8>(0xA5 ^ (i & 0xFF));
  std::memset(rig.dsp->aram() + 0x50000, 0xCC, 8192);
  do_dma(tail_mm, 0x50000, 8192, false);
  REQUIRE(std::memcmp(rig.dsp->aram() + 0x50000, tail_ram, 4096) == 0);
  // Bytes past MEM1 must remain untouched in ARAM.
  for (u32 i = 4096; i < 8192; ++i) REQUIRE(rig.dsp->aram()[0x50000 + i] == 0xCC);
  CHECK(((u32{static_cast<u16>(rig.dsp->read(0x20, 2))} << 16) | static_cast<u16>(rig.dsp->read(0x22, 2))) ==
        tail_mm + 8192);
}

TEST_CASE("DSP: audio DMA caches AiDevice rate and byte-swaps R/L to interleaved L/R") {
  Rig rig;
  // Map AiDevice AFTER DspDevice (matching Machine::boot order) to verify lazy caching.
  auto ai_dev = std::make_unique<hw::AiDevice>(*rig.hw);
  hw::AiDevice* ai = ai_dev.get();
  rig.hw->map(0x6C00, 0x0400, std::move(ai_dev));

  constexpr u32 kAudioAddr = 0x00030000;
  constexpr u32 kBlocks = 20;  // 160 stereo frames
  constexpr u32 kFrames = kBlocks * 8;
  u8* ram = rig.hw->ram(kAudioAddr, kFrames * 4);
  const s16 expected_edge[4][2] = {{-32768, 32767}, {32767, -32768}, {-1, 0}, {0x1234, static_cast<s16>(0xABCD)}};
  for (u32 i = 0; i < kFrames; ++i) {
    const s16 left = (i < 4) ? expected_edge[i][0] : static_cast<s16>(i * 197 - 15000);
    const s16 right = (i < 4) ? expected_edge[i][1] : static_cast<s16>(15000 - i * 173);
    // RAM layout: big-endian right channel first, then left channel.
    ppc::store_be<u16>(ram + i * 4 + 0, static_cast<u16>(right));
    ppc::store_be<u16>(ram + i * 4 + 2, static_cast<u16>(left));
  }

  std::vector<s16> captured;
  u32 captured_rate = 0;
  rig.dsp->set_audio_sink([&](const s16* samples, u32 frames, u32 rate) {
    captured.assign(samples, samples + frames * 2);
    captured_rate = rate;
  });

  // GameCube AI rates are 108 MHz / divisor: bit 6 = 1 -> 32028 Hz, bit 6 = 0 -> 48043 Hz.
  ai->write(0x00, 0x40, 4);  // 32028 Hz
  rig.dsp->write(0x30, static_cast<u16>(kAudioAddr >> 16), 2);
  rig.dsp->write(0x32, static_cast<u16>(kAudioAddr), 2);
  rig.dsp->write(0x36, static_cast<u16>(0x8000 | kBlocks), 2);
  REQUIRE(captured_rate == ai->dma_sample_rate());
  REQUIRE(captured_rate == 32028);
  REQUIRE(captured.size() == kFrames * 2);
  for (u32 i = 0; i < kFrames; ++i) {
    const s16 left = (i < 4) ? expected_edge[i][0] : static_cast<s16>(i * 197 - 15000);
    const s16 right = (i < 4) ? expected_edge[i][1] : static_cast<s16>(15000 - i * 173);
    REQUIRE(captured[i * 2 + 0] == left);
    REQUIRE(captured[i * 2 + 1] == right);
  }

  // Switch AI rate to 48042 Hz (108 MHz / 2248) and verify cached AiDevice* picks up the live rate change.
  ai->write(0x00, 0x00, 4);  // 48042 Hz
  rig.dsp->write(0x36, 0x0000, 2);
  rig.dsp->write(0x36, static_cast<u16>(0x8000 | kBlocks), 2);
  CHECK(captured_rate == ai->dma_sample_rate());
  CHECK(captured_rate == 48042);

  // Out-of-RAM source address outputs silence.
  rig.dsp->write(0x30, 0x03FF, 2);
  rig.dsp->write(0x32, 0xFFE0, 2);
  rig.dsp->write(0x36, 0x0000, 2);
  rig.dsp->write(0x36, static_cast<u16>(0x8000 | kBlocks), 2);
  REQUIRE(captured.size() == kFrames * 2);
  for (s16 s : captured) REQUIRE(s == 0);
}
