// SPDX-License-Identifier: GPL-3.0-or-later

#include "camera/jpeg.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>

#if defined(__ARM_NEON) && (defined(__aarch64__) || defined(_M_ARM64))
#include <arm_neon.h>
#define OPENGP_JPEG_NEON 1
#elif defined(__SSE2__) || defined(_M_X64)
#include <xmmintrin.h>
#include <emmintrin.h>
#define OPENGP_JPEG_SSE2 1
#endif

namespace camera {

namespace {

// Natural (row-major) position of each coefficient in zigzag order.
constexpr std::array<u8, 64> kZigzag = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
    41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
    30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

// The example quantization tables of ITU T.81 annex K (natural order).
constexpr std::array<u8, 64> kLumaQuant = {
    16, 11, 10, 16, 24,  40,  51,  61,  12, 12, 14, 19, 26,  58,  60,  55,  14, 13, 16, 24, 40,  57,
    69, 56, 14, 17, 22,  29,  51,  87,  80, 62, 18, 22, 37,  56,  68,  109, 103, 77, 24, 35, 55, 64,
    81, 104, 113, 92, 49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99};
constexpr std::array<u8, 64> kChromaQuant = {
    17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99,
    99, 99, 47, 66, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99};

// The standard Huffman tables of annex K.3: code counts by length (1-16), then
// the symbols.
struct HuffmanSpec {
  std::array<u8, 16> counts;
  std::vector<u8> symbols;
};

const HuffmanSpec kDcLuma = {{0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0}, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11}};
const HuffmanSpec kDcChroma = {{0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0}, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11}};
const HuffmanSpec kAcLuma = {
    {0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7D},
    {0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71,
     0x14, 0x32, 0x81, 0x91, 0xA1, 0x08, 0x23, 0x42, 0xB1, 0xC1, 0x15, 0x52, 0xD1, 0xF0, 0x24, 0x33, 0x62, 0x72,
     0x82, 0x09, 0x0A, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2A, 0x34, 0x35, 0x36, 0x37,
     0x38, 0x39, 0x3A, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4A, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59,
     0x5A, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6A, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x83,
     0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9A, 0xA2, 0xA3,
     0xA4, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xC2, 0xC3,
     0xC4, 0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xD7, 0xD8, 0xD9, 0xDA, 0xE1, 0xE2,
     0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8, 0xF9, 0xFA}};
const HuffmanSpec kAcChroma = {
    {0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77},
    {0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22,
     0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xA1, 0xB1, 0xC1, 0x09, 0x23, 0x33, 0x52, 0xF0, 0x15, 0x62, 0x72, 0xD1,
     0x0A, 0x16, 0x24, 0x34, 0xE1, 0x25, 0xF1, 0x17, 0x18, 0x19, 0x1A, 0x26, 0x27, 0x28, 0x29, 0x2A, 0x35, 0x36,
     0x37, 0x38, 0x39, 0x3A, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4A, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58,
     0x59, 0x5A, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6A, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A,
     0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9A,
     0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA,
     0xC2, 0xC3, 0xC4, 0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xD7, 0xD8, 0xD9, 0xDA,
     0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8, 0xF9, 0xFA}};

// Code and length of each symbol (canonical Huffman codes).
struct HuffmanCodes {
  std::array<u16, 256> code{};
  std::array<u8, 256> length{};
  explicit HuffmanCodes(const HuffmanSpec& spec) {
    u16 c = 0;
    std::size_t k = 0;
    for (int len = 1; len <= 16; ++len, c <<= 1) {
      for (int i = 0; i < spec.counts[len - 1]; ++i, ++c, ++k) {
        code[spec.symbols[k]] = c;
        length[spec.symbols[k]] = static_cast<u8>(len);
      }
    }
  }
};

class Writer {
 public:
  std::vector<u8> out;

  void byte(u8 b) {
    if (buf_len_ == sizeof(buf_)) flush_buf();
    buf_[buf_len_++] = b;
  }
  void word(u16 w) {
    if (buf_len_ + 2 > sizeof(buf_)) flush_buf();
    buf_[buf_len_++] = static_cast<u8>(w >> 8);
    buf_[buf_len_++] = static_cast<u8>(w);
  }
  void marker(u8 m) {
    if (buf_len_ + 2 > sizeof(buf_)) flush_buf();
    buf_[buf_len_++] = 0xFF;
    buf_[buf_len_++] = m;
  }

  // Entropy-coded data: most significant bit first, 0xFF followed by 0x00.
  // `count` is in [0, 32] and `value` has no bits set above `count`.
  void bits(u32 value, int count) {
    acc_ = (acc_ << count) | value;
    filled_ += count;
    if (filled_ >= 32) drain32();
  }
  void pad() {
    while (filled_ >= 8) {
      filled_ -= 8;
      emit_stuffed(static_cast<u8>(acc_ >> filled_));
    }
    if (filled_ > 0) {
      const int rem = 8 - filled_;
      const u8 b = static_cast<u8>((acc_ << rem) | ((1u << rem) - 1u));
      emit_stuffed(b);
      filled_ = 0;
    }
    acc_ = 0;
  }
  void finish() { flush_buf(); }

 private:
  void flush_buf() {
    if (buf_len_) {
      out.insert(out.end(), buf_, buf_ + buf_len_);
      buf_len_ = 0;
    }
  }
  void emit_stuffed(u8 b) {
    if (buf_len_ + 2 > sizeof(buf_)) flush_buf();
    buf_[buf_len_++] = b;
    if (b == 0xFF) buf_[buf_len_++] = 0x00;
  }
  void drain32() {
    if (buf_len_ + 8 > sizeof(buf_)) flush_buf();
    filled_ -= 32;
    const u32 w = static_cast<u32>(acc_ >> filled_);
    // Mycroft SWAR check: true iff any of the 4 bytes equals 0xFF.
    const u32 inv = ~w;
    if (((inv - 0x01010101u) & ~inv & 0x80808080u) == 0) {
      buf_[buf_len_ + 0] = static_cast<u8>(w >> 24);
      buf_[buf_len_ + 1] = static_cast<u8>(w >> 16);
      buf_[buf_len_ + 2] = static_cast<u8>(w >> 8);
      buf_[buf_len_ + 3] = static_cast<u8>(w);
      buf_len_ += 4;
      return;
    }
    for (int shift = 24; shift >= 0; shift -= 8) {
      const u8 b = static_cast<u8>(w >> shift);
      buf_[buf_len_++] = b;
      if (b == 0xFF) buf_[buf_len_++] = 0x00;
    }
  }

  u64 acc_ = 0;
  int filled_ = 0;
  u8 buf_[4096];
  std::size_t buf_len_ = 0;
};

std::array<u8, 64> scaled_quant(const std::array<u8, 64>& base, int quality) {
  quality = std::clamp(quality, 1, 100);
  const int scale = quality < 50 ? 5000 / quality : 200 - quality * 2;
  std::array<u8, 64> q;
  for (int i = 0; i < 64; ++i) q[i] = static_cast<u8>(std::clamp((base[i] * scale + 50) / 100, 1, 255));
  return q;
}

void write_quant(Writer& w, u8 id, const std::array<u8, 64>& q) {
  w.marker(0xDB);
  w.word(2 + 1 + 64);
  w.byte(id);
  for (int k = 0; k < 64; ++k) w.byte(q[kZigzag[k]]);
}

void write_huffman(Writer& w, u8 class_id, const HuffmanSpec& spec) {
  w.marker(0xC4);
  w.word(static_cast<u16>(2 + 1 + 16 + spec.symbols.size()));
  w.byte(class_id);
  for (u8 c : spec.counts) w.byte(c);
  for (u8 s : spec.symbols) w.byte(s);
}

// Separable 8x8 forward DCT via Arai-Agui-Nakajima (AAN) butterfly +
// quantization with folded post-scale reciprocals.
#ifdef OPENGP_JPEG_NEON
inline void aan_1d_neon(float32x4_t& d0, float32x4_t& d1, float32x4_t& d2, float32x4_t& d3,
                        float32x4_t& d4, float32x4_t& d5, float32x4_t& d6, float32x4_t& d7) {
  const float32x4_t c4 = vdupq_n_f32(0.707106781f);
  const float32x4_t c6 = vdupq_n_f32(0.382683433f);
  const float32x4_t c2mc6 = vdupq_n_f32(0.541196100f);
  const float32x4_t c2pc6 = vdupq_n_f32(1.306562965f);

  const float32x4_t t0 = vaddq_f32(d0, d7), t7 = vsubq_f32(d0, d7);
  const float32x4_t t1 = vaddq_f32(d1, d6), t6 = vsubq_f32(d1, d6);
  const float32x4_t t2 = vaddq_f32(d2, d5), t5 = vsubq_f32(d2, d5);
  const float32x4_t t3 = vaddq_f32(d3, d4), t4 = vsubq_f32(d3, d4);

  const float32x4_t t10 = vaddq_f32(t0, t3), t13 = vsubq_f32(t0, t3);
  const float32x4_t t11 = vaddq_f32(t1, t2), t12 = vsubq_f32(t1, t2);
  d0 = vaddq_f32(t10, t11);
  d4 = vsubq_f32(t10, t11);
  const float32x4_t z1 = vmulq_f32(vaddq_f32(t12, t13), c4);
  d2 = vaddq_f32(t13, z1);
  d6 = vsubq_f32(t13, z1);

  const float32x4_t o10 = vaddq_f32(t4, t5), o11 = vaddq_f32(t5, t6), o12 = vaddq_f32(t6, t7);
  const float32x4_t z5 = vmulq_f32(vsubq_f32(o10, o12), c6);
  const float32x4_t z2 = vaddq_f32(vmulq_f32(c2mc6, o10), z5);
  const float32x4_t z4 = vaddq_f32(vmulq_f32(c2pc6, o12), z5);
  const float32x4_t z3 = vmulq_f32(o11, c4);
  const float32x4_t z11 = vaddq_f32(t7, z3), z13 = vsubq_f32(t7, z3);
  d5 = vaddq_f32(z13, z2);
  d3 = vsubq_f32(z13, z2);
  d1 = vaddq_f32(z11, z4);
  d7 = vsubq_f32(z11, z4);
}

inline void transpose_4x4_neon(float32x4_t& r0, float32x4_t& r1, float32x4_t& r2, float32x4_t& r3) {
  const float32x4x2_t t01 = vtrnq_f32(r0, r1);
  const float32x4x2_t t23 = vtrnq_f32(r2, r3);
  r0 = vcombine_f32(vget_low_f32(t01.val[0]), vget_low_f32(t23.val[0]));
  r1 = vcombine_f32(vget_low_f32(t01.val[1]), vget_low_f32(t23.val[1]));
  r2 = vcombine_f32(vget_high_f32(t01.val[0]), vget_high_f32(t23.val[0]));
  r3 = vcombine_f32(vget_high_f32(t01.val[1]), vget_high_f32(t23.val[1]));
}

void aan_fdct_quant_8x8(const float* d, const float* inv_q, int* q) {
  float32x4_t l0 = vld1q_f32(d + 0), r0 = vld1q_f32(d + 4);
  float32x4_t l1 = vld1q_f32(d + 8), r1 = vld1q_f32(d + 12);
  float32x4_t l2 = vld1q_f32(d + 16), r2 = vld1q_f32(d + 20);
  float32x4_t l3 = vld1q_f32(d + 24), r3 = vld1q_f32(d + 28);
  float32x4_t l4 = vld1q_f32(d + 32), r4 = vld1q_f32(d + 36);
  float32x4_t l5 = vld1q_f32(d + 40), r5 = vld1q_f32(d + 44);
  float32x4_t l6 = vld1q_f32(d + 48), r6 = vld1q_f32(d + 52);
  float32x4_t l7 = vld1q_f32(d + 56), r7 = vld1q_f32(d + 60);

  aan_1d_neon(l0, l1, l2, l3, l4, l5, l6, l7);
  aan_1d_neon(r0, r1, r2, r3, r4, r5, r6, r7);

  transpose_4x4_neon(l0, l1, l2, l3);
  transpose_4x4_neon(l4, l5, l6, l7);
  transpose_4x4_neon(r0, r1, r2, r3);
  transpose_4x4_neon(r4, r5, r6, r7);

  aan_1d_neon(l0, l1, l2, l3, r0, r1, r2, r3);
  aan_1d_neon(l4, l5, l6, l7, r4, r5, r6, r7);

  transpose_4x4_neon(l0, l1, l2, l3);
  transpose_4x4_neon(l4, l5, l6, l7);
  transpose_4x4_neon(r0, r1, r2, r3);
  transpose_4x4_neon(r4, r5, r6, r7);

  auto store = [&](float32x4_t v, int off) {
    vst1q_s32(q + off, vcvtaq_s32_f32(vmulq_f32(v, vld1q_f32(inv_q + off))));
  };
  store(l0, 0);  store(r0, 4);
  store(l1, 8);  store(r1, 12);
  store(l2, 16); store(r2, 20);
  store(l3, 24); store(r3, 28);
  store(l4, 32); store(r4, 36);
  store(l5, 40); store(r5, 44);
  store(l6, 48); store(r6, 52);
  store(l7, 56); store(r7, 60);
}
#elif defined(OPENGP_JPEG_SSE2)
inline void aan_1d_sse2(__m128& d0, __m128& d1, __m128& d2, __m128& d3,
                        __m128& d4, __m128& d5, __m128& d6, __m128& d7) {
  const __m128 c4 = _mm_set1_ps(0.707106781f);
  const __m128 c6 = _mm_set1_ps(0.382683433f);
  const __m128 c2mc6 = _mm_set1_ps(0.541196100f);
  const __m128 c2pc6 = _mm_set1_ps(1.306562965f);

  const __m128 t0 = _mm_add_ps(d0, d7), t7 = _mm_sub_ps(d0, d7);
  const __m128 t1 = _mm_add_ps(d1, d6), t6 = _mm_sub_ps(d1, d6);
  const __m128 t2 = _mm_add_ps(d2, d5), t5 = _mm_sub_ps(d2, d5);
  const __m128 t3 = _mm_add_ps(d3, d4), t4 = _mm_sub_ps(d3, d4);

  const __m128 t10 = _mm_add_ps(t0, t3), t13 = _mm_sub_ps(t0, t3);
  const __m128 t11 = _mm_add_ps(t1, t2), t12 = _mm_sub_ps(t1, t2);
  d0 = _mm_add_ps(t10, t11);
  d4 = _mm_sub_ps(t10, t11);
  const __m128 z1 = _mm_mul_ps(_mm_add_ps(t12, t13), c4);
  d2 = _mm_add_ps(t13, z1);
  d6 = _mm_sub_ps(t13, z1);

  const __m128 o10 = _mm_add_ps(t4, t5), o11 = _mm_add_ps(t5, t6), o12 = _mm_add_ps(t6, t7);
  const __m128 z5 = _mm_mul_ps(_mm_sub_ps(o10, o12), c6);
  const __m128 z2 = _mm_add_ps(_mm_mul_ps(c2mc6, o10), z5);
  const __m128 z4 = _mm_add_ps(_mm_mul_ps(c2pc6, o12), z5);
  const __m128 z3 = _mm_mul_ps(o11, c4);
  const __m128 z11 = _mm_add_ps(t7, z3), z13 = _mm_sub_ps(t7, z3);
  d5 = _mm_add_ps(z13, z2);
  d3 = _mm_sub_ps(z13, z2);
  d1 = _mm_add_ps(z11, z4);
  d7 = _mm_sub_ps(z11, z4);
}

void aan_fdct_quant_8x8(const float* d, const float* inv_q, int* q) {
  __m128 l0 = _mm_loadu_ps(d + 0), r0 = _mm_loadu_ps(d + 4);
  __m128 l1 = _mm_loadu_ps(d + 8), r1 = _mm_loadu_ps(d + 12);
  __m128 l2 = _mm_loadu_ps(d + 16), r2 = _mm_loadu_ps(d + 20);
  __m128 l3 = _mm_loadu_ps(d + 24), r3 = _mm_loadu_ps(d + 28);
  __m128 l4 = _mm_loadu_ps(d + 32), r4 = _mm_loadu_ps(d + 36);
  __m128 l5 = _mm_loadu_ps(d + 40), r5 = _mm_loadu_ps(d + 44);
  __m128 l6 = _mm_loadu_ps(d + 48), r6 = _mm_loadu_ps(d + 52);
  __m128 l7 = _mm_loadu_ps(d + 56), r7 = _mm_loadu_ps(d + 60);

  aan_1d_sse2(l0, l1, l2, l3, l4, l5, l6, l7);
  aan_1d_sse2(r0, r1, r2, r3, r4, r5, r6, r7);

  _MM_TRANSPOSE4_PS(l0, l1, l2, l3);
  _MM_TRANSPOSE4_PS(l4, l5, l6, l7);
  _MM_TRANSPOSE4_PS(r0, r1, r2, r3);
  _MM_TRANSPOSE4_PS(r4, r5, r6, r7);

  aan_1d_sse2(l0, l1, l2, l3, r0, r1, r2, r3);
  aan_1d_sse2(l4, l5, l6, l7, r4, r5, r6, r7);

  _MM_TRANSPOSE4_PS(l0, l1, l2, l3);
  _MM_TRANSPOSE4_PS(l4, l5, l6, l7);
  _MM_TRANSPOSE4_PS(r0, r1, r2, r3);
  _MM_TRANSPOSE4_PS(r4, r5, r6, r7);

  const __m128 sign_mask = _mm_set1_ps(-0.0f);
  const __m128 half = _mm_set1_ps(0.5f);
  auto store = [&](__m128 v, int off) {
    const __m128 scaled = _mm_mul_ps(v, _mm_loadu_ps(inv_q + off));
    const __m128 adj = _mm_or_ps(_mm_and_ps(scaled, sign_mask), half);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(q + off), _mm_cvttps_epi32(_mm_add_ps(scaled, adj)));
  };
  store(l0, 0);  store(r0, 4);
  store(l1, 8);  store(r1, 12);
  store(l2, 16); store(r2, 20);
  store(l3, 24); store(r3, 28);
  store(l4, 32); store(r4, 36);
  store(l5, 40); store(r5, 44);
  store(l6, 48); store(r6, 52);
  store(l7, 56); store(r7, 60);
}
#else
void aan_fdct_quant_8x8(const float* in, const float* inv_q, int* q) {
  constexpr float kC4 = 0.707106781f;
  constexpr float kC6 = 0.382683433f;
  constexpr float kC2mC6 = 0.541196100f;
  constexpr float kC2pC6 = 1.306562965f;
  std::array<float, 64> d;
  std::memcpy(d.data(), in, sizeof(d));

  for (int row = 0; row < 8; ++row) {
    float* r = d.data() + row * 8;
    const float t0 = r[0] + r[7], t7 = r[0] - r[7];
    const float t1 = r[1] + r[6], t6 = r[1] - r[6];
    const float t2 = r[2] + r[5], t5 = r[2] - r[5];
    const float t3 = r[3] + r[4], t4 = r[3] - r[4];
    const float t10 = t0 + t3, t13 = t0 - t3;
    const float t11 = t1 + t2, t12 = t1 - t2;
    r[0] = t10 + t11;
    r[4] = t10 - t11;
    const float z1 = (t12 + t13) * kC4;
    r[2] = t13 + z1;
    r[6] = t13 - z1;
    const float o10 = t4 + t5, o11 = t5 + t6, o12 = t6 + t7;
    const float z5 = (o10 - o12) * kC6;
    const float z2 = kC2mC6 * o10 + z5;
    const float z4 = kC2pC6 * o12 + z5;
    const float z3 = o11 * kC4;
    const float z11 = t7 + z3, z13 = t7 - z3;
    r[5] = z13 + z2;
    r[3] = z13 - z2;
    r[1] = z11 + z4;
    r[7] = z11 - z4;
  }
  for (int x = 0; x < 8; ++x) {
    const float t0 = d[0 * 8 + x] + d[7 * 8 + x], t7 = d[0 * 8 + x] - d[7 * 8 + x];
    const float t1 = d[1 * 8 + x] + d[6 * 8 + x], t6 = d[1 * 8 + x] - d[6 * 8 + x];
    const float t2 = d[2 * 8 + x] + d[5 * 8 + x], t5 = d[2 * 8 + x] - d[5 * 8 + x];
    const float t3 = d[3 * 8 + x] + d[4 * 8 + x], t4 = d[3 * 8 + x] - d[4 * 8 + x];
    const float t10 = t0 + t3, t13 = t0 - t3;
    const float t11 = t1 + t2, t12 = t1 - t2;
    d[0 * 8 + x] = t10 + t11;
    d[4 * 8 + x] = t10 - t11;
    const float z1 = (t12 + t13) * kC4;
    d[2 * 8 + x] = t13 + z1;
    d[6 * 8 + x] = t13 - z1;
    const float o10 = t4 + t5, o11 = t5 + t6, o12 = t6 + t7;
    const float z5 = (o10 - o12) * kC6;
    const float z2 = kC2mC6 * o10 + z5;
    const float z4 = kC2pC6 * o12 + z5;
    const float z3 = o11 * kC4;
    const float z11 = t7 + z3, z13 = t7 - z3;
    d[5 * 8 + x] = z13 + z2;
    d[3 * 8 + x] = z13 - z2;
    d[1 * 8 + x] = z11 + z4;
    d[7 * 8 + x] = z11 - z4;
  }
  for (int i = 0; i < 64; ++i) {
    const float v = d[i] * inv_q[i];
    q[i] = static_cast<int>(v >= 0.0f ? v + 0.5f : v - 0.5f);
  }
}
#endif

// Bits needed for |v|, and the bits that encode v in that many.
inline int category(int v) { return std::bit_width(static_cast<u32>(v < 0 ? -v : v)); }
inline u32 value_bits(int v, int n) { return static_cast<u32>(v < 0 ? v + (1 << n) - 1 : v); }

class BlockCoder {
 public:
  BlockCoder(Writer& w, const HuffmanCodes& dc, const HuffmanCodes& ac, const std::array<u8, 64>& quant)
      : w_(w), dc_(dc), ac_(ac) {
    constexpr double kPi = 3.14159265358979323846;
    std::array<double, 8> scale{};
    scale[0] = 0.5 / std::sqrt(2.0);
    for (int k = 1; k < 8; ++k) scale[k] = 0.25 / std::cos(k * kPi / 16.0);
    for (int v = 0; v < 8; ++v)
      for (int u = 0; u < 8; ++u)
        inv_quant_[v * 8 + u] = static_cast<float>(scale[u] * scale[v] / quant[v * 8 + u]);
  }

  // `block` holds the samples minus 128, row by row.
  void encode(const std::array<float, 64>& block) {
    std::array<int, 64> q;  // natural order
    aan_fdct_quant_8x8(block.data(), inv_quant_.data(), q.data());

    const int diff = q[0] - previous_dc_;
    previous_dc_ = q[0];
    int n = category(diff);
    emit_pair(dc_, static_cast<u8>(n), diff, n);

    int run = 0;
    for (int k = 1; k < 64; ++k) {
      const int v = q[kZigzag[k]];
      if (v == 0) {
        ++run;
        continue;
      }
      for (; run > 15; run -= 16) symbol(ac_, 0xF0);  // sixteen zeros
      n = category(v);
      emit_pair(ac_, static_cast<u8>((run << 4) | n), v, n);
      run = 0;
    }
    if (run) symbol(ac_, 0x00);  // end of block
  }

 private:
  void symbol(const HuffmanCodes& h, u8 s) { w_.bits(h.code[s], h.length[s]); }
  void emit_pair(const HuffmanCodes& h, u8 s, int v, int n) {
    w_.bits((u32{h.code[s]} << n) | value_bits(v, n), h.length[s] + n);
  }

  Writer& w_;
  const HuffmanCodes& dc_;
  const HuffmanCodes& ac_;
  std::array<float, 64> inv_quant_{};
  int previous_dc_ = 0;
};

}  // namespace

std::vector<u8> encode_jpeg(const u8* rgb, int width, int height, int quality) {
  const auto luma_q = scaled_quant(kLumaQuant, quality);
  const auto chroma_q = scaled_quant(kChromaQuant, quality);
  static const HuffmanCodes dc_luma(kDcLuma), ac_luma(kAcLuma), dc_chroma(kDcChroma), ac_chroma(kAcChroma);

  Writer w;
  w.out.reserve(static_cast<std::size_t>(width) * height / 2);
  w.marker(0xD8);  // SOI
  w.marker(0xE0);  // APP0: JFIF 1.01, no density, no thumbnail
  w.word(16);
  for (u8 b : {'J', 'F', 'I', 'F', '\0'}) w.byte(b);
  for (u8 b : {1, 1, 0, 0, 1, 0, 1, 0, 0}) w.byte(b);
  write_quant(w, 0, luma_q);
  write_quant(w, 1, chroma_q);
  w.marker(0xC0);  // SOF0: 8 bits, Y at 2x2 with table 0, Cb and Cr at 1x1 with table 1
  w.word(17);
  w.byte(8);
  w.word(static_cast<u16>(height));
  w.word(static_cast<u16>(width));
  w.byte(3);
  for (u8 b : {1, 0x22, 0, 2, 0x11, 1, 3, 0x11, 1}) w.byte(b);
  write_huffman(w, 0x00, kDcLuma);
  write_huffman(w, 0x10, kAcLuma);
  write_huffman(w, 0x01, kDcChroma);
  write_huffman(w, 0x11, kAcChroma);
  w.marker(0xDA);  // SOS: all three components
  w.word(12);
  w.byte(3);
  for (u8 b : {1, 0x00, 2, 0x11, 3, 0x11}) w.byte(b);
  for (u8 b : {0, 63, 0}) w.byte(b);

  BlockCoder y_coder(w, dc_luma, ac_luma, luma_q);
  BlockCoder cb_coder(w, dc_chroma, ac_chroma, chroma_q);
  BlockCoder cr_coder(w, dc_chroma, ac_chroma, chroma_q);

  // The picture as YCbCr (JFIF), edges repeated to whole 16x16 MCUs.
  // For 4:2:0 chroma, summing the 2x2 RGB quad first and converting once gives
  // the exact same average as converting 4 pixels then averaging, and the
  // +128 / -128 level shift cancels out.
  constexpr float kCbR = -0.168736f * 0.25f, kCbG = -0.331264f * 0.25f, kCbB = 0.5f * 0.25f;
  constexpr float kCrR = 0.5f * 0.25f, kCrG = -0.418688f * 0.25f, kCrB = -0.081312f * 0.25f;
  const std::size_t stride = static_cast<std::size_t>(width) * 3;
  std::array<float, 64> y_block, cb_block, cr_block;

  for (int my = 0; my < height; my += 16) {
    const bool full_y = my + 16 <= height;
    for (int mx = 0; mx < width; mx += 16) {
      if (full_y && mx + 16 <= width) {
#ifdef OPENGP_JPEG_NEON
        const float32x4_t v_yr = vdupq_n_f32(0.299f);
        const float32x4_t v_yg = vdupq_n_f32(0.587f);
        const float32x4_t v_yb = vdupq_n_f32(0.114f);
        const float32x4_t v_128 = vdupq_n_f32(-128.0f);
        const float32x4_t v_cbr = vdupq_n_f32(kCbR);
        const float32x4_t v_cbg = vdupq_n_f32(kCbG);
        const float32x4_t v_cbb = vdupq_n_f32(kCbB);
        const float32x4_t v_crr = vdupq_n_f32(kCrR);
        const float32x4_t v_crg = vdupq_n_f32(kCrG);
        const float32x4_t v_crb = vdupq_n_f32(kCrB);
        auto store_y8 = [&](const uint8x8x3_t& px, float* dst) {
          const uint16x8_t r16 = vmovl_u8(px.val[0]);
          const uint16x8_t g16 = vmovl_u8(px.val[1]);
          const uint16x8_t b16 = vmovl_u8(px.val[2]);
          const float32x4_t r0 = vcvtq_f32_u32(vmovl_u16(vget_low_u16(r16)));
          const float32x4_t g0 = vcvtq_f32_u32(vmovl_u16(vget_low_u16(g16)));
          const float32x4_t b0 = vcvtq_f32_u32(vmovl_u16(vget_low_u16(b16)));
          vst1q_f32(dst, vaddq_f32(vaddq_f32(vmulq_f32(v_yr, r0), vmulq_f32(v_yg, g0)),
                                   vaddq_f32(vmulq_f32(v_yb, b0), v_128)));
          const float32x4_t r1 = vcvtq_f32_u32(vmovl_u16(vget_high_u16(r16)));
          const float32x4_t g1 = vcvtq_f32_u32(vmovl_u16(vget_high_u16(g16)));
          const float32x4_t b1 = vcvtq_f32_u32(vmovl_u16(vget_high_u16(b16)));
          vst1q_f32(dst + 4, vaddq_f32(vaddq_f32(vmulq_f32(v_yr, r1), vmulq_f32(v_yg, g1)),
                                       vaddq_f32(vmulq_f32(v_yb, b1), v_128)));
        };
        for (int by = 0; by < 2; ++by) {
          for (int bx = 0; bx < 2; ++bx) {
            const u8* base = rgb + static_cast<std::size_t>(my + by * 8) * stride + static_cast<std::size_t>(mx + bx * 8) * 3;
            for (int y = 0; y < 8; y += 2) {
              const u8* r0 = base + static_cast<std::size_t>(y) * stride;
              const u8* r1 = r0 + stride;
              const uint8x8x3_t top = vld3_u8(r0);
              const uint8x8x3_t bot = vld3_u8(r1);
              store_y8(top, &y_block[y * 8]);
              store_y8(bot, &y_block[(y + 1) * 8]);
              const float32x4_t sr = vcvtq_f32_u32(vmovl_u16(vadd_u16(vpaddl_u8(top.val[0]), vpaddl_u8(bot.val[0]))));
              const float32x4_t sg = vcvtq_f32_u32(vmovl_u16(vadd_u16(vpaddl_u8(top.val[1]), vpaddl_u8(bot.val[1]))));
              const float32x4_t sb = vcvtq_f32_u32(vmovl_u16(vadd_u16(vpaddl_u8(top.val[2]), vpaddl_u8(bot.val[2]))));
              const int c_row = (by * 4 + (y >> 1)) * 8 + bx * 4;
              vst1q_f32(&cb_block[c_row], vaddq_f32(vaddq_f32(vmulq_f32(v_cbr, sr), vmulq_f32(v_cbg, sg)),
                                                    vmulq_f32(v_cbb, sb)));
              vst1q_f32(&cr_block[c_row], vaddq_f32(vaddq_f32(vmulq_f32(v_crr, sr), vmulq_f32(v_crg, sg)),
                                                    vmulq_f32(v_crb, sb)));
            }
            y_coder.encode(y_block);
          }
        }
#else
        for (int by = 0; by < 2; ++by) {
          for (int bx = 0; bx < 2; ++bx) {
            const u8* base = rgb + static_cast<std::size_t>(my + by * 8) * stride + static_cast<std::size_t>(mx + bx * 8) * 3;
            for (int y = 0; y < 8; y += 2) {
              const u8* r0 = base + static_cast<std::size_t>(y) * stride;
              const u8* r1 = r0 + stride;
              float* y0_dst = &y_block[y * 8];
              float* y1_dst = y0_dst + 8;
              const int c_row = (by * 4 + (y >> 1)) * 8 + bx * 4;
              for (int x = 0; x < 8; x += 2) {
                const u8* p00 = r0 + x * 3;
                const u8* p01 = p00 + 3;
                const u8* p10 = r1 + x * 3;
                const u8* p11 = p10 + 3;
                y0_dst[x] = 0.299f * p00[0] + 0.587f * p00[1] + 0.114f * p00[2] - 128.0f;
                y0_dst[x + 1] = 0.299f * p01[0] + 0.587f * p01[1] + 0.114f * p01[2] - 128.0f;
                y1_dst[x] = 0.299f * p10[0] + 0.587f * p10[1] + 0.114f * p10[2] - 128.0f;
                y1_dst[x + 1] = 0.299f * p11[0] + 0.587f * p11[1] + 0.114f * p11[2] - 128.0f;
                const float sr = static_cast<float>(int(p00[0]) + p01[0] + p10[0] + p11[0]);
                const float sg = static_cast<float>(int(p00[1]) + p01[1] + p10[1] + p11[1]);
                const float sb = static_cast<float>(int(p00[2]) + p01[2] + p10[2] + p11[2]);
                const int ci = c_row + (x >> 1);
                cb_block[ci] = kCbR * sr + kCbG * sg + kCbB * sb;
                cr_block[ci] = kCrR * sr + kCrG * sg + kCrB * sb;
              }
            }
            y_coder.encode(y_block);
          }
        }
#endif
      } else {
        for (int by = 0; by < 2; ++by) {
          for (int bx = 0; bx < 2; ++bx) {
            for (int y = 0; y < 8; y += 2) {
              const u8* r0 = rgb + static_cast<std::size_t>(std::min(my + by * 8 + y, height - 1)) * stride;
              const u8* r1 = rgb + static_cast<std::size_t>(std::min(my + by * 8 + y + 1, height - 1)) * stride;
              const int c_row = (by * 4 + (y >> 1)) * 8 + bx * 4;
              for (int x = 0; x < 8; x += 2) {
                const int x0 = std::min(mx + bx * 8 + x, width - 1) * 3;
                const int x1 = std::min(mx + bx * 8 + x + 1, width - 1) * 3;
                const u8* p00 = r0 + x0;
                const u8* p01 = r0 + x1;
                const u8* p10 = r1 + x0;
                const u8* p11 = r1 + x1;
                y_block[y * 8 + x] = 0.299f * p00[0] + 0.587f * p00[1] + 0.114f * p00[2] - 128.0f;
                y_block[y * 8 + x + 1] = 0.299f * p01[0] + 0.587f * p01[1] + 0.114f * p01[2] - 128.0f;
                y_block[(y + 1) * 8 + x] = 0.299f * p10[0] + 0.587f * p10[1] + 0.114f * p10[2] - 128.0f;
                y_block[(y + 1) * 8 + x + 1] = 0.299f * p11[0] + 0.587f * p11[1] + 0.114f * p11[2] - 128.0f;
                const float sr = static_cast<float>(int(p00[0]) + p01[0] + p10[0] + p11[0]);
                const float sg = static_cast<float>(int(p00[1]) + p01[1] + p10[1] + p11[1]);
                const float sb = static_cast<float>(int(p00[2]) + p01[2] + p10[2] + p11[2]);
                const int ci = c_row + (x >> 1);
                cb_block[ci] = kCbR * sr + kCbG * sg + kCbB * sb;
                cr_block[ci] = kCrR * sr + kCrG * sg + kCrB * sb;
              }
            }
            y_coder.encode(y_block);
          }
        }
      }
      cb_coder.encode(cb_block);
      cr_coder.encode(cr_block);
    }
  }
  w.pad();
  w.marker(0xD9);  // EOI
  w.finish();
  return std::move(w.out);
}

}  // namespace camera
