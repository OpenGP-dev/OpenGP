// SPDX-License-Identifier: GPL-3.0-or-later
//
// Based on Dolphin's VideoCommon (BPStructs.cpp, BPFunctions.cpp,
// RenderState.cpp, PixelShaderManager.cpp; Copyright Dolphin Emulator
// Project, GPL-2.0-or-later).

#include "gx/frontend.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#elif defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define GX_SIMD_NEON 1
#elif defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#define GX_SIMD_SSE2 1
#endif

#include "gx/texture.h"
#include "os/activity.h"

namespace gx {

namespace {

#if defined(_MSC_VER) && !defined(__clang__)
#define GX_LAMBDA_INLINE [[msvc::forceinline]]
#else
#define GX_LAMBDA_INLINE __attribute__((always_inline))
#endif

GX_INLINE u16 be16(const u8* p) {
  u16 v;
  std::memcpy(&v, p, 2);
  return __builtin_bswap16(v);
}
GX_INLINE u32 be32(const u8* p) {
  u32 v;
  std::memcpy(&v, p, 4);
  return __builtin_bswap32(v);
}

// 100% bit-exact IEEE-754 4-wide SIMD float wrapper (strictly separate mul/add,
// NO FMA contraction, IEEE-exact sqrt/div) for AArch64 NEON, x86-64 SSE2, and
// a portable scalar fallback.
#if defined(GX_SIMD_NEON)
struct Simd4m {
  uint32x4_t v;
};
struct Simd4f {
  float32x4_t v;
  GX_INLINE static Simd4f splat(float x) { return {vdupq_n_f32(x)}; }
  GX_INLINE static Simd4f load(const float* p) { return {vld1q_f32(p)}; }
  GX_INLINE void store(float* p) const { vst1q_f32(p, v); }
  GX_INLINE static Simd4f add(Simd4f a, Simd4f b) { return {vaddq_f32(a.v, b.v)}; }
  GX_INLINE static Simd4f sub(Simd4f a, Simd4f b) { return {vsubq_f32(a.v, b.v)}; }
  GX_INLINE static Simd4f mul(Simd4f a, Simd4f b) { return {vmulq_f32(a.v, b.v)}; }
  GX_INLINE static Simd4f div(Simd4f a, Simd4f b) { return {vdivq_f32(a.v, b.v)}; }
  GX_INLINE static Simd4f sqrt(Simd4f a) { return {vsqrtq_f32(a.v)}; }
  GX_INLINE static Simd4f neg(Simd4f a) { return {vnegq_f32(a.v)}; }
  template <int L>
  GX_INLINE static Simd4f dup_lane(Simd4f row) {
    return {vdupq_laneq_f32(row.v, L)};
  }
  template <int L>
  GX_INLINE static Simd4f mul_lane(Simd4f a, Simd4f row) {
    return {vmulq_laneq_f32(a.v, row.v, L)};
  }
  GX_INLINE static Simd4f make(float a, float b, float c, float d) {
    alignas(16) const float arr[4] = {a, b, c, d};
    return {vld1q_f32(arr)};
  }
  GX_INLINE static Simd4m cmpeq(Simd4f a, Simd4f b) { return {vceqq_f32(a.v, b.v)}; }
  GX_INLINE static Simd4m cmpneq(Simd4f a, Simd4f b) { return {vmvnq_u32(vceqq_f32(a.v, b.v))}; }
  GX_INLINE static Simd4m cmpgt(Simd4f a, Simd4f b) { return {vcgtq_f32(a.v, b.v)}; }
  GX_INLINE static Simd4m cmpge(Simd4f a, Simd4f b) { return {vcgeq_f32(a.v, b.v)}; }
  GX_INLINE static Simd4m cmplt(Simd4f a, Simd4f b) { return {vcltq_f32(a.v, b.v)}; }
  GX_INLINE static Simd4m cmple(Simd4f a, Simd4f b) { return {vcleq_f32(a.v, b.v)}; }
  GX_INLINE static Simd4m mask_and(Simd4m a, Simd4m b) { return {vandq_u32(a.v, b.v)}; }
  GX_INLINE static Simd4m mask_not(Simd4m a) { return {vmvnq_u32(a.v)}; }
  GX_INLINE static Simd4f select(Simd4m m, Simd4f t, Simd4f f) { return {vbslq_f32(m.v, t.v, f.v)}; }
  GX_INLINE static u32 movemask(Simd4m m) {
    static constexpr uint32_t kBits[4] = {1u, 2u, 4u, 8u};
    return vaddvq_u32(vandq_u32(m.v, vld1q_u32(kBits)));
  }
  GX_INLINE static void transpose4(Simd4f& r0, Simd4f& r1, Simd4f& r2, Simd4f& r3) {
    const float32x4_t t0 = vtrn1q_f32(r0.v, r1.v);
    const float32x4_t t1 = vtrn2q_f32(r0.v, r1.v);
    const float32x4_t t2 = vtrn1q_f32(r2.v, r3.v);
    const float32x4_t t3 = vtrn2q_f32(r2.v, r3.v);
    r0.v = vreinterpretq_f32_f64(vtrn1q_f64(vreinterpretq_f64_f32(t0), vreinterpretq_f64_f32(t2)));
    r1.v = vreinterpretq_f32_f64(vtrn1q_f64(vreinterpretq_f64_f32(t1), vreinterpretq_f64_f32(t3)));
    r2.v = vreinterpretq_f32_f64(vtrn2q_f64(vreinterpretq_f64_f32(t0), vreinterpretq_f64_f32(t2)));
    r3.v = vreinterpretq_f32_f64(vtrn2q_f64(vreinterpretq_f64_f32(t1), vreinterpretq_f64_f32(t3)));
  }
  GX_INLINE static void modulate_pack4(Simd4f lit_r, Simd4f lit_g, Simd4f lit_b, const u32 mat_rgba[4],
                                       const u32 alpha_hi[4], u32 out[4]) {
    const int32x4_t z = vdupq_n_s32(0), hi = vdupq_n_s32(255);
    const uint32x4_t ff = vdupq_n_u32(0xFFu);
    auto mod = [&](float32x4_t lit, uint32x4_t m) -> uint32x4_t {
      const int32x4_t l = vmaxq_s32(z, vminq_s32(hi, vcvtq_s32_f32(lit)));
      const uint32x4_t adj = vreinterpretq_u32_s32(vaddq_s32(l, vshrq_n_s32(l, 7)));
      return vshrq_n_u32(vmulq_u32(m, adj), 8);
    };
    const uint32x4_t matv = vld1q_u32(mat_rgba);
    const uint32x4_t r = mod(lit_r.v, vandq_u32(matv, ff));
    const uint32x4_t g = mod(lit_g.v, vandq_u32(vshrq_n_u32(matv, 8), ff));
    const uint32x4_t b = mod(lit_b.v, vandq_u32(vshrq_n_u32(matv, 16), ff));
    const uint32x4_t a = vld1q_u32(alpha_hi);
    const uint32x4_t packed = vorrq_u32(vorrq_u32(r, vshlq_n_u32(g, 8)), vorrq_u32(vshlq_n_u32(b, 16), a));
    vst1q_u32(out, packed);
  }
  GX_INLINE static void modulate_pack4_u32(Simd4f lit_r, Simd4f lit_g, Simd4f lit_b, u32 m0, u32 m1, u32 m2, u32 m3,
                                           u32 a0, u32 a1, u32 a2, u32 a3, u32 out[4]) {
    const uint32x4_t matv = vsetq_lane_u32(m3, vsetq_lane_u32(m2, vsetq_lane_u32(m1, vdupq_n_u32(m0), 1), 2), 3);
    const uint32x4_t a = vsetq_lane_u32(a3, vsetq_lane_u32(a2, vsetq_lane_u32(a1, vdupq_n_u32(a0), 1), 2), 3);
    const int32x4_t z = vdupq_n_s32(0), hi = vdupq_n_s32(255);
    const uint32x4_t ff = vdupq_n_u32(0xFFu);
    auto mod = [&](float32x4_t lit, uint32x4_t m) -> uint32x4_t {
      const int32x4_t l = vmaxq_s32(z, vminq_s32(hi, vcvtq_s32_f32(lit)));
      const uint32x4_t adj = vreinterpretq_u32_s32(vaddq_s32(l, vshrq_n_s32(l, 7)));
      return vshrq_n_u32(vmulq_u32(m, adj), 8);
    };
    const uint32x4_t r = mod(lit_r.v, vandq_u32(matv, ff));
    const uint32x4_t g = mod(lit_g.v, vandq_u32(vshrq_n_u32(matv, 8), ff));
    const uint32x4_t b = mod(lit_b.v, vandq_u32(vshrq_n_u32(matv, 16), ff));
    const uint32x4_t packed = vorrq_u32(vorrq_u32(r, vshlq_n_u32(g, 8)), vorrq_u32(vshlq_n_u32(b, 16), a));
    vst1q_u32(out, packed);
  }
  GX_INLINE static Simd4f load_be_s16_3(const u8* p, float scale) {
    const int32x4_t s = {static_cast<s16>(be16(p)), static_cast<s16>(be16(p + 2)), static_cast<s16>(be16(p + 4)), 0};
    return {vmulq_n_f32(vcvtq_f32_s32(s), scale)};
  }
  GX_INLINE static Simd4f load_be_f3(const u8* p) {
    u64 lo;
    u32 hi;
    std::memcpy(&lo, p, 8);
    std::memcpy(&hi, p + 8, 4);
    const uint8x16_t raw = vreinterpretq_u8_u64(vsetq_lane_u64(u64{hi}, vdupq_n_u64(lo), 1));
    return {vreinterpretq_f32_u8(vrev32q_u8(raw))};
  }
  GX_INLINE static void load_be_f2_4(u64 uv0, u64 uv1, u64 uv2, u64 uv3, Simd4f& u, Simd4f& v) {
    const uint8x16_t ab = vreinterpretq_u8_u64(vsetq_lane_u64(uv1, vdupq_n_u64(uv0), 1));
    const uint8x16_t cd = vreinterpretq_u8_u64(vsetq_lane_u64(uv3, vdupq_n_u64(uv2), 1));
    const float32x4_t fab = vreinterpretq_f32_u8(vrev32q_u8(ab));
    const float32x4_t fcd = vreinterpretq_f32_u8(vrev32q_u8(cd));
    u = {vuzp1q_f32(fab, fcd)};
    v = {vuzp2q_f32(fab, fcd)};
  }
  GX_INLINE static void strip_shuffle(Simd4f v0, Simd4f v2, Simd4f& a, Simd4f& b, Simd4f& c) {
    // Lane 0: (i+0, i+1, i+2), Lane 1: (i+1, i+3, i+2), Lane 2: (i+2, i+3, i+4), Lane 3: (i+3, i+5, i+4)
    a = v0;
    b = {vuzp2q_f32(v0.v, v2.v)};
    c = {vtrn1q_f32(v2.v, v2.v)};
  }
};
#elif defined(GX_SIMD_SSE2)
struct Simd4m {
  __m128 v;
};
struct Simd4f {
  __m128 v;
  GX_INLINE static Simd4f splat(float x) { return {_mm_set1_ps(x)}; }
  GX_INLINE static Simd4f load(const float* p) { return {_mm_loadu_ps(p)}; }
  GX_INLINE void store(float* p) const { _mm_storeu_ps(p, v); }
  GX_INLINE static Simd4f add(Simd4f a, Simd4f b) { return {_mm_add_ps(a.v, b.v)}; }
  GX_INLINE static Simd4f sub(Simd4f a, Simd4f b) { return {_mm_sub_ps(a.v, b.v)}; }
  GX_INLINE static Simd4f mul(Simd4f a, Simd4f b) { return {_mm_mul_ps(a.v, b.v)}; }
  GX_INLINE static Simd4f div(Simd4f a, Simd4f b) { return {_mm_div_ps(a.v, b.v)}; }
  GX_INLINE static Simd4f sqrt(Simd4f a) { return {_mm_sqrt_ps(a.v)}; }
  GX_INLINE static Simd4f neg(Simd4f a) { return {_mm_xor_ps(a.v, _mm_set1_ps(-0.0f))}; }
  template <int L>
  GX_INLINE static Simd4f dup_lane(Simd4f row) {
    return {_mm_shuffle_ps(row.v, row.v, _MM_SHUFFLE(L, L, L, L))};
  }
  template <int L>
  GX_INLINE static Simd4f mul_lane(Simd4f a, Simd4f row) {
    return mul(a, dup_lane<L>(row));
  }
  GX_INLINE static Simd4f make(float a, float b, float c, float d) { return {_mm_set_ps(d, c, b, a)}; }
  GX_INLINE static Simd4m cmpeq(Simd4f a, Simd4f b) { return {_mm_cmpeq_ps(a.v, b.v)}; }
  GX_INLINE static Simd4m cmpneq(Simd4f a, Simd4f b) { return {_mm_cmpneq_ps(a.v, b.v)}; }
  GX_INLINE static Simd4m cmpgt(Simd4f a, Simd4f b) { return {_mm_cmpgt_ps(a.v, b.v)}; }
  GX_INLINE static Simd4m cmpge(Simd4f a, Simd4f b) { return {_mm_cmpge_ps(a.v, b.v)}; }
  GX_INLINE static Simd4m cmplt(Simd4f a, Simd4f b) { return {_mm_cmplt_ps(a.v, b.v)}; }
  GX_INLINE static Simd4m cmple(Simd4f a, Simd4f b) { return {_mm_cmple_ps(a.v, b.v)}; }
  GX_INLINE static Simd4m mask_and(Simd4m a, Simd4m b) { return {_mm_and_ps(a.v, b.v)}; }
  GX_INLINE static Simd4m mask_not(Simd4m a) { return {_mm_xor_ps(a.v, _mm_castsi128_ps(_mm_set1_epi32(-1)))}; }
  GX_INLINE static Simd4f select(Simd4m m, Simd4f t, Simd4f f) {
    return {_mm_or_ps(_mm_and_ps(m.v, t.v), _mm_andnot_ps(m.v, f.v))};
  }
  GX_INLINE static u32 movemask(Simd4m m) { return static_cast<u32>(_mm_movemask_ps(m.v)); }
  GX_INLINE static void transpose4(Simd4f& r0, Simd4f& r1, Simd4f& r2, Simd4f& r3) {
    _MM_TRANSPOSE4_PS(r0.v, r1.v, r2.v, r3.v);
  }
  GX_INLINE static void modulate_pack4(Simd4f lit_r, Simd4f lit_g, Simd4f lit_b, const u32 mat_rgba[4],
                                       const u32 alpha_hi[4], u32 out[4]) {
    const __m128 c255f = _mm_set1_ps(255.0f);
    const __m128i neg1 = _mm_set1_epi32(-1), ff = _mm_set1_epi32(0xFF);
    auto mod = [&](__m128 lit, __m128i m) -> __m128i {
      // _mm_min_ps(255, lit): clamps >= 255 (and +Inf) to 255 while preserving NaN (2nd operand -> INT_MIN -> 0).
      __m128i l = _mm_cvttps_epi32(_mm_min_ps(c255f, lit));
      l = _mm_and_si128(l, _mm_cmpgt_epi32(l, neg1));
      const __m128i adj = _mm_add_epi32(l, _mm_srli_epi32(l, 7));
      return _mm_srli_epi32(_mm_mullo_epi16(m, adj), 8);
    };
    const __m128i matv = _mm_loadu_si128(reinterpret_cast<const __m128i*>(mat_rgba));
    const __m128i r = mod(lit_r.v, _mm_and_si128(matv, ff));
    const __m128i g = mod(lit_g.v, _mm_and_si128(_mm_srli_epi32(matv, 8), ff));
    const __m128i b = mod(lit_b.v, _mm_and_si128(_mm_srli_epi32(matv, 16), ff));
    const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(alpha_hi));
    const __m128i packed = _mm_or_si128(_mm_or_si128(r, _mm_slli_epi32(g, 8)), _mm_or_si128(_mm_slli_epi32(b, 16), a));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out), packed);
  }
  GX_INLINE static void modulate_pack4_u32(Simd4f lit_r, Simd4f lit_g, Simd4f lit_b, u32 m0, u32 m1, u32 m2, u32 m3,
                                           u32 a0, u32 a1, u32 a2, u32 a3, u32 out[4]) {
    const __m128 c255f = _mm_set1_ps(255.0f);
    const __m128i neg1 = _mm_set1_epi32(-1), ff = _mm_set1_epi32(0xFF);
    auto mod = [&](__m128 lit, __m128i m) -> __m128i {
      __m128i l = _mm_cvttps_epi32(_mm_min_ps(c255f, lit));
      l = _mm_and_si128(l, _mm_cmpgt_epi32(l, neg1));
      const __m128i adj = _mm_add_epi32(l, _mm_srli_epi32(l, 7));
      return _mm_srli_epi32(_mm_mullo_epi16(m, adj), 8);
    };
    const __m128i matv = _mm_set_epi32(static_cast<int>(m3), static_cast<int>(m2), static_cast<int>(m1),
                                       static_cast<int>(m0));
    const __m128i r = mod(lit_r.v, _mm_and_si128(matv, ff));
    const __m128i g = mod(lit_g.v, _mm_and_si128(_mm_srli_epi32(matv, 8), ff));
    const __m128i b = mod(lit_b.v, _mm_and_si128(_mm_srli_epi32(matv, 16), ff));
    const __m128i a = _mm_set_epi32(static_cast<int>(a3), static_cast<int>(a2), static_cast<int>(a1),
                                    static_cast<int>(a0));
    const __m128i packed = _mm_or_si128(_mm_or_si128(r, _mm_slli_epi32(g, 8)), _mm_or_si128(_mm_slli_epi32(b, 16), a));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out), packed);
  }
  GX_INLINE static Simd4f load_be_s16_3(const u8* p, float scale) {
    return make(static_cast<s16>(be16(p)) * scale, static_cast<s16>(be16(p + 2)) * scale,
                static_cast<s16>(be16(p + 4)) * scale, 0.0f);
  }
  GX_INLINE static Simd4f load_be_f3(const u8* p) {
    return make(std::bit_cast<float>(be32(p)), std::bit_cast<float>(be32(p + 4)),
                std::bit_cast<float>(be32(p + 8)), 0.0f);
  }
  GX_INLINE static void load_be_f2_4(u64 uv0, u64 uv1, u64 uv2, u64 uv3, Simd4f& u, Simd4f& v) {
    auto unpack = [](u64 uv, float& fu, float& fv) {
      fu = std::bit_cast<float>(__builtin_bswap32(static_cast<u32>(uv)));
      fv = std::bit_cast<float>(__builtin_bswap32(static_cast<u32>(uv >> 32)));
    };
    float u0, v0, u1, v1, u2, v2, u3, v3;
    unpack(uv0, u0, v0), unpack(uv1, u1, v1), unpack(uv2, u2, v2), unpack(uv3, u3, v3);
    u = make(u0, u1, u2, u3);
    v = make(v0, v1, v2, v3);
  }
  GX_INLINE static void strip_shuffle(Simd4f v0, Simd4f v2, Simd4f& a, Simd4f& b, Simd4f& c) {
    a = v0;
    b = {_mm_shuffle_ps(v0.v, v2.v, _MM_SHUFFLE(3, 1, 3, 1))};
    c = {_mm_shuffle_ps(v2.v, v2.v, _MM_SHUFFLE(2, 2, 0, 0))};
  }
};
#else
struct Simd4m {
  u32 v[4];
};
struct Simd4f {
  float v[4];
  GX_INLINE static Simd4f splat(float x) { return {{x, x, x, x}}; }
  GX_INLINE static Simd4f load(const float* p) { return {{p[0], p[1], p[2], p[3]}}; }
  GX_INLINE void store(float* p) const {
    p[0] = v[0], p[1] = v[1], p[2] = v[2], p[3] = v[3];
  }
  GX_INLINE static Simd4f add(Simd4f a, Simd4f b) { return {{a.v[0] + b.v[0], a.v[1] + b.v[1], a.v[2] + b.v[2], a.v[3] + b.v[3]}}; }
  GX_INLINE static Simd4f sub(Simd4f a, Simd4f b) { return {{a.v[0] - b.v[0], a.v[1] - b.v[1], a.v[2] - b.v[2], a.v[3] - b.v[3]}}; }
  GX_INLINE static Simd4f mul(Simd4f a, Simd4f b) { return {{a.v[0] * b.v[0], a.v[1] * b.v[1], a.v[2] * b.v[2], a.v[3] * b.v[3]}}; }
  GX_INLINE static Simd4f div(Simd4f a, Simd4f b) { return {{a.v[0] / b.v[0], a.v[1] / b.v[1], a.v[2] / b.v[2], a.v[3] / b.v[3]}}; }
  GX_INLINE static Simd4f sqrt(Simd4f a) { return {{std::sqrt(a.v[0]), std::sqrt(a.v[1]), std::sqrt(a.v[2]), std::sqrt(a.v[3])}}; }
  GX_INLINE static Simd4f neg(Simd4f a) { return {{-a.v[0], -a.v[1], -a.v[2], -a.v[3]}}; }
  template <int L>
  GX_INLINE static Simd4f dup_lane(Simd4f row) {
    return splat(row.v[L]);
  }
  template <int L>
  GX_INLINE static Simd4f mul_lane(Simd4f a, Simd4f row) {
    return mul(a, splat(row.v[L]));
  }
  GX_INLINE static Simd4f make(float a, float b, float c, float d) { return {{a, b, c, d}}; }
  GX_INLINE static Simd4m cmpeq(Simd4f a, Simd4f b) { return {{a.v[0] == b.v[0] ? ~0u : 0u, a.v[1] == b.v[1] ? ~0u : 0u, a.v[2] == b.v[2] ? ~0u : 0u, a.v[3] == b.v[3] ? ~0u : 0u}}; }
  GX_INLINE static Simd4m cmpneq(Simd4f a, Simd4f b) { return {{a.v[0] != b.v[0] ? ~0u : 0u, a.v[1] != b.v[1] ? ~0u : 0u, a.v[2] != b.v[2] ? ~0u : 0u, a.v[3] != b.v[3] ? ~0u : 0u}}; }
  GX_INLINE static Simd4m cmpgt(Simd4f a, Simd4f b) { return {{a.v[0] > b.v[0] ? ~0u : 0u, a.v[1] > b.v[1] ? ~0u : 0u, a.v[2] > b.v[2] ? ~0u : 0u, a.v[3] > b.v[3] ? ~0u : 0u}}; }
  GX_INLINE static Simd4m cmpge(Simd4f a, Simd4f b) { return {{a.v[0] >= b.v[0] ? ~0u : 0u, a.v[1] >= b.v[1] ? ~0u : 0u, a.v[2] >= b.v[2] ? ~0u : 0u, a.v[3] >= b.v[3] ? ~0u : 0u}}; }
  GX_INLINE static Simd4m cmplt(Simd4f a, Simd4f b) { return {{a.v[0] < b.v[0] ? ~0u : 0u, a.v[1] < b.v[1] ? ~0u : 0u, a.v[2] < b.v[2] ? ~0u : 0u, a.v[3] < b.v[3] ? ~0u : 0u}}; }
  GX_INLINE static Simd4m cmple(Simd4f a, Simd4f b) { return {{a.v[0] <= b.v[0] ? ~0u : 0u, a.v[1] <= b.v[1] ? ~0u : 0u, a.v[2] <= b.v[2] ? ~0u : 0u, a.v[3] <= b.v[3] ? ~0u : 0u}}; }
  GX_INLINE static Simd4m mask_and(Simd4m a, Simd4m b) { return {{a.v[0] & b.v[0], a.v[1] & b.v[1], a.v[2] & b.v[2], a.v[3] & b.v[3]}}; }
  GX_INLINE static Simd4m mask_not(Simd4m a) { return {{~a.v[0], ~a.v[1], ~a.v[2], ~a.v[3]}}; }
  GX_INLINE static Simd4f select(Simd4m m, Simd4f t, Simd4f f) { return {{m.v[0] ? t.v[0] : f.v[0], m.v[1] ? t.v[1] : f.v[1], m.v[2] ? t.v[2] : f.v[2], m.v[3] ? t.v[3] : f.v[3]}}; }
  GX_INLINE static u32 movemask(Simd4m m) { return (m.v[0] ? 1u : 0u) | (m.v[1] ? 2u : 0u) | (m.v[2] ? 4u : 0u) | (m.v[3] ? 8u : 0u); }
  GX_INLINE static void transpose4(Simd4f& r0, Simd4f& r1, Simd4f& r2, Simd4f& r3) {
    Simd4f o0{{r0.v[0], r1.v[0], r2.v[0], r3.v[0]}};
    Simd4f o1{{r0.v[1], r1.v[1], r2.v[1], r3.v[1]}};
    Simd4f o2{{r0.v[2], r1.v[2], r2.v[2], r3.v[2]}};
    Simd4f o3{{r0.v[3], r1.v[3], r2.v[3], r3.v[3]}};
    r0 = o0, r1 = o1, r2 = o2, r3 = o3;
  }
  GX_INLINE static void modulate_pack4(Simd4f lit_r, Simd4f lit_g, Simd4f lit_b, const u32 mat_rgba[4],
                                       const u32 alpha_hi[4], u32 out[4]) {
    auto mod = [](u8 mat, float light) -> u8 {
      const int l = !(light > 0.0f) ? 0 : light >= 255.0f ? 255 : static_cast<int>(light);
      return static_cast<u8>((mat * (l + (l >> 7))) >> 8);
    };
    for (int k = 0; k < 4; ++k) {
      const u32 m = mat_rgba[k];
      out[k] = u32{mod(static_cast<u8>(m), lit_r.v[k])} | (u32{mod(static_cast<u8>(m >> 8), lit_g.v[k])} << 8) |
               (u32{mod(static_cast<u8>(m >> 16), lit_b.v[k])} << 16) | alpha_hi[k];
    }
  }
  GX_INLINE static void modulate_pack4_u32(Simd4f lit_r, Simd4f lit_g, Simd4f lit_b, u32 m0, u32 m1, u32 m2, u32 m3,
                                           u32 a0, u32 a1, u32 a2, u32 a3, u32 out[4]) {
    const u32 mat[4] = {m0, m1, m2, m3};
    const u32 alp[4] = {a0, a1, a2, a3};
    modulate_pack4(lit_r, lit_g, lit_b, mat, alp, out);
  }
  GX_INLINE static Simd4f load_be_s16_3(const u8* p, float scale) {
    return make(static_cast<s16>(be16(p)) * scale, static_cast<s16>(be16(p + 2)) * scale,
                static_cast<s16>(be16(p + 4)) * scale, 0.0f);
  }
  GX_INLINE static Simd4f load_be_f3(const u8* p) {
    return make(std::bit_cast<float>(be32(p)), std::bit_cast<float>(be32(p + 4)),
                std::bit_cast<float>(be32(p + 8)), 0.0f);
  }
  GX_INLINE static void load_be_f2_4(u64 uv0, u64 uv1, u64 uv2, u64 uv3, Simd4f& u, Simd4f& v) {
    auto unpack = [](u64 uv, float& fu, float& fv) {
      u8 b[8];
      std::memcpy(b, &uv, 8);
      fu = std::bit_cast<float>(be32(b));
      fv = std::bit_cast<float>(be32(b + 4));
    };
    float u0, v0, u1, v1, u2, v2, u3, v3;
    unpack(uv0, u0, v0), unpack(uv1, u1, v1), unpack(uv2, u2, v2), unpack(uv3, u3, v3);
    u = make(u0, u1, u2, u3);
    v = make(v0, v1, v2, v3);
  }
  GX_INLINE static void strip_shuffle(Simd4f v0, Simd4f v2, Simd4f& a, Simd4f& b, Simd4f& c) {
    a = v0;
    b = {{v0.v[1], v0.v[3], v2.v[1], v2.v[3]}};
    c = {{v2.v[0], v2.v[0], v2.v[2], v2.v[2]}};
  }
};
#endif

GX_INLINE Simd4f simd_max_zero(Simd4f a) {
  const Simd4f zero = Simd4f::splat(0.0f);
  return Simd4f::select(Simd4f::cmpgt(a, zero), a, zero);
}
GX_INLINE Simd4f simd_replace_nan_one(Simd4f a) {
  return Simd4f::select(Simd4f::cmpeq(a, a), a, Simd4f::splat(1.0f));
}
GX_INLINE Simd4f simd_clamp_m1_1(Simd4f a) {
  const Simd4f lo = Simd4f::splat(-1.0f), hi = Simd4f::splat(1.0f);
  return Simd4f::select(Simd4f::cmplt(a, lo), lo, Simd4f::select(Simd4f::cmpgt(a, hi), hi, a));
}
GX_INLINE Simd4f simd_safe_divide(Simd4f n, Simd4f d) {
  const Simd4f zero = Simd4f::splat(0.0f), one = Simd4f::splat(1.0f);
  const Simd4f fallback = Simd4f::select(Simd4f::cmpgt(n, zero), one, zero);
  return Simd4f::select(Simd4f::cmpeq(d, zero), fallback, Simd4f::div(n, d));
}

// Writes default {0, 0, 1} texcoords from slot `start` (0, 1, or 2) through slot 7
// using register constants (no memory reads from a static table).
struct DefaultTexFiller {
  Simd4f d0, d1, d2;
  DefaultTexFiller() {
    alignas(16) static constexpr float k0[4] = {0.0f, 0.0f, 1.0f, 0.0f};
    alignas(16) static constexpr float k1[4] = {0.0f, 1.0f, 0.0f, 0.0f};
    alignas(16) static constexpr float k2[4] = {1.0f, 0.0f, 0.0f, 1.0f};
    d0 = Simd4f::load(k0);
    d1 = Simd4f::load(k1);
    d2 = Simd4f::load(k2);
  }
  GX_INLINE void fill_from_1_after_tex0(float* tex0_dst, Simd4f tex0_and_zero) const {
    // tex0_and_zero holds {s, t, q, 0.0f} = tex[0][0..2] + tex[1][0]:
    // writes ALL 24 floats (96 bytes) of Vertex::tex in 6 aligned/non-overlapping 16B stores!
    tex0_and_zero.store(tex0_dst);
    d1.store(tex0_dst + 4);
    d2.store(tex0_dst + 8);
    d0.store(tex0_dst + 12);
    d1.store(tex0_dst + 16);
    d2.store(tex0_dst + 20);
  }
  GX_INLINE void fill_from_1(float* dst) const {
    // 7 slots = 21 floats (tex[1..7]): 5 SIMD stores + 1 scalar store.
    d0.store(dst);
    d1.store(dst + 4);
    d2.store(dst + 8);
    d0.store(dst + 12);
    d1.store(dst + 16);
    dst[20] = 1.0f;
  }
  GX_INLINE void fill_from_2(float* dst) const {
    // 6 slots = 18 floats (tex[2..7]): 4 SIMD stores + 2 scalar stores.
    d0.store(dst);
    d1.store(dst + 4);
    d2.store(dst + 8);
    d0.store(dst + 12);
    dst[16] = 0.0f;
    dst[17] = 1.0f;
  }
  GX_INLINE void fill_from_0(float* dst) const {
    // 8 slots = 24 floats (tex[0..7]): 6 SIMD stores.
    d0.store(dst);
    d1.store(dst + 4);
    d2.store(dst + 8);
    d0.store(dst + 12);
    d1.store(dst + 16);
    d2.store(dst + 20);
  }
};

struct FVec3 {
  float x, y, z;
};

// Physical addresses the GPU takes from the game (textures, TLUTs, preloads,
// EFB copies): MEM1 is up to 64 MiB (48 for GP 2, 24 for GP), as for the
// vertex arrays; reading checks the actual size.
constexpr u32 kPhysicalMask = 0x03FFFFFF;

// XXH64, for texture contents: an implementation of Yann Collet's algorithm
// (xxHash, BSD-2-Clause; see THIRD-PARTY-NOTICES.md).
u64 hash_bytes(const u8* p, std::size_t n, u64 seed = 0) {
  constexpr u64 P1 = 0x9E3779B185EBCA87ull, P2 = 0xC2B2AE3D27D4EB4Full, P3 = 0x165667B19E3779F9ull,
                P4 = 0x85EBCA77C2B2AE63ull, P5 = 0x27D4EB2F165667C5ull;
  auto read64 = [](const u8* q) {
    u64 v;
    std::memcpy(&v, q, 8);
    return v;
  };
  auto round = [](u64 acc, u64 in) { return std::rotl(acc + in * P2, 31) * P1; };
  auto merge = [&](u64 acc, u64 v) { return (acc ^ round(0, v)) * P1 + P4; };
  const u8* end = p + n;
  u64 h;
  if (n >= 32) {
    u64 v1 = seed + P1 + P2, v2 = seed + P2, v3 = seed, v4 = seed - P1;
    for (; p + 32 <= end; p += 32) {
      v1 = round(v1, read64(p));
      v2 = round(v2, read64(p + 8));
      v3 = round(v3, read64(p + 16));
      v4 = round(v4, read64(p + 24));
    }
    h = std::rotl(v1, 1) + std::rotl(v2, 7) + std::rotl(v3, 12) + std::rotl(v4, 18);
    h = merge(merge(merge(merge(h, v1), v2), v3), v4);
  } else {
    h = seed + P5;
  }
  h += n;
  for (; p + 8 <= end; p += 8) h = std::rotl(h ^ round(0, read64(p)), 27) * P1 + P4;
  if (p + 4 <= end) {
    u32 v;
    std::memcpy(&v, p, 4);
    h = std::rotl(h ^ (u64{v} * P1), 23) * P2 + P3;
    p += 4;
  }
  for (; p < end; ++p) h = std::rotl(h ^ (*p * P5), 11) * P1;
  h ^= h >> 33;
  h *= P2;
  h ^= h >> 29;
  h *= P3;
  h ^= h >> 32;
  return h;
}

// The clock for the per-draw timers: the CPU's time-stamp counter where there
// is one (invariant on the x86-64 CPUs OpenGP runs on), converted to ns at a
// rate measured against steady_clock. Reading steady_clock (on Windows,
// QueryPerformanceCounter) four times a draw cost about 0.5 ms a frame in the
// busiest races.
#if defined(_M_X64) || defined(_M_IX86) || defined(__x86_64__) || defined(__i386__)
inline u64 ticks() { return __rdtsc(); }
#elif defined(__aarch64__)
// The generic timer's virtual count (Apple Silicon: 24 MHz).
inline u64 ticks() {
  u64 v;
  __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
  return v;
}
#else
inline u64 ticks() {
  return static_cast<u64>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
#endif

struct TickRate {
  u64 tick0 = 0;
  std::chrono::steady_clock::time_point time0;
  std::atomic<double> ns_per_tick{1.0};

  // Measures the rate since `tick0`.
  void measure() {
    const u64 t = ticks();
    const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - time0).count();
    if (t > tick0 && ns > 0) ns_per_tick.store(ns / static_cast<double>(t - tick0), std::memory_order_relaxed);
  }
};

TickRate& tick_rate() {
  static TickRate* rate = [] {
    auto* r = new TickRate;
    r->tick0 = ticks();
    r->time0 = std::chrono::steady_clock::now();
    // A first estimate over a millisecond; end_frame() refines it over the run.
    while (std::chrono::steady_clock::now() - r->time0 < std::chrono::milliseconds(1)) {}
    r->measure();
    return r;
  }();
  return *rate;
}

u64 ticks_to_ns(u64 t) {
  return static_cast<u64>(static_cast<double>(t) * tick_rate().ns_per_tick.load(std::memory_order_relaxed));
}

// Adds to a counter that only the thread running the game writes (guest
// threads take turns), so it needs no locked add.
void add(std::atomic<u64>& counter, u64 v) {
  counter.store(counter.load(std::memory_order_relaxed) + v, std::memory_order_relaxed);
}

// Adds the time from construction to destruction to a counter (ns).
class ScopeTimer {
 public:
  explicit ScopeTimer(std::atomic<u64>& total) : total_(total), start_(ticks()) {}
  ~ScopeTimer() { add(total_, ticks_to_ns(ticks() - start_)); }

 private:
  std::atomic<u64>& total_;
  u64 start_;
};

// Adds raw timer ticks to a plain per-Frontend accumulator (converted to ns at
// frame end, avoiding per-draw atomic ops and tick-rate floating-point math).
class TickScopeTimer {
 public:
  explicit TickScopeTimer(u64& total) : total_(total), start_(ticks()) {}
  ~TickScopeTimer() { total_ += ticks() - start_; }

 private:
  u64& total_;
  u64 start_;
};

// Sampled draw timer: measures 1 in 16 draws (scaled by 16) so tiny 5-7 vertex
// strips do not stall on three context-synchronizing timer reads every draw.
class DrawTimer {
 public:
  static constexpr u32 kSampleMask = 15u;
  static constexpr u64 kSampleScale = 16u;
  DrawTimer(u64& draw_ticks, u64& transform_ticks, bool active)
      : draw_(draw_ticks), transform_(transform_ticks), active_(active), start_(active ? ticks() : 0) {}
  ~DrawTimer() {
    if (!active_) return;
    const u64 end = ticks();
    draw_ += (end - start_) * kSampleScale;
    if (transform_start_) transform_ += (end - transform_start_) * kSampleScale;
  }
  void transform_starts() {
    if (active_) transform_start_ = ticks();
  }

 private:
  u64& draw_;
  u64& transform_;
  bool active_;
  u64 start_, transform_start_ = 0;
};

u64 mix(u64 h, u64 v) { return (h ^ (v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2))) * 0xBF58476D1CE4E5B9ull; }

// Alpha test: can it fail, pass, or depends on the pixel? (Dolphin AlphaTest::TestResult)
enum class AlphaTestResult { Undetermined, Fail, Pass };
AlphaTestResult alpha_test_result(u32 v) {
  const u32 c0 = bits(v, 16, 3), c1 = bits(v, 19, 3);
  constexpr u32 NEVER = 0, ALWAYS = 7;
  switch (bits(v, 22, 2)) {
    case 0:  // and
      if (c0 == ALWAYS && c1 == ALWAYS) return AlphaTestResult::Pass;
      if (c0 == NEVER || c1 == NEVER) return AlphaTestResult::Fail;
      break;
    case 1:  // or
      if (c0 == ALWAYS || c1 == ALWAYS) return AlphaTestResult::Pass;
      if (c0 == NEVER && c1 == NEVER) return AlphaTestResult::Fail;
      break;
    case 2:  // xor
      if ((c0 == ALWAYS && c1 == NEVER) || (c0 == NEVER && c1 == ALWAYS)) return AlphaTestResult::Pass;
      if ((c0 == ALWAYS && c1 == ALWAYS) || (c0 == NEVER && c1 == NEVER)) return AlphaTestResult::Fail;
      break;
    default:  // xnor
      if ((c0 == ALWAYS && c1 == NEVER) || (c0 == NEVER && c1 == ALWAYS)) return AlphaTestResult::Fail;
      if ((c0 == ALWAYS && c1 == ALWAYS) || (c0 == NEVER && c1 == NEVER)) return AlphaTestResult::Pass;
      break;
  }
  return AlphaTestResult::Undetermined;
}

// 11-bit fog float (sign, 8-bit exponent, 11-bit mantissa) to float.
float fog_float(u32 sign, u32 exp, u32 mant) { return std::bit_cast<float>((sign << 31) | (exp << 23) | (mant << 12)); }

}  // namespace

// Maps GX clip space to host clip space for the current viewport and
// scissor offset: x/y in EFB pixels become host NDC (+y up), z becomes the
// EFB depth (0..1). Linear in the clip coordinates, so the host still
// clips (and interpolates) correctly. With widescreen, the host's NDC span
// the wide EFB (x0 includes the added side).
struct Frontend::Viewport {
  float wd, ht, zrange, farz, x0, y0;
  float efb_width;
  void apply(const float* clip, float* out) const {
    const float w = clip[3];
    out[0] = (clip[0] * wd + x0 * w) * (2.0f / efb_width) - w;
    out[1] = w - (clip[1] * ht + y0 * w) * (2.0f / kEfbHeight);
    out[2] = (clip[2] * zrange + farz * w) * (1.0f / 16777216.0f);
    out[3] = w;
  }
};

Frontend::Frontend(MemoryReader read, void* context) : read_(read), context_(context), tmem_(kTmemSize, 0) {
  if (const char* env = std::getenv("OPENGP_GX_DUMP")) dump_frame_ = std::strtoull(env, nullptr, 10);
  if (const char* env = std::getenv("OPENGP_EFB_SYNC")) efb_sync_ = *env && *env != '0';
  bp_[BP_GENMODE] = 0;
  bp_[BP_ZMODE] = 0x17;  // test and update enabled, LEQUAL
  bp_[BP_BLENDMODE] = 0x18;  // colour and alpha update
}

Frontend::~Frontend() { flush_stats(); }

void Frontend::flush_stats() {
  if (draw_ticks_) add(stats_.draw_ns, ticks_to_ns(draw_ticks_)), draw_ticks_ = 0;
  if (state_ticks_) add(stats_.state_ns, ticks_to_ns(state_ticks_)), state_ticks_ = 0;
  if (texture_ticks_) add(stats_.texture_ns, ticks_to_ns(texture_ticks_)), texture_ticks_ = 0;
  if (transform_ticks_) add(stats_.transform_ns, ticks_to_ns(transform_ticks_)), transform_ticks_ = 0;
  if (vertices_pending_) add(stats_.vertices, vertices_pending_), vertices_pending_ = 0;
  draws_since_flush_ = 0;
}

Frame& Frontend::frame() {
  if (!frame_) {
    frame_ = output_ ? output_->recycle() : nullptr;
    if (frame_) frame_->clear();
    else frame_ = std::make_unique<Frame>();
    // The EFB's width only changes between displayed frames.
    if (new_display_frame_) side_ = std::min(requested_side_.load(std::memory_order_relaxed), 2048u);
    new_display_frame_ = false;
    frame_->efb_width = efb_width();
    inv_efb_width_ = 2.0f / static_cast<float>(efb_width());
    // New frame: state and texture indices are per frame, and textures are
    // re-checked against memory at least once per frame.
    state_dirty_ = true;
    tex_used_dirty_ = true;
    dirty_tex_mask_ = 0xFF;
    active_tex_mask_ = 0;
    dumping_ = frames_ == dump_frame_;
    run_.active = false;
    dumped_state_ = ~0u;
    if (dumping_) std::fprintf(stderr, "[gx] ---- frame %llu ----\n", static_cast<unsigned long long>(frames_));
  }
  return *frame_;
}

void Frontend::end_frame(bool present) {
  flush_stats();
  Frame& f = frame();
  f.number = frames_;
  if (present) {
    f.finished_ns = static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
    new_display_frame_ = true;
    next_frame(f);
  } else {
    f.xfb = 0;
  }
  if (output_) output_->submit(std::move(frame_));
  frame_.reset();
}

// Counts a displayed frame, and releases into `f` what hasn't been used for a
// while.
void Frontend::next_frame(Frame& f) {
  ++frames_;
  peeks_[0].requested = peeks_[1].requested = false;
  if (frames_ % 600 == 0) tick_rate().measure();
  // Evict textures not used for a while.
  for (auto it = textures_.begin(); it != textures_.end();) {
    if (it->second.last_used + 120 < frames_) {
      f.releases.push_back(it->second.handle);
      it = textures_.erase(it);
    } else {
      ++it;
    }
  }
  // Release EFB copies whose memory the game has written over since: a
  // texture lookup there no longer finds them (bind_texture), so they are
  // dead. GP 2 makes its shadow light map at a new address each race (64 MB
  // at 8x). A copy that is merely not sampled for a while stays.
  if (frames_ % 60 == 0) {
    for (auto it = copies_.begin(); it != copies_.end();) {
      const CopiedTexture& c = it->second;
      bool dead = false;
      if (!c.xfb && c.last_used + 300 < frames_) {
        const u32 size = texture_level_size(c.format, c.width, c.height);
        const u8* mem = read_(context_, it->first, size);
        dead = !mem || hash_bytes(mem, size) != c.memory_hash;
      }
      if (dead) {
        f.releases.push_back(c.handle);
        it = copies_.erase(it);
      } else {
        ++it;
      }
    }
  }
}

// ---- CPU access to the EFB -----------------------------------------------------------------------

u32 Frontend::efb_read(u32 address, u32 alpha_mode) {
  const u32 x = (address & 0xFFF) >> 2, y = (address >> 12) & 0x3FF;
  if (!output_ || x >= kEfbWidth || y >= kEfbHeight) return 0;
  const bool depth = address & 0x00400000;
  EfbPeeks& peeks = peeks_[depth ? 1 : 0];
  auto request = [&](bool urgent) {
    auto r = std::make_shared<EfbReadback>(depth, urgent);
    Frame& f = frame();
    f.readbacks.push_back(r);
    f.commands.push_back({Command::Type::Readback, static_cast<u32>(f.readbacks.size() - 1)});
    stats_.readbacks.fetch_add(1, std::memory_order_relaxed);
    return r;
  };
  if (efb_sync_) {
    // Render everything so far, then read the whole EFB back (cached until
    // the EFB changes).
    if (!peeks.current) {
      auto r = request(true);
      end_frame(false);
      const ScopeTimer readback_timer(stats_.readback_ns);
      os::g_guest_wait.set("waiting for a readback of the picture");
      r->wait();
      os::g_guest_wait.set(nullptr);
      peeks.current = std::move(r);
    }
  } else {
    // Read back once per frame, at the first peek, without waiting; peeks
    // see the newest readback that has completed (usually last frame's).
    if (!peeks.requested && !skipping_) {
      peeks.requested = true;
      peeks.pending.push_back(request(false));
    }
    while (!peeks.pending.empty() && peeks.pending.front()->ready()) {
      peeks.current = std::move(peeks.pending.front());
      peeks.pending.pop_front();
    }
    if (!peeks.current) return 0;
  }
  const std::vector<u32>& pixels = peeks.current->pixels;
  if (pixels.size() != std::size_t{kEfbWidth} * kEfbHeight) return 0;
  const u32 v = pixels[y * kEfbWidth + x];
  if (depth) return v & 0xFFFFFF;
  // RGBA8 (red lowest) to what the game reads: ARGB.
  u32 color = (v & 0xFF00FF00) | ((v >> 16) & 0xFF) | ((v & 0xFF) << 16);
  if (pixel_format() != PixelFormat::RGBA6_Z24) color |= 0xFF000000;
  if (alpha_mode == 0) color &= 0x00FFFFFF;
  else if (alpha_mode == 1) color |= 0xFF000000;
  return color;
}

void Frontend::efb_write(u32 address, u32 value) {
  static bool warned = false;
  if (!warned) std::fprintf(stderr, "[gx] EFB writes are not supported (%08X = %08X)\n", address, value);
  warned = true;
}

// ---- Register writes -------------------------------------------------------------------------

void Frontend::bp_write(u8 reg, u32 value) {
  if (reg == BP_MASK) {
    bp_mask_ = value & 0xFFFFFF;
    return;
  }
  const u32 old = bp_[reg];
  const u32 v = (old & ~bp_mask_) | (value & bp_mask_);
  bp_mask_ = 0xFFFFFF;
  bp_[reg] = v;

  // Split dirty tracking:
  //  - BP_GENMODE bits 14-15 (cull mode) are CPU-only (assemble()) and never
  //    affect textures or pixel shader uniforms.
  //  - Texture registers 0x80..0xBF only dirty their specific texture unit.
  if (reg == BP_GENMODE) {
    constexpr u32 kCullBits = 3u << 14;
    constexpr u32 kGenmodeTexMask = (0xFu << 10) | (0x7u << 16);  // TEV stages + indirect stages
    if ((v & ~kCullBits) != (old & ~kCullBits) || dumping_) state_dirty_ = true;
    if ((v & kGenmodeTexMask) != (old & kGenmodeTexMask)) tex_used_dirty_ = true;
    return;
  }
  if (reg >= 0x80 && reg < 0xC0) {
    if (v != old) {
      const u32 unit = (reg & 3u) | (reg >= 0xA0 ? 4u : 0u);
      dirty_tex_mask_ |= static_cast<u8>(1u << unit);
      state_dirty_ = true;
    }
    return;
  }
  if (reg == BP_IREF || (reg >= BP_TREF && reg < BP_TREF + 8)) {
    if (v != old) {
      tex_used_dirty_ = true;
      state_dirty_ = true;
    }
    return;
  }
  switch (reg) {
    case BP_TRIGGER_EFB_COPY:
      state_dirty_ = true;
      efb_copy(v);
      return;
    case BP_LOAD_TLUT1:
      load_tlut();
      return;
    case BP_PRELOAD_MODE:
      if (v) preload_tmem();
      return;
    case BP_TEX_INVALIDATE:
      memory_hashes_.clear();
      dirty_tex_mask_ = 0xFF;
      state_dirty_ = true;
      return;
    case BP_TEV_REGISTER_L:
    case BP_TEV_REGISTER_L + 2:
    case BP_TEV_REGISTER_L + 4:
    case BP_TEV_REGISTER_L + 6: {
      s32* r = bits(v, 23, 1) ? tev_konst_[(reg - BP_TEV_REGISTER_L) / 2] : tev_colors_[(reg - BP_TEV_REGISTER_L) / 2];
      const s32 nr = sbits(v, 0, 11), na = sbits(v, 12, 11);
      if (r[0] != nr || r[3] != na) {
        r[0] = nr, r[3] = na;
        state_dirty_ = true;
      }
      return;
    }
    case BP_TEV_REGISTER_H:
    case BP_TEV_REGISTER_H + 2:
    case BP_TEV_REGISTER_H + 4:
    case BP_TEV_REGISTER_H + 6: {
      s32* r = bits(v, 23, 1) ? tev_konst_[(reg - BP_TEV_REGISTER_H) / 2] : tev_colors_[(reg - BP_TEV_REGISTER_H) / 2];
      const s32 nb = sbits(v, 0, 11), ng = sbits(v, 12, 11);
      if (r[2] != nb || r[1] != ng) {
        r[2] = nb, r[1] = ng;
        state_dirty_ = true;
      }
      return;
    }
    default:
      if (v != old) state_dirty_ = true;
      break;
  }
}

void Frontend::xf_write(u16 address, std::span<const u8> words) {
  for (std::size_t i = 0; i + 4 <= words.size(); i += 4) {
    const u32 addr = address + static_cast<u32>(i / 4);
    if (addr >= XF_END) break;  // not round into the matrices
    xf_.write(static_cast<u16>(addr), be32(words.data() + i));
    // The draw state reads only the viewport among the XF registers (the fog
    // range): the matrix index each mesh sets needs no new state.
    if (addr >= XF_VIEWPORT && addr < XF_VIEWPORT + 6) state_dirty_ = true;
  }
}

void Frontend::indexed_load(u8 opcode, u32 value, const u32* cp) {
  // Loads XF memory from one of the CP arrays 12-15 (A-D).
  const u32 array = 12 + (opcode - 0x20) / 8;
  const u32 index = value >> 16;
  const u32 count = bits(value, 12, 4) + 1;
  const u32 address = value & 0xFFF;
  const u32 base = cp[0xA0 + array] & 0x03FFFFFF, stride = cp[0xB0 + array] & 0xFF;
  const u8* src = read_(context_, base + index * stride, count * 4);
  if (!src) return;
  for (u32 i = 0; i < count; ++i) xf_.write(static_cast<u16>(address + i), be32(src + 4 * i));
}

void Frontend::load_tlut() {
  // Copies a palette from memory into TMEM. Skip invalidation when the palette
  // bytes are unchanged (games often reload identical TLUTs between draws).
  const u32 src = (bp_[BP_LOAD_TLUT0] << 5) & kPhysicalMask;
  const u32 dst = bits(bp_[BP_LOAD_TLUT1], 0, 10) << 9;
  const u32 size = bits(bp_[BP_LOAD_TLUT1], 10, 11) * 32;
  if (dst + size > kTmemSize) return;
  if (const u8* p = read_(context_, src, size)) {
    if (size > 0 && std::memcmp(tmem_.data() + dst, p, size) != 0) {
      std::memcpy(tmem_.data() + dst, p, size);
      ++tmem_gen_;
      dirty_tex_mask_ = 0xFF;
      state_dirty_ = true;
    }
  }
}

void Frontend::preload_tmem() {
  // GXPreLoadEntireTexture: copies a texture into TMEM ahead of use.
  const u32 src = (bp_[BP_PRELOAD_ADDR] << 5) & kPhysicalMask;
  const u32 even = bits(bp_[BP_PRELOAD_TMEM_EVEN], 0, 15) * 32;
  const u32 count = bits(bp_[BP_PRELOAD_MODE], 0, 15);
  const u32 type = bits(bp_[BP_PRELOAD_MODE], 15, 2);
  bool changed = false;
  if (type == 3) {
    // RGBA8: alpha/red and green/blue halves of each tile go to different banks.
    const u32 odd = bits(bp_[BP_PRELOAD_TMEM_ODD], 0, 15) * 32;
    const u8* p = read_(context_, src, count * 64);
    if (!p) return;
    for (u32 i = 0; i < count && even + 32 * (i + 1) <= kTmemSize && odd + 32 * (i + 1) <= kTmemSize; ++i) {
      std::memcpy(tmem_.data() + even + 32 * i, p + 64 * i, 32);
      std::memcpy(tmem_.data() + odd + 32 * i, p + 64 * i + 32, 32);
      changed = true;
    }
  } else {
    const u32 size = std::min(count * 32, even < kTmemSize ? kTmemSize - even : 0);
    if (const u8* p = read_(context_, src, size)) {
      if (size > 0 && std::memcmp(tmem_.data() + even, p, size) != 0) {
        std::memcpy(tmem_.data() + even, p, size);
        changed = true;
      }
    }
  }
  if (changed) {
    ++tmem_gen_;
    dirty_tex_mask_ = 0xFF;
    state_dirty_ = true;
  }
}

// ---- EFB copies and clears ---------------------------------------------------------------------

void Frontend::efb_copy(u32 trigger) {
  const u32 tl = bp_[BP_EFB_TL], wh = bp_[BP_EFB_WH];
  u32 x = bits(tl, 0, 10), y = bits(tl, 10, 10);
  u32 w = bits(wh, 0, 10) + 1, h = bits(wh, 10, 10) + 1;
  // Oversized copies are clamped to the EFB (see Dolphin's BPStructs.cpp).
  if (x >= kEfbWidth || y >= kEfbHeight) return;
  w = std::min(w, kEfbWidth - x);
  h = std::min(h, kEfbHeight - y);

  if (output_ && !skipping_) {
    Frame& f = frame();
    const u32 dest = (bp_[BP_EFB_ADDR] << 5) & kPhysicalMask;
    // Widescreen: a copy of the whole width copies the wide EFB, and its
    // texture is as much wider.
    const bool wide = side_ && x == 0 && w == kEfbWidth;
    auto host_width = [&](u32 width) { return wide ? width * efb_width() / kEfbWidth : width; };
    CopyCmd c{};
    c.src_x = wide ? 0 : x + side_, c.src_y = y, c.src_width = host_width(w), c.src_height = h;
    c.depth = pixel_format() == PixelFormat::Z24;
    c.efb_has_alpha = pixel_format() == PixelFormat::RGBA6_Z24;
    c.clamp_top = copy_clamp_top(trigger);
    c.clamp_bottom = copy_clamp_bottom(trigger);
    static constexpr float kGamma[4] = {1.0f, 1.7f, 2.2f, 2.2f};
    c.gamma = kGamma[copy_gamma(trigger)];
    const u32 f0 = bp_[BP_COPY_FILTER0], f1 = bp_[BP_COPY_FILTER1];
    c.filter[0] = bits(f0, 0, 6) + bits(f0, 6, 6);
    c.filter[1] = bits(f0, 12, 6) + bits(f0, 18, 6) + bits(f1, 0, 6);
    c.filter[2] = bits(f1, 6, 6) + bits(f1, 12, 6);

    if (copy_to_xfb(trigger)) {
      const u32 yscale_reg = bits(bp_[BP_COPY_Y_SCALE], 0, 9);
      const float yscale = copy_scale_invert(trigger) ? 256.0f / static_cast<float>(std::max(yscale_reg, 1u))
                                                      : static_cast<float>(yscale_reg) / 256.0f;
      c.format = CopyFormat::XFB;
      const u32 width = w;
      c.height = std::clamp(static_cast<u32>(1.0f + static_cast<float>(bits(wh, 10, 10)) * yscale), 1u, 2 * kEfbHeight);
      c.width = host_width(width);
      auto it = copies_.find(dest);
      if (it == copies_.end() || it->second.width != width || it->second.height != c.height) {
        if (it != copies_.end()) f.releases.push_back(it->second.handle);
        it = copies_.insert_or_assign(dest, CopiedTexture{new_handle(), width, c.height, TexFormat::RGBA8, 0, 0, true})
                 .first;
      }
      it->second.last_used = frames_;
      c.dest = it->second.handle;
      f.copies.push_back(c);
      f.commands.push_back({Command::Type::Copy, static_cast<u32>(f.copies.size() - 1)});
      f.xfb = c.dest;
      f.xfb_width = c.width;
      f.xfb_height = c.height;
      // The game's XFB is 4:3; a wide one is as much wider.
      f.xfb_aspect = 4.0f / 3.0f * static_cast<float>(c.width) / static_cast<float>(width);
    } else {
      c.format = copy_format(trigger);
      c.intensity = copy_intensity(trigger) && copy_auto_conv(trigger);
      const u32 width = copy_half_scale(trigger) ? std::max(1u, w / 2) : w;
      c.height = copy_half_scale(trigger) ? std::max(1u, h / 2) : h;
      c.width = host_width(width);
      const TexFormat tf = copy_texture_format(c.format);
      const u32 size = texture_level_size(tf, width, c.height);
      const u8* mem = read_(context_, dest, size);
      auto it = copies_.find(dest);
      // Always take a fresh RAM hash of the EFB copy destination and drop any
      // earlier frame-cached hash for (dest, size), so a CPU write to MEM1 at
      // `dest` before the next bind_texture() in the same frame is never masked.
      const u64 mem_hash = mem ? hash_bytes(mem, size) : 0;
      if (mem) memory_hashes_.erase((u64{size} << 32) | dest);
      if (it == copies_.end() || it->second.width != width || it->second.height != c.height) {
        if (it != copies_.end()) f.releases.push_back(it->second.handle);
        it = copies_.insert_or_assign(dest, CopiedTexture{new_handle(), width, c.height, tf, mem_hash, 0, false}).first;
      }
      it->second.format = tf;
      it->second.memory_hash = mem_hash;
      it->second.last_used = frames_;
      c.dest = it->second.handle;
      f.copies.push_back(c);
      f.commands.push_back({Command::Type::Copy, static_cast<u32>(f.copies.size() - 1)});
      // Only dirty texture units currently pointed at `dest`.
      for (u32 m = 0; m < 8; ++m) {
        if (((bits(bp_[tex_reg(BP_TX_SETIMAGE3, m)], 0, 24) << 5) & kPhysicalMask) == dest) {
          dirty_tex_mask_ |= static_cast<u8>(1u << m);
          state_dirty_ = true;
        }
      }
    }
  }

  if (dumping_)
    std::fprintf(stderr, "[gx]  copy %s %u,%u %ux%u to %08X format %u (trigger %06X, EFB format %u)%s\n",
                 copy_to_xfb(trigger) ? "XFB" : "texture", x, y, w, h, (bp_[BP_EFB_ADDR] << 5) & kPhysicalMask,
                 static_cast<u32>(copy_format(trigger)), trigger, static_cast<u32>(pixel_format()),
                 copy_clear(trigger) ? " + clear" : "");
  if (copy_clear(trigger)) clear(x, y, w, h);
  if (copy_to_xfb(trigger)) {
    flush_stats();
    static const bool log = std::getenv("OPENGP_FRAME_LOG") != nullptr;
    if (log) {
      static auto last = std::chrono::steady_clock::now();
      static u64 last_draw = 0, last_vertices = 0;
      const auto now = std::chrono::steady_clock::now();
      const u64 draw = stats_.draw_ns.load(), vertices = stats_.vertices.load();
      std::fprintf(stderr, "[frame] %llu: %.2f ms, draws %.2f ms, %llu vertices%s\n",
                   static_cast<unsigned long long>(frames_),
                   std::chrono::duration<double, std::milli>(now - last).count(), (draw - last_draw) * 1e-6,
                   static_cast<unsigned long long>(vertices - last_vertices), skipping_ ? ", left out" : "");
      last = now, last_draw = draw, last_vertices = vertices;
    }
    if (skipping_) {
      // Only its clears are left, for the next frame, which starts here.
      next_frame(frame());
      dumping_ = frames_ == dump_frame_;
      state_dirty_ = true;
      tex_used_dirty_ = true;
      dirty_tex_mask_ = 0xFF;
      active_tex_mask_ = 0;
    } else {
      end_frame(true);
    }
  }
}

void Frontend::clear(u32 x, u32 y, u32 width, u32 height) {
  if (!output_) return;
  const PixelFormat fmt = pixel_format();
  ClearCmd c{};
  const bool wide = x == 0 && width == kEfbWidth;
  c.x = wide ? 0 : x + side_, c.y = y, c.width = wide ? efb_width() : width, c.height = height;
  c.color = bits(bp_[BP_BLENDMODE], 3, 1);
  c.alpha = bits(bp_[BP_BLENDMODE], 4, 1) && fmt == PixelFormat::RGBA6_Z24;
  c.depth = bits(bp_[BP_ZMODE], 4, 1);
  const u32 ar = bp_[BP_CLEAR_AR], gb = bp_[BP_CLEAR_GB];
  c.rgba = bits(ar, 0, 8) | (bits(gb, 8, 8) << 8) | (bits(gb, 0, 8) << 16) | (bits(ar, 8, 8) << 24);
  u32 z = bp_[BP_CLEAR_Z] & 0xFFFFFF;
  if (fmt == PixelFormat::RGB565_Z16) z = (z >> 8) * 0x10101 >> 8;  // 16-bit depth (Dolphin Z24ToZ16ToZ24)
  c.z = static_cast<float>(z) / 16777216.0f;
  if (!c.color && !c.alpha && !c.depth) return;
  efb_changed();
  Frame& f = frame();
  f.clears.push_back(c);
  f.commands.push_back({Command::Type::Clear, static_cast<u32>(f.clears.size() - 1)});
}

// ---- Draw state --------------------------------------------------------------------------------

PipelineKey Frontend::pipeline_key() const {
  const u32 blend = bp_[BP_BLENDMODE];
  const bool target_alpha = pixel_format() == PixelFormat::RGBA6_Z24;
  const bool may_pass = alpha_test_result(bp_[BP_ALPHA_COMPARE]) != AlphaTestResult::Fail;
  bool color_update = bits(blend, 3, 1) && may_pass;
  bool alpha_update = bits(blend, 4, 1) && target_alpha && may_pass;
  const bool dst_alpha = bits(bp_[BP_CONSTANT_ALPHA], 8, 1) && alpha_update;

  u32 enable = 0, src = 1, dst = 0, src_a = 1, dst_a = 0, sub = 0, sub_a = 0;
  if (bits(blend, 0, 1)) {
    enable = 1;
    if (bits(blend, 11, 1)) {  // subtract: dst - src
      sub = sub_a = 1;
      src = dst = src_a = dst_a = 1;
      if (dst_alpha) sub_a = 0, src_a = 1, dst_a = 0;
    } else {
      src = bits(blend, 8, 3);
      dst = bits(blend, 5, 3);
      if (!target_alpha) {  // no destination alpha: it reads as 1
        auto remove_dst_alpha = [](u32 f) { return f == 6 ? 1u : f == 7 ? 0u : f; };
        src = remove_dst_alpha(src);
        dst = remove_dst_alpha(dst);
      }
      // Colour factors on the alpha channel become the matching alpha factors.
      src_a = src == 2 ? 6 : src == 3 ? 7 : src;
      dst_a = dst == 2 ? 4 : dst == 3 ? 5 : dst;
      if (dst_alpha) src_a = 1, dst_a = 0;
    }
  } else if (bits(blend, 1, 1) && bits(blend, 12, 4) == 5) {  // logic op no-op
    color_update = false;
    alpha_update = alpha_update && dst_alpha;
  }
  if (!color_update) src = 0, dst = 1;
  if (!alpha_update) src_a = 0, dst_a = 1;

  const u32 z = bp_[BP_ZMODE];
  // Depth before the pixel shader: as the game asks (zcomploc) for an alpha
  // test that depends on the pixel, and whenever the test always passes,
  // since nothing can then discard the pixel (the result is the same, and the
  // GPU can skip hidden pixels: most of a race's opaque geometry).
  const AlphaTestResult alpha_test = alpha_test_result(bp_[BP_ALPHA_COMPARE]);
  const bool early = bits(z, 0, 1) && ((bits(bp_[BP_ZCOMPARE], 6, 1) && alpha_test == AlphaTestResult::Undetermined) ||
                                       alpha_test == AlphaTestResult::Pass);
  PipelineKey k;
  k.bits = enable | (src << 1) | (dst << 4) | (src_a << 7) | (dst_a << 10) | (sub << 13) | (sub_a << 14) |
           (u32{color_update} << 15) | (u32{alpha_update} << 16) | (bits(z, 0, 1) << 17) | (bits(z, 1, 3) << 18) |
           (bits(z, 4, 1) << 21) | (u32{early} << 22);
  return k;
}

void Frontend::scissor(s32* rect) const {
  const u32 tl = bp_[BP_SCISSOR_TL], br = bp_[BP_SCISSOR_BR], off = bp_[BP_SCISSOR_OFFSET];
  const s32 x_off = static_cast<s32>(bits(off, 0, 9) << 1), y_off = static_cast<s32>(bits(off, 10, 9) << 1);
  const s32 left = std::clamp(static_cast<s32>(bits(tl, 12, 11)) - x_off, 0, static_cast<s32>(kEfbWidth));
  const s32 right = std::clamp(static_cast<s32>(bits(br, 12, 11)) - x_off + 1, 0, static_cast<s32>(kEfbWidth));
  const s32 top = std::clamp(static_cast<s32>(bits(tl, 0, 11)) - y_off, 0, static_cast<s32>(kEfbHeight));
  const s32 bottom = std::clamp(static_cast<s32>(bits(br, 0, 11)) - y_off + 1, 0, static_cast<s32>(kEfbHeight));
  rect[0] = left, rect[1] = top;
  rect[2] = std::max(0, right - left), rect[3] = std::max(0, bottom - top);
  // Into the wide EFB: a scissor over the whole width spans it.
  if (left == 0 && right == static_cast<s32>(kEfbWidth)) rect[2] = static_cast<s32>(efb_width());
  else rect[0] += static_cast<s32>(side_);
}

void Frontend::build_uniforms(PixelUniforms& u) const {
  std::memset(&u, 0, sizeof(u));
  std::memcpy(u.colors, tev_colors_, sizeof(u.colors));

  // Konst table (Dolphin's layout): 0-7 fixed fractions, 12-15 K0-K3 (rgb),
  // 16-31 single components of K0-K3 replicated (.rrrr, .gggg, .bbbb, .aaaa).
  static constexpr s32 kFractions[8] = {255, 223, 191, 159, 128, 96, 64, 32};
  for (u32 i = 0; i < 8; ++i)
    for (u32 c = 0; c < 4; ++c) u.konst[i][c] = kFractions[i];
  for (u32 k = 0; k < 4; ++k) {
    for (u32 c = 0; c < 3; ++c) u.konst[12 + k][c] = tev_konst_[k][c];
    for (u32 c = 0; c < 4; ++c)
      for (u32 j = 0; j < 4; ++j) u.konst[16 + c * 4 + k][j] = tev_konst_[k][c];
  }

  const u32 alpha = bp_[BP_ALPHA_COMPARE];
  u.alpha_ref[0] = static_cast<s32>(bits(alpha, 0, 8));
  u.alpha_ref[1] = static_cast<s32>(bits(alpha, 8, 8));

  for (u32 i = 0; i < 8; ++i) {
    u.texsize[i][0] = std::max(texsizes_[i][0], 1);
    u.texsize[i][1] = std::max(texsizes_[i][1], 1);
    u.tcscale[i][0] = static_cast<s32>(bits(bp_[BP_SU_SSIZE + 2 * i], 0, 16) + 1);
    u.tcscale[i][1] = static_cast<s32>(bits(bp_[BP_SU_TSIZE + 2 * i], 0, 16) + 1);
  }
  for (u32 i = 0; i < 2; ++i) {
    const u32 ss = bp_[BP_RAS1_SS0 + i];
    for (u32 c = 0; c < 4; ++c) u.indscale[i][c] = static_cast<s32>(bits(ss, 4 * c, 4));
  }
  for (u32 m = 0; m < 3; ++m) {
    const u32 a = bp_[BP_IND_MTXA + 3 * m], b = bp_[BP_IND_MTXB + 3 * m], c = bp_[BP_IND_MTXC + 3 * m];
    const s32 scale = static_cast<s32>(bits(a, 22, 2) | (bits(b, 22, 2) << 2) | (bits(c, 22, 1) << 4));
    const s32 row0[4] = {sbits(a, 0, 11), sbits(b, 0, 11), sbits(c, 0, 11), 17 - scale};
    const s32 row1[4] = {sbits(a, 11, 11), sbits(b, 11, 11), sbits(c, 11, 11), 17 - scale};
    std::memcpy(u.indmtx[2 * m], row0, sizeof(row0));
    std::memcpy(u.indmtx[2 * m + 1], row1, sizeof(row1));
  }

  // Fog.
  const u32 fc = bp_[BP_FOG_COLOR];
  u.fog_color[0] = static_cast<s32>(bits(fc, 16, 8));
  u.fog_color[1] = static_cast<s32>(bits(fc, 8, 8));
  u.fog_color[2] = static_cast<s32>(bits(fc, 0, 8));
  const u32 p0 = bp_[BP_FOG_PARAM0], p3 = bp_[BP_FOG_PARAM3];
  const bool nan_case = bits(p0, 11, 8) == 255 && bits(p3, 11, 8) == 255;
  constexpr float inf = std::numeric_limits<float>::infinity();
  u.fog_f[0] = nan_case ? 0.0f : fog_float(bits(p0, 19, 1), bits(p0, 11, 8), bits(p0, 0, 11));
  u.fog_f[1] = nan_case ? ((!bits(p0, 19, 1) && !bits(p3, 19, 1)) ? -inf : inf)
                        : fog_float(bits(p3, 19, 1), bits(p3, 11, 8), bits(p3, 0, 11));
  u.fog_i[1] = static_cast<s32>(bp_[BP_FOG_B_MAGNITUDE] & 0xFFFFFF);
  u.fog_i[3] = static_cast<s32>(bp_[BP_FOG_B_EXPONENT] & 0xFFFFFF);
  const u32 range = bp_[BP_FOG_RANGE];
  if (bits(range, 10, 1)) {
    const float wd = xf_.viewport_wd();
    const float center = static_cast<float>(static_cast<s32>(bits(range, 0, 10)) - 342);
    u.fog_f[2] = (center / (2.0f * wd)) * 2.0f - 1.0f;
    u.fog_f[3] = 2.0f * wd;
    for (u32 i = 0, v = 0; i < 5; ++i) {
      const u32 k = bp_[BP_FOG_RANGE + 1 + i];
      u.fog_range[v / 4][v % 4] = static_cast<float>(bits(k, 12, 12)) / 256.0f * 4.0f;
      ++v;
      u.fog_range[v / 4][v % 4] = static_cast<float>(bits(k, 0, 12)) / 256.0f * 4.0f;
      ++v;
    }
  } else {
    u.fog_f[2] = 0.0f;
    u.fog_f[3] = 1.0f;
  }

  // TEV stages and orders; the indirect stage table is indexed by indirect
  // stage and only filled for stages some TEV stage actually uses.
  const u32 genmode = bp_[BP_GENMODE];
  const u32 stages = genmode_num_tev_stages(genmode), ind_stages = genmode_num_ind_stages(genmode);
  for (u32 i = 0; i < 16; ++i) {
    u.stages[i][0] = bp_[BP_TEV_COLOR_ENV + 2 * i];
    u.stages[i][1] = bp_[BP_TEV_ALPHA_ENV + 2 * i];
    u.stages[i][2] = bp_[BP_IND_CMD + i] & 0x1FFFFF;
  }
  const u32 iref = bp_[BP_IREF];
  for (u32 i = 0; i < stages; ++i) {
    const u32 ind = bp_[BP_IND_CMD + i];
    const u32 bt = bits(ind, 0, 2);
    const bool active = bits(ind, 7, 2) != 0 || bits(ind, 9, 2) != 0;
    if (active && bt < ind_stages) u.stages[bt][3] = bits(iref, 6 * bt + 3, 3) | (bits(iref, 6 * bt, 3) << 8) | (1u << 16);
  }
  for (u32 i = 0; i < 8; ++i) {
    u.orders[i][0] = bp_[BP_TREF + i];
    u.orders[i][1] = bp_[BP_TEV_KSEL + i];
  }

  // Cull mode (bits 14-15) is handled on the CPU in assemble(); mask it out so
  // cull-only BP_GENMODE toggles share uniforms and merge draw calls.
  u.misc[0] = genmode & ~(3u << 14);
  // A test that always passes is left out of the shader (see pipeline_key).
  u.misc[1] = alpha_test_result(alpha) == AlphaTestResult::Pass ? 0 : alpha;
  u.misc[2] = p3;
  u.misc[3] = range;

  const u32 blend = bp_[BP_BLENDMODE];
  const bool rgba6 = pixel_format() == PixelFormat::RGBA6_Z24;
  u.misc2[0] = (bits(blend, 4, 1) && bits(bp_[BP_CONSTANT_ALPHA], 8, 1) && rgba6) ? (bp_[BP_CONSTANT_ALPHA] & 0x1FF) : 0;
  u.misc2[1] = 0;  // rgba6 quantisation: off (true colour, as Dolphin's default)
  u.misc2[2] = 0;  // dithering: off with true colour
  const bool logic_op = !bits(blend, 0, 1) && bits(blend, 1, 1) && bits(blend, 12, 4) != 5;
  u.misc2[3] = logic_op ? (0x10 | bits(blend, 12, 4)) : 0;
}

u32 Frontend::draw_state() {
  Frame& f = frame();
  if (!state_dirty_ && (dirty_tex_mask_ & active_tex_mask_) == 0 && !tex_used_dirty_ && state_index_ < f.states.size())
      [[likely]]
    return state_index_;
  const TickScopeTimer timer(state_ticks_);

  if (tex_used_dirty_) {
    // Texture maps the TEV (and indirect stages) read.
    const u32 genmode = bp_[BP_GENMODE];
    u8 used_mask = 0;
    for (u32 s = 0; s < genmode_num_tev_stages(genmode); ++s) {
      const u32 order = bp_[BP_TREF + s / 2] >> ((s & 1) ? 12 : 0);
      if (bits(order, 6, 1)) used_mask |= static_cast<u8>(1u << bits(order, 0, 3));
    }
    for (u32 i = 0; i < genmode_num_ind_stages(genmode); ++i)
      used_mask |= static_cast<u8>(1u << bits(bp_[BP_IREF], 6 * i, 3));
    // Newly enabled maps must be bound; newly disabled maps are cleared.
    dirty_tex_mask_ |= static_cast<u8>(used_mask & ~active_tex_mask_);
    for (u32 off = static_cast<u32>(active_tex_mask_ & ~used_mask); off; off &= off - 1) {
      const u32 m = static_cast<u32>(std::countr_zero(off));
      state_.textures[m] = {};
      texsizes_[m][0] = texsizes_[m][1] = 1;
    }
    active_tex_mask_ = used_mask;
    tex_used_dirty_ = false;
  }
  if (u32 to_bind = static_cast<u32>(active_tex_mask_ & dirty_tex_mask_)) {
    dirty_tex_mask_ &= static_cast<u8>(~to_bind);
    for (; to_bind; to_bind &= to_bind - 1) {
      const u32 m = static_cast<u32>(std::countr_zero(to_bind));
      state_.textures[m] = bind_texture(m, texsizes_[m]);
    }
  }

  state_.pipeline = pipeline_key();
  scissor(state_.scissor);
  build_uniforms(uniforms_);
  if (f.uniforms.empty() || std::memcmp(&f.uniforms.back(), &uniforms_, sizeof(uniforms_)) != 0) f.uniforms.push_back(uniforms_);
  state_.uniforms = static_cast<u32>(f.uniforms.size() - 1);
  if (f.states.empty() || !(f.states.back() == state_)) f.states.push_back(state_);
  state_index_ = static_cast<u32>(f.states.size() - 1);
  state_dirty_ = false;
  return state_index_;
}

// ---- Textures ------------------------------------------------------------------------------------

TextureBinding Frontend::bind_texture(u32 map, s32* size) {
  const TickScopeTimer timer(texture_ticks_);
  const u32 mode0 = bp_[tex_reg(BP_TX_SETMODE0, map)], mode1 = bp_[tex_reg(BP_TX_SETMODE1, map)];
  const u32 image0 = bp_[tex_reg(BP_TX_SETIMAGE0, map)], image1 = bp_[tex_reg(BP_TX_SETIMAGE1, map)];
  const u32 image3 = bp_[tex_reg(BP_TX_SETIMAGE3, map)], tlut = bp_[tex_reg(BP_TX_SETTLUT, map)];
  const u32 width = bits(image0, 0, 10) + 1, height = bits(image0, 10, 10) + 1;
  size[0] = static_cast<s32>(width);
  size[1] = static_cast<s32>(height);
  if (!is_valid_format(bits(image0, 20, 4))) return {};
  const TexFormat format = static_cast<TexFormat>(bits(image0, 20, 4));
  const u32 address = (bits(image3, 0, 24) << 5) & kPhysicalMask;

  u32 levels = 1;
  if (bits(mode0, 5, 2) != 0) {  // mipmapping on
    const u32 max_lod = (bits(mode1, 8, 8) + 0xF) / 0x10;
    levels = std::min<u32>(static_cast<u32>(std::bit_width(std::max(width, height))), max_lod + 1);
  }

  TextureBinding binding{0, mode0, mode1};
  const u32 bytes = texture_size(format, width, height, levels);
  const bool from_tmem = bits(image1, 21, 1);
  const u8* data = nullptr;
  const u32 tmem_off = from_tmem ? bits(image1, 0, 15) * 32 : 0;
  if (from_tmem) {
    if (format == TexFormat::RGBA8) {
      static bool warned = false;
      if (!warned) std::fprintf(stderr, "[gx] preloaded RGBA8 textures are not supported\n");
      warned = true;
      return binding;
    }
    if (tmem_off + bytes <= kTmemSize) data = tmem_.data() + tmem_off;
  } else {
    // Check EFB copies BEFORE hashing texture RAM (avoids hashing twice when
    // the texture format/mip count differs from the copy format).
    if (auto it = copies_.find(address); it != copies_.end() && it->second.width == width && it->second.height == height) {
      const u32 copy_bytes = texture_level_size(it->second.format, width, height);
      const u8* mem = read_(context_, address, copy_bytes);
      if (mem && memory_hash(mem, address, copy_bytes) == it->second.memory_hash) {
        it->second.last_used = frames_;
        binding.texture = it->second.handle;
        return binding;
      }
    }
    data = read_(context_, address, bytes);
  }
  if (!data) return binding;

  const u64 data_hash = from_tmem ? tmem_hash(tmem_off, bytes) : memory_hash(data, address, bytes);

  u64 key = mix(mix(mix(data_hash, address), (u64{width} << 32) | height), (u64{levels} << 8) | static_cast<u32>(format));
  const u32 tlut_offset = bits(tlut, 0, 10) << 9;
  const TlutFormat tlut_format = static_cast<TlutFormat>(bits(tlut, 10, 2));
  if (is_paletted(format)) {
    const u32 entries = palette_entries(format);
    const u32 tlut_bytes = std::min(entries * 2, kTmemSize - tlut_offset);
    key = mix(mix(key, tmem_hash(tlut_offset, tlut_bytes)), static_cast<u32>(tlut_format));
  }

  Frame& f = frame();
  if (auto it = textures_.find(key); it != textures_.end()) {
    it->second.last_used = frames_;
    binding.texture = it->second.handle;
    binding.native_lod = it->second.native_lod;
    return binding;
  }

  // Decode every level to RGBA8 into the frame's upload data.
  TextureUpload up{new_handle(), width, height, levels, f.texels.size()};
  u32 texels = 0;
  for (u32 l = 0, w = width, h = height; l < levels; ++l, w = std::max(1u, w / 2), h = std::max(1u, h / 2)) texels += w * h;
  f.texels.resize(f.texels.size() + std::size_t{texels} * 4);
  u32* out = reinterpret_cast<u32*>(f.texels.data() + up.offset);
  const u8* src = data;
  for (u32 l = 0, w = width, h = height; l < levels; ++l) {
    const u32 pw = (w + 7) & ~7u, ph = (h + 7) & ~7u;
    if (scratch_.size() < std::size_t{pw} * ph) scratch_.resize(std::size_t{pw} * ph);
    decode_texture(out, src, format, w, h, tmem_.data() + tlut_offset, tlut_format, scratch_);
    out += w * h;
    src += texture_level_size(format, w, h);
    w = std::max(1u, w / 2);
    h = std::max(1u, h / 2);
  }
  f.uploads.push_back(up);
  binding.native_lod =
      levels > 1 && fades_with_distance(reinterpret_cast<const u32*>(f.texels.data() + up.offset), width, height, levels);
  textures_.emplace(key, CachedTexture{up.handle, frames_, binding.native_lod});
  if (dumping_)
    std::fprintf(stderr, "[gx]  texture %u: %08X format %u %ux%u, %u levels%s\n", up.handle, address,
                 static_cast<u32>(format), width, height, levels, from_tmem ? " (TMEM)" : "");
  binding.texture = up.handle;
  return binding;
}

u64 Frontend::memory_hash(const u8* data, u32 address, u32 size) {
  if (memory_hashes_.size() > 16384) memory_hashes_.clear();
  MemoryHash& m = memory_hashes_[(u64{size} << 32) | address];
  if (m.frame != frames_ + 1) {
    m.hash = hash_bytes(data, size);
    m.frame = frames_ + 1;
  }
  return m.hash;
}

u64 Frontend::tmem_hash(u32 offset, u32 size) {
  if (tmem_hashes_.size() > 4096) tmem_hashes_.clear();
  MemoryHash& m = tmem_hashes_[(u64{size} << 32) | offset];
  if (m.frame != tmem_gen_) {
    m.hash = hash_bytes(tmem_.data() + offset, size);
    m.frame = tmem_gen_;
  }
  return m.hash;
}

// ---- Draws ---------------------------------------------------------------------------------------

void Frontend::draw(u8 primitive, u8 vat, u16 count, std::span<const u8> vertices, const u32* cp) {
  if (!output_ || skipping_ || count == 0) return;
  DrawTimer timer(draw_ticks_, transform_ticks_, (draw_sample_++ & DrawTimer::kSampleMask) == 0);
  Frame& f = frame();

  const u32 state = draw_state();
  const s32* sc = f.states[state].scissor;
  if (sc[2] == 0 || sc[3] == 0) return;

  loader_.setup(cp, vat, ram_, ram_size_);
  const u32 stride = loader_.size();
  if (std::size_t{stride} * count > vertices.size()) return;

  const u32 cull = genmode_cull_mode(bp_[BP_GENMODE]);
  if (cull == 3 && primitive <= 4 && !dumping_ && !loader_.has_normal()) {
    vertices_pending_ += count;
    if (++draws_since_flush_ >= 4096) flush_stats();
    return;
  }

  const u32 off = bp_[BP_SCISSOR_OFFSET];
  const Viewport vp{xf_.viewport_wd(),
                    xf_.viewport_ht(),
                    xf_.viewport_zrange(),
                    xf_.viewport_farz(),
                    xf_.viewport_x() - static_cast<float>(bits(off, 0, 9) << 1) + static_cast<float>(side_),
                    xf_.viewport_y() - static_cast<float>(bits(off, 10, 9) << 1),
                    static_cast<float>(efb_width())};

  const u32 base = static_cast<u32>(f.vertices.size());
  f.vertices.resize(base + count);
  const bool need_clip = (cull == 1 || cull == 2) && primitive <= 4;
  const std::size_t padded = std::size_t{count} + 4;
  if (need_clip && clip_x_.size() < padded) {
    clip_x_.resize(padded);
    clip_y_.resize(padded);
    clip_w_.resize(padded);
  }
  if (skip_.size() < padded) skip_.resize(padded);
  const u32 mia = xf_.reg(XF_MATRIX_INDEX_A), mib = xf_.reg(XF_MATRIX_INDEX_B);
  timer.transform_starts();
  vertices_pending_ += count;
  xf_.prepare();
  bool any_skip = false;

  const u32 load_mode = (!generic_vertices_ && xf_.fast_unlit_tex1()) ? loader_.fast_common_layout() : 0u;
  if (load_mode >= 1) {
      // Fused 4-wide SIMD loader + unlit transform + viewport: in-register
      // big-endian float3/float2 loads + 4x4 transpose eliminate stack
      // store-forwarding stalls; packed 4-float row vectors keep all constants
      // in registers; each Vertex is written with 7 SIMD stores + 1 u64 color store.
      const u8* __restrict const ram = loader_.fast_ram_ptr();
      const u32 ram_size = loader_.fast_ram_size_v();
      const u32 pos_base = loader_.fast_pos_base(), pos_stride = loader_.fast_pos_stride();
      const u32 col_base = loader_.fast_color_base(), col_stride = loader_.fast_color_stride();
      const u32 tex_base = loader_.fast_tex_base(), tex_stride = loader_.fast_tex_stride();
      const float* __restrict const m = xf_.fast_matrix_row(bits(mia, 0, 6));
      const float* __restrict const tm = xf_.fast_matrix_row(bits(mia, 6, 6));
      const float* __restrict const pp = xf_.fast_proj();
      const float* __restrict const post = xf_.fast_post_row();
      const bool src_pos = xf_.fast_src_pos(), dual = xf_.fast_dual_tex(), post_norm = xf_.fast_post_normalize();
      const u32 ncolors = std::min(xf_.fast_num_colors(), 2u);
      const bool c0_from = xf_.fast_color_from_vertex(0), a0_from = xf_.fast_alpha_from_vertex(0);
      const bool c1_from = xf_.fast_color_from_vertex(1), a1_from = xf_.fast_alpha_from_vertex(1);
      const u32 mat0 = xf_.fast_material_packed(0), mat1 = xf_.fast_material_packed(1);
      const u32 col0_vtx_mask =
          (ncolors >= 1) ? ((c0_from ? 0x00FFFFFFu : 0u) | (a0_from ? 0xFF000000u : 0u)) : 0u;
      const u32 col0_const = (ncolors >= 1) ? (mat0 & ~col0_vtx_mask) : 0u;
      const u32 col1_vtx_mask = (c1_from ? 0x00FFFFFFu : 0u) | (a1_from ? 0xFF000000u : 0u);
      const u32 col1_const = (ncolors >= 2) ? ((mat1 & ~col1_vtx_mask) | col1_vtx_mask) : 0u;
      const bool need_col = col0_vtx_mask != 0;

      const Simd4f mr0 = Simd4f::load(m), mr1 = Simd4f::load(m + 4), mr2 = Simd4f::load(m + 8);
      const Simd4f pr0 = Simd4f::load(pp);
      const Simd4f pr1 = Simd4f::make(pp[4], pp[5], 1.0f - 1e-7f, 0.0f);
      const Simd4f tr0 = Simd4f::load(tm), tr1 = Simd4f::load(tm + 4);
      const Simd4f vpr0 = Simd4f::make(vp.wd, vp.ht, vp.zrange, vp.farz);
      const Simd4f vpr1 = Simd4f::make(vp.x0, vp.y0, inv_efb_width_, 2.0f / kEfbHeight);
      const Simd4f vzs = Simd4f::splat(1.0f / 16777216.0f);
      const Simd4f vzero = Simd4f::splat(0.0f), vone = Simd4f::splat(1.0f), vhalf = Simd4f::splat(0.5f);
      const DefaultTexFiller def_tex;
      const u8* __restrict const vdata = vertices.data();
      Vertex* __restrict const vout_base = f.vertices.data() + base;
      float* __restrict const cx_ptr = need_clip ? clip_x_.data() : nullptr;
      float* __restrict const cy_ptr = need_clip ? clip_y_.data() : nullptr;
      float* __restrict const cw_ptr = need_clip ? clip_w_.data() : nullptr;
      u8* __restrict const sk_ptr = skip_.data();

      auto run_fused = [&](auto cm_tag, auto has_tex_tag, auto dual_tag) GX_LAMBDA_INLINE {
        constexpr int CM = decltype(cm_tag)::value;
        constexpr bool HAS_TEX = decltype(has_tex_tag)::value;
        constexpr int DUAL = decltype(dual_tag)::value;
        Simd4f qr0{}, qr1{}, qr2{};
        if constexpr (DUAL != 0) {
          qr0 = Simd4f::load(post);
          qr1 = Simd4f::load(post + 4);
          qr2 = Simd4f::load(post + 8);
        }

        auto process_chunk = [&](u32 i, auto full4_tag, u32 n) GX_LAMBDA_INLINE {
          constexpr bool FULL4 = decltype(full4_tag)::value;
          Simd4f p_in[4];
          u64 uv_raw[4] = {0, 0, 0, 0};
          u32 cols0[4];
          u8 sks[4] = {0, 0, 0, 0};
          const u32 lim = FULL4 ? 4u : n;
          for (u32 k = 0; k < lim; ++k) {
            const u8* src = vdata + std::size_t{i + k} * stride;
            const u16 pi = be16(src);
            src += 2;
            u8 sk = pi == 0xFFFF ? 1u : 0u;
            const u32 pa = (pos_base + u32{pi} * pos_stride) & 0x1FFFFFFF;
            if (u64{pa} + 12 <= ram_size) [[likely]] {
              p_in[k] = Simd4f::load_be_f3(ram + pa);
            } else {
              p_in[k] = vzero;
              sk = 1;
            }
            sks[k] = sk;
            any_skip = any_skip || (sk != 0);

            u32 vcol0 = 0xFFFFFFFFu;
            if constexpr (CM == 2) {
              if (need_col) std::memcpy(&vcol0, src, 4);
              src += 4;
            } else if constexpr (CM == 3) {
              const u16 ci = be16(src);
              src += 2;
              if (need_col) {
                const u32 ca = (col_base + u32{ci} * col_stride) & 0x1FFFFFFF;
                if (u64{ca} + 4 <= ram_size) [[likely]] std::memcpy(&vcol0, ram + ca, 4);
              }
            }
            cols0[k] = col0_const | (vcol0 & col0_vtx_mask);

            if constexpr (HAS_TEX) {
              const u16 ti = be16(src);
              if (!src_pos) {
                const u32 ta = (tex_base + u32{ti} * tex_stride) & 0x1FFFFFFF;
                if (u64{ta} + 8 <= ram_size) [[likely]] std::memcpy(&uv_raw[k], ram + ta, 8);
              }
            }
          }
          if constexpr (!FULL4) {
            for (u32 k = lim; k < 4; ++k) {
              p_in[k] = p_in[0];
              uv_raw[k] = uv_raw[0];
            }
          }

          Simd4f::transpose4(p_in[0], p_in[1], p_in[2], p_in[3]);
          const Simd4f x = p_in[0], y = p_in[1], z = p_in[2];
          const Simd4f vx = Simd4f::add(
              Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(x, mr0), Simd4f::mul_lane<1>(y, mr0)),
                          Simd4f::mul_lane<2>(z, mr0)),
              Simd4f::dup_lane<3>(mr0));
          const Simd4f vy = Simd4f::add(
              Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(x, mr1), Simd4f::mul_lane<1>(y, mr1)),
                          Simd4f::mul_lane<2>(z, mr1)),
              Simd4f::dup_lane<3>(mr1));
          const Simd4f vz = Simd4f::add(
              Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(x, mr2), Simd4f::mul_lane<1>(y, mr2)),
                          Simd4f::mul_lane<2>(z, mr2)),
              Simd4f::dup_lane<3>(mr2));

          const Simd4f c0 = Simd4f::add(Simd4f::mul_lane<0>(vx, pr0), Simd4f::mul_lane<1>(vz, pr0));
          const Simd4f c1 = Simd4f::add(Simd4f::mul_lane<2>(vy, pr0), Simd4f::mul_lane<3>(vz, pr0));
          const Simd4f c2 = Simd4f::mul_lane<2>(Simd4f::add(Simd4f::mul_lane<0>(vz, pr1), Simd4f::dup_lane<1>(pr1)), pr1);
          const Simd4f c3 = Simd4f::neg(vz);

          if (need_clip) {
            c0.store(cx_ptr + i);
            c1.store(cy_ptr + i);
            c3.store(cw_ptr + i);
          }

          Simd4f ox = Simd4f::sub(
              Simd4f::mul_lane<2>(Simd4f::add(Simd4f::mul_lane<0>(c0, vpr0), Simd4f::mul_lane<0>(c3, vpr1)), vpr1), c3);
          Simd4f oy = Simd4f::sub(
              c3, Simd4f::mul_lane<3>(Simd4f::add(Simd4f::mul_lane<1>(c1, vpr0), Simd4f::mul_lane<1>(c3, vpr1)), vpr1));
          Simd4f oz = Simd4f::mul(Simd4f::add(Simd4f::mul_lane<2>(c2, vpr0), Simd4f::mul_lane<3>(c3, vpr0)), vzs);
          Simd4f ow = c3;
          Simd4f::transpose4(ox, oy, oz, ow);

          Simd4f sx, sy;
          if (src_pos) {
            sx = simd_replace_nan_one(x);
            sy = simd_replace_nan_one(y);
          } else if constexpr (HAS_TEX) {
            Simd4f tu, tv;
            Simd4f::load_be_f2_4(uv_raw[0], uv_raw[1], uv_raw[2], uv_raw[3], tu, tv);
            sx = simd_replace_nan_one(tu);
            sy = simd_replace_nan_one(tv);
          } else {
            sx = vzero;
            sy = vzero;
          }
          Simd4f dx = Simd4f::add(
              Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(sx, tr0), Simd4f::mul_lane<1>(sy, tr0)),
                          Simd4f::dup_lane<2>(tr0)),
              Simd4f::dup_lane<3>(tr0));
          Simd4f dy = Simd4f::add(
              Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(sx, tr1), Simd4f::mul_lane<1>(sy, tr1)),
                          Simd4f::dup_lane<2>(tr1)),
              Simd4f::dup_lane<3>(tr1));
          Simd4f dz = vone;
          if constexpr (DUAL != 0) {
            if constexpr (DUAL == 2) {
              const Simd4f len = Simd4f::sqrt(
                  Simd4f::add(Simd4f::add(Simd4f::mul(dx, dx), Simd4f::mul(dy, dy)), Simd4f::mul(dz, dz)));
              const Simd4m nz = Simd4f::cmpneq(len, vzero);
              dx = Simd4f::select(nz, Simd4f::div(dx, len), dx);
              dy = Simd4f::select(nz, Simd4f::div(dy, len), dy);
              dz = Simd4f::select(nz, Simd4f::div(dz, len), dz);
            }
            const Simd4f qx = Simd4f::add(
                Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(dx, qr0), Simd4f::mul_lane<1>(dy, qr0)),
                            Simd4f::mul_lane<2>(dz, qr0)),
                Simd4f::dup_lane<3>(qr0));
            const Simd4f qy = Simd4f::add(
                Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(dx, qr1), Simd4f::mul_lane<1>(dy, qr1)),
                            Simd4f::mul_lane<2>(dz, qr1)),
                Simd4f::dup_lane<3>(qr1));
            const Simd4f qz = Simd4f::add(
                Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(dx, qr2), Simd4f::mul_lane<1>(dy, qr2)),
                            Simd4f::mul_lane<2>(dz, qr2)),
                Simd4f::dup_lane<3>(qr2));
            const Simd4m z0 = Simd4f::cmpeq(qz, vzero);
            dx = Simd4f::select(z0, simd_clamp_m1_1(Simd4f::mul(qx, vhalf)), qx);
            dy = Simd4f::select(z0, simd_clamp_m1_1(Simd4f::mul(qy, vhalf)), qy);
            dz = qz;
          }

          Simd4f t0 = dx, t1 = dy, t2 = dz, t3 = vzero;
          Simd4f::transpose4(t0, t1, t2, t3);
          const Simd4f opos[4] = {ox, oy, oz, ow};
          const Simd4f otex[4] = {t0, t1, t2, t3};
          if constexpr (FULL4) {
            std::memcpy(sk_ptr + i, sks, 4);
            for (u32 k = 0; k < 4; ++k) {
              Vertex& v = vout_base[i + k];
              opos[k].store(v.pos);
              v.color[0] = cols0[k];
              v.color[1] = col1_const;
              def_tex.fill_from_1_after_tex0(&v.tex[0][0], otex[k]);
            }
          } else {
            for (u32 k = 0; k < lim; ++k) {
              sk_ptr[i + k] = sks[k];
              Vertex& v = vout_base[i + k];
              opos[k].store(v.pos);
              v.color[0] = cols0[k];
              v.color[1] = col1_const;
              def_tex.fill_from_1_after_tex0(&v.tex[0][0], otex[k]);
            }
          }
        };

        u32 i = 0;
        for (; i + 4 <= count; i += 4) process_chunk(i, std::true_type{}, 4);
        if (i < count) process_chunk(i, std::false_type{}, count - i);
      };

      auto dispatch_dual = [&](auto cm_tag, auto has_tex_tag) GX_LAMBDA_INLINE {
        if (!dual) run_fused(cm_tag, has_tex_tag, std::integral_constant<int, 0>{});
        else if (!post_norm) run_fused(cm_tag, has_tex_tag, std::integral_constant<int, 1>{});
        else run_fused(cm_tag, has_tex_tag, std::integral_constant<int, 2>{});
      };
      const u32 cm = load_mode & 3u;
      if (load_mode & 4u) {
        if (cm == 1) dispatch_dual(std::integral_constant<int, 1>{}, std::true_type{});
        else if (cm == 2) dispatch_dual(std::integral_constant<int, 2>{}, std::true_type{});
        else dispatch_dual(std::integral_constant<int, 3>{}, std::true_type{});
      } else {
        if (cm == 1) dispatch_dual(std::integral_constant<int, 1>{}, std::false_type{});
        else if (cm == 2) dispatch_dual(std::integral_constant<int, 2>{}, std::false_type{});
        else dispatch_dual(std::integral_constant<int, 3>{}, std::false_type{});
      }
  } else if (!generic_vertices_ && xf_.fast_unlit_ok() && loader_.fast_unlit_indexed_layout()) {
    // Broader 4-wide SIMD unlit path: covers INDEX8/INDEX16 positions, colours,
    // and texcoords, plus 0..2 regular texgens (pos/tex0/tex1, abc1/stq/dual).
    const u8* __restrict const ram = loader_.fast_ram_ptr();
    const u32 ram_size = loader_.fast_ram_size_v();
    const u32 pos_base = loader_.fast_pos_base(), pos_stride = loader_.fast_pos_stride();
    const bool pos16 = loader_.fast_pos_type() == 3;
    const u32 col_base = loader_.fast_color_base(), col_stride = loader_.fast_color_stride();
    const u32 col_type = loader_.fast_color_type();
    const u32 col_idx_bytes = col_type == 2 ? 1u : col_type == 3 ? 2u : 0u;
    const u32 num_vtex = loader_.fast_num_tex();
    const u32 tex_base = loader_.fast_tex_base(), tex_stride = loader_.fast_tex_stride();
    const bool tex0_16 = num_vtex >= 1 && loader_.fast_tex_type(0) == 3;
    const u32 tex1_base = loader_.fast_tex1_base(), tex1_stride = loader_.fast_tex1_stride();
    const bool tex1_16 = num_vtex >= 2 && loader_.fast_tex_type(1) == 3;
    const float* __restrict const m = xf_.fast_matrix_row(bits(mia, 0, 6));
    const float* __restrict const pp = xf_.fast_proj();
    const u32 ncolors = std::min(xf_.fast_num_colors(), 2u);
    const u32 ntex = xf_.fast_lit_ntexgens();
    const bool dual = xf_.fast_dual_tex();
    const bool c0_from = xf_.fast_color_from_vertex(0), a0_from = xf_.fast_alpha_from_vertex(0);
    const bool c1_from = xf_.fast_color_from_vertex(1), a1_from = xf_.fast_alpha_from_vertex(1);
    const u32 mat0 = xf_.fast_material_packed(0), mat1 = xf_.fast_material_packed(1);
    const u32 col0_vtx_mask =
        (ncolors >= 1) ? ((c0_from ? 0x00FFFFFFu : 0u) | (a0_from ? 0xFF000000u : 0u)) : 0u;
    const u32 col0_const = (ncolors >= 1) ? (mat0 & ~col0_vtx_mask) : 0u;
    const u32 col1_vtx_mask = (c1_from ? 0x00FFFFFFu : 0u) | (a1_from ? 0xFF000000u : 0u);
    const u32 col1_const = (ncolors >= 2) ? ((mat1 & ~col1_vtx_mask) | col1_vtx_mask) : 0u;
    const bool need_col = col0_vtx_mask != 0;

    u32 tg_src[2] = {0, 0};
    bool tg_abc1[2] = {false, false}, tg_stq[2] = {false, false}, tg_post_norm[2] = {false, false};
    Simd4f tg_t0[2]{}, tg_t1[2]{}, tg_t2[2]{}, tg_q0[2]{}, tg_q1[2]{}, tg_q2[2]{};
    const float* tg_mat[2] = {xf_.fast_matrix_row(bits(mia, 6, 6)), xf_.fast_matrix_row(bits(mia, 12, 6))};
    for (u32 ti = 0; ti < ntex; ++ti) {
      tg_src[ti] = xf_.fast_tg_source(ti);
      tg_abc1[ti] = xf_.fast_tg_abc1(ti);
      tg_stq[ti] = xf_.fast_tg_stq(ti);
      tg_post_norm[ti] = xf_.fast_tg_post_norm(ti);
      tg_t0[ti] = Simd4f::load(tg_mat[ti]);
      tg_t1[ti] = Simd4f::load(tg_mat[ti] + 4);
      if (tg_stq[ti]) tg_t2[ti] = Simd4f::load(tg_mat[ti] + 8);
      if (dual) {
        const float* pm = xf_.fast_tg_post_row(ti);
        tg_q0[ti] = Simd4f::load(pm);
        tg_q1[ti] = Simd4f::load(pm + 4);
        tg_q2[ti] = Simd4f::load(pm + 8);
      }
    }

    const Simd4f mr0 = Simd4f::load(m), mr1 = Simd4f::load(m + 4), mr2 = Simd4f::load(m + 8);
    const Simd4f pr0 = Simd4f::load(pp);
    const Simd4f pr1 = Simd4f::make(pp[4], pp[5], 1.0f - 1e-7f, 0.0f);
    const Simd4f vpr0 = Simd4f::make(vp.wd, vp.ht, vp.zrange, vp.farz);
    const Simd4f vpr1 = Simd4f::make(vp.x0, vp.y0, inv_efb_width_, 2.0f / kEfbHeight);
    const Simd4f vzs = Simd4f::splat(1.0f / 16777216.0f);
    const Simd4f vzero = Simd4f::splat(0.0f), vone = Simd4f::splat(1.0f), vhalf = Simd4f::splat(0.5f);
    const DefaultTexFiller def_tex;
    const u8* __restrict const vdata = vertices.data();
    Vertex* __restrict const vout_base = f.vertices.data() + base;
    float* __restrict const cx_ptr = need_clip ? clip_x_.data() : nullptr;
    float* __restrict const cy_ptr = need_clip ? clip_y_.data() : nullptr;
    float* __restrict const cw_ptr = need_clip ? clip_w_.data() : nullptr;
    u8* __restrict const sk_ptr = skip_.data();

    auto eval_unlit_tg4 = [&](u32 idx, Simd4f x, Simd4f y, Simd4f z, Simd4f u0, Simd4f v0, Simd4f u1, Simd4f v1,
                              Simd4f& odx, Simd4f& ody, Simd4f& odz) GX_LAMBDA_INLINE {
      const u32 src = tg_src[idx];
      Simd4f sx, sy, sz;
      if (src == 5) {
        sx = u0, sy = v0, sz = vone;
      } else if (src == 6) {
        sx = u1, sy = v1, sz = vone;
      } else {
        sx = x, sy = y, sz = z;
      }
      sx = simd_replace_nan_one(sx);
      sy = simd_replace_nan_one(sy);
      sz = tg_abc1[idx] ? simd_replace_nan_one(sz) : vone;
      const Simd4f t0 = tg_t0[idx], t1 = tg_t1[idx];
      Simd4f dx = Simd4f::add(
          Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(sx, t0), Simd4f::mul_lane<1>(sy, t0)),
                      Simd4f::mul_lane<2>(sz, t0)),
          Simd4f::dup_lane<3>(t0));
      Simd4f dy = Simd4f::add(
          Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(sx, t1), Simd4f::mul_lane<1>(sy, t1)),
                      Simd4f::mul_lane<2>(sz, t1)),
          Simd4f::dup_lane<3>(t1));
      Simd4f dz = vone;
      if (tg_stq[idx]) {
        const Simd4f t2 = tg_t2[idx];
        dz = Simd4f::add(
            Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(sx, t2), Simd4f::mul_lane<1>(sy, t2)),
                        Simd4f::mul_lane<2>(sz, t2)),
            Simd4f::dup_lane<3>(t2));
      }
      if (dual) {
        if (tg_post_norm[idx]) {
          const Simd4f len = Simd4f::sqrt(
              Simd4f::add(Simd4f::add(Simd4f::mul(dx, dx), Simd4f::mul(dy, dy)), Simd4f::mul(dz, dz)));
          const Simd4m nzm = Simd4f::cmpneq(len, vzero);
          dx = Simd4f::select(nzm, Simd4f::div(dx, len), dx);
          dy = Simd4f::select(nzm, Simd4f::div(dy, len), dy);
          dz = Simd4f::select(nzm, Simd4f::div(dz, len), dz);
        }
        const Simd4f q0 = tg_q0[idx], q1 = tg_q1[idx], q2 = tg_q2[idx];
        const Simd4f qx = Simd4f::add(
            Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(dx, q0), Simd4f::mul_lane<1>(dy, q0)),
                        Simd4f::mul_lane<2>(dz, q0)),
            Simd4f::dup_lane<3>(q0));
        const Simd4f qy = Simd4f::add(
            Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(dx, q1), Simd4f::mul_lane<1>(dy, q1)),
                        Simd4f::mul_lane<2>(dz, q1)),
            Simd4f::dup_lane<3>(q1));
        const Simd4f qz = Simd4f::add(
            Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(dx, q2), Simd4f::mul_lane<1>(dy, q2)),
                        Simd4f::mul_lane<2>(dz, q2)),
            Simd4f::dup_lane<3>(q2));
        dx = qx, dy = qy, dz = qz;
      }
      if (dual || tg_stq[idx]) {
        const Simd4m z0 = Simd4f::cmpeq(dz, vzero);
        dx = Simd4f::select(z0, simd_clamp_m1_1(Simd4f::mul(dx, vhalf)), dx);
        dy = Simd4f::select(z0, simd_clamp_m1_1(Simd4f::mul(dy, vhalf)), dy);
      }
      odx = dx, ody = dy, odz = dz;
    };

    auto process_gen_unlit_chunk = [&](u32 i, auto full4_tag, u32 n) GX_LAMBDA_INLINE {
      constexpr bool FULL4 = decltype(full4_tag)::value;
      const u32 lim = FULL4 ? 4u : n;
      Simd4f p_in[4];
      u64 uv0_raw[4] = {0, 0, 0, 0}, uv1_raw[4] = {0, 0, 0, 0};
      u32 cols0[4];
      u8 sks[4] = {0, 0, 0, 0};

      for (u32 k = 0; k < lim; ++k) {
        const u8* src = vdata + std::size_t{i + k} * stride;
        u32 pi;
        u8 sk;
        if (pos16) {
          pi = be16(src);
          src += 2;
          sk = pi == 0xFFFFu ? 1u : 0u;
        } else {
          pi = *src++;
          sk = pi == 0xFFu ? 1u : 0u;
        }
        const u32 pa = (pos_base + pi * pos_stride) & 0x1FFFFFFF;
        if (u64{pa} + 12 <= ram_size) [[likely]] {
          p_in[k] = Simd4f::load_be_f3(ram + pa);
        } else {
          p_in[k] = vzero;
          sk = 1;
        }
        sks[k] = sk;
        any_skip = any_skip || (sk != 0);

        u32 vcol0 = 0xFFFFFFFFu;
        if (col_type == 1) {
          if (need_col) std::memcpy(&vcol0, src, 4);
          src += 4;
        } else if (col_type >= 2) {
          const u32 ci = col_type == 2 ? *src : be16(src);
          src += col_idx_bytes;
          if (need_col) {
            const u32 ca = (col_base + ci * col_stride) & 0x1FFFFFFF;
            if (u64{ca} + 4 <= ram_size) [[likely]] std::memcpy(&vcol0, ram + ca, 4);
          }
        }
        cols0[k] = col0_const | (vcol0 & col0_vtx_mask);

        if (num_vtex >= 1) {
          const u32 ti = tex0_16 ? be16(src) : *src;
          src += tex0_16 ? 2 : 1;
          const u32 ta = (tex_base + ti * tex_stride) & 0x1FFFFFFF;
          if (u64{ta} + 8 <= ram_size) [[likely]] std::memcpy(&uv0_raw[k], ram + ta, 8);
        }
        if (num_vtex >= 2) {
          const u32 ti = tex1_16 ? be16(src) : *src;
          src += tex1_16 ? 2 : 1;
          const u32 ta = (tex1_base + ti * tex1_stride) & 0x1FFFFFFF;
          if (u64{ta} + 8 <= ram_size) [[likely]] std::memcpy(&uv1_raw[k], ram + ta, 8);
        }
      }
      if constexpr (!FULL4) {
        for (u32 k = lim; k < 4; ++k) {
          p_in[k] = p_in[0];
          uv0_raw[k] = uv0_raw[0];
          uv1_raw[k] = uv1_raw[0];
        }
      }

      Simd4f::transpose4(p_in[0], p_in[1], p_in[2], p_in[3]);
      const Simd4f x = p_in[0], y = p_in[1], z = p_in[2];
      const Simd4f vx = Simd4f::add(
          Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(x, mr0), Simd4f::mul_lane<1>(y, mr0)),
                      Simd4f::mul_lane<2>(z, mr0)),
          Simd4f::dup_lane<3>(mr0));
      const Simd4f vy = Simd4f::add(
          Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(x, mr1), Simd4f::mul_lane<1>(y, mr1)),
                      Simd4f::mul_lane<2>(z, mr1)),
          Simd4f::dup_lane<3>(mr1));
      const Simd4f vz = Simd4f::add(
          Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(x, mr2), Simd4f::mul_lane<1>(y, mr2)),
                      Simd4f::mul_lane<2>(z, mr2)),
          Simd4f::dup_lane<3>(mr2));

      const Simd4f c0 = Simd4f::add(Simd4f::mul_lane<0>(vx, pr0), Simd4f::mul_lane<1>(vz, pr0));
      const Simd4f c1 = Simd4f::add(Simd4f::mul_lane<2>(vy, pr0), Simd4f::mul_lane<3>(vz, pr0));
      const Simd4f c2 = Simd4f::mul_lane<2>(Simd4f::add(Simd4f::mul_lane<0>(vz, pr1), Simd4f::dup_lane<1>(pr1)), pr1);
      const Simd4f c3 = Simd4f::neg(vz);

      if (need_clip) {
        c0.store(cx_ptr + i);
        c1.store(cy_ptr + i);
        c3.store(cw_ptr + i);
      }

      Simd4f ox = Simd4f::sub(
          Simd4f::mul_lane<2>(Simd4f::add(Simd4f::mul_lane<0>(c0, vpr0), Simd4f::mul_lane<0>(c3, vpr1)), vpr1), c3);
      Simd4f oy = Simd4f::sub(
          c3, Simd4f::mul_lane<3>(Simd4f::add(Simd4f::mul_lane<1>(c1, vpr0), Simd4f::mul_lane<1>(c3, vpr1)), vpr1));
      Simd4f oz = Simd4f::mul(Simd4f::add(Simd4f::mul_lane<2>(c2, vpr0), Simd4f::mul_lane<3>(c3, vpr0)), vzs);
      Simd4f ow = c3;
      Simd4f::transpose4(ox, oy, oz, ow);
      const Simd4f opos[4] = {ox, oy, oz, ow};

      if constexpr (FULL4) std::memcpy(sk_ptr + i, sks, 4);
      else for (u32 k = 0; k < lim; ++k) sk_ptr[i + k] = sks[k];

      if (ntex == 0) {
        for (u32 k = 0; k < lim; ++k) {
          Vertex& v = vout_base[i + k];
          opos[k].store(v.pos);
          v.color[0] = cols0[k];
          v.color[1] = col1_const;
          def_tex.fill_from_0(&v.tex[0][0]);
        }
      } else {
        Simd4f vu0 = vzero, vv0 = vzero, vu1 = vzero, vv1 = vzero;
        if (num_vtex >= 1) Simd4f::load_be_f2_4(uv0_raw[0], uv0_raw[1], uv0_raw[2], uv0_raw[3], vu0, vv0);
        if (num_vtex >= 2) Simd4f::load_be_f2_4(uv1_raw[0], uv1_raw[1], uv1_raw[2], uv1_raw[3], vu1, vv1);
        if (ntex == 1) {
          Simd4f t0x, t0y, t0z, t0w = vzero;
          eval_unlit_tg4(0, x, y, z, vu0, vv0, vu1, vv1, t0x, t0y, t0z);
          Simd4f::transpose4(t0x, t0y, t0z, t0w);
          const Simd4f otex0[4] = {t0x, t0y, t0z, t0w};
          for (u32 k = 0; k < lim; ++k) {
            Vertex& v = vout_base[i + k];
            opos[k].store(v.pos);
            v.color[0] = cols0[k];
            v.color[1] = col1_const;
            def_tex.fill_from_1_after_tex0(&v.tex[0][0], otex0[k]);
          }
        } else {
          Simd4f t0x, t0y, t0z, t1x, t1y, t1z;
          eval_unlit_tg4(0, x, y, z, vu0, vv0, vu1, vv1, t0x, t0y, t0z);
          eval_unlit_tg4(1, x, y, z, vu0, vv0, vu1, vv1, t1x, t1y, t1z);
          Simd4f r0 = t0x, r1 = t0y, r2 = t0z, r3 = t1x;
          Simd4f::transpose4(r0, r1, r2, r3);
          const Simd4f ot0[4] = {r0, r1, r2, r3};
          alignas(16) float s1y[4], s1z[4];
          t1y.store(s1y);
          t1z.store(s1z);
          for (u32 k = 0; k < lim; ++k) {
            Vertex& v = vout_base[i + k];
            opos[k].store(v.pos);
            v.color[0] = cols0[k];
            v.color[1] = col1_const;
            ot0[k].store(&v.tex[0][0]);
            v.tex[1][1] = s1y[k];
            v.tex[1][2] = s1z[k];
            def_tex.fill_from_2(&v.tex[2][0]);
          }
        }
      }
    };

    u32 i = 0;
    for (; i + 4 <= count; i += 4) process_gen_unlit_chunk(i, std::true_type{}, 4);
    if (i < count) process_gen_unlit_chunk(i, std::false_type{}, count - i);
  } else if (!generic_vertices_ && xf_.fast_unlit_tex1()) {
    loader_.begin(mia, mib, input_);
    const DefaultTexFiller def_tex;
    for (u32 i = 0; i < count; ++i) {
      loader_.load(vertices.data() + std::size_t{i} * stride, input_);
      float clip[4], tex[3];
      u32 color[2];
      xf_.transform_unlit_tex1(input_, clip, color, tex);
      Vertex& v = f.vertices[base + i];
      vp.apply(clip, v.pos);
      v.color[0] = color[0];
      v.color[1] = color[1];
      v.tex[0][0] = tex[0], v.tex[0][1] = tex[1], v.tex[0][2] = tex[2];
      def_tex.fill_from_1(&v.tex[1][0]);
      if (need_clip) clip_x_[i] = clip[0], clip_y_[i] = clip[1], clip_w_[i] = clip[3];
      skip_[i] = input_.skip;
      any_skip = any_skip || input_.skip;
    }
  } else if (!generic_vertices_ && xf_.fast_lit_ok() && loader_.fast_lit_layout()) {
    // Fused 4-wide SIMD lit transform: packed 4-float row registers + compact
    // light descriptors keep register pressure low on both NEON and SSE2.
    const u8* const ram = loader_.fast_ram_ptr();
    const u32 ram_size = loader_.fast_ram_size_v();
    const u32 pos_base = loader_.fast_pos_base(), pos_stride = loader_.fast_pos_stride();
    const bool pos16 = loader_.fast_pos_type() == 3;
    const u32 norm_base = loader_.fast_norm_base(), norm_stride = loader_.fast_norm_stride();
    const bool norm16 = loader_.fast_norm_type() == 3;
    const u32 norm_fmt = loader_.fast_norm_format();  // 1: s8, 3: s16, >=4: f32
    const u32 col_base = loader_.fast_color_base(), col_stride = loader_.fast_color_stride();
    const u32 col_type = loader_.fast_color_type();
    const u32 num_vtex = loader_.fast_num_tex();
    const u32 tex_base = loader_.fast_tex_base(), tex_stride = loader_.fast_tex_stride();
    const bool tex0_16 = num_vtex >= 1 && loader_.fast_tex_type(0) == 3;
    const u32 tex1_base = loader_.fast_tex1_base(), tex1_stride = loader_.fast_tex1_stride();
    const bool tex1_16 = num_vtex >= 2 && loader_.fast_tex_type(1) == 3;
    const u32 posmtx = bits(mia, 0, 6);
    const float* const m = xf_.fast_matrix_row(posmtx);
    const float* const nm = xf_.fast_normal_matrix(posmtx);
    const float* const pp = xf_.fast_proj();
    const u32 ncolors = xf_.fast_lit_ncolors();
    const u32 ntex = xf_.fast_lit_ntexgens();
    const bool dual = xf_.fast_dual_tex();

    u32 tg_src[2] = {0, 0};
    bool tg_abc1[2] = {false, false}, tg_stq[2] = {false, false}, tg_post_norm[2] = {false, false};
    Simd4f tg_t0[2]{}, tg_t1[2]{}, tg_t2[2]{}, tg_q0[2]{}, tg_q1[2]{}, tg_q2[2]{};
    const float* tg_mat[2] = {xf_.fast_matrix_row(bits(mia, 6, 6)), xf_.fast_matrix_row(bits(mia, 12, 6))};
    for (u32 i = 0; i < ntex; ++i) {
      tg_src[i] = xf_.fast_tg_source(i);
      tg_abc1[i] = xf_.fast_tg_abc1(i);
      tg_stq[i] = xf_.fast_tg_stq(i);
      tg_post_norm[i] = xf_.fast_tg_post_norm(i);
      tg_t0[i] = Simd4f::load(tg_mat[i]);
      tg_t1[i] = Simd4f::load(tg_mat[i] + 4);
      if (tg_stq[i]) tg_t2[i] = Simd4f::load(tg_mat[i] + 8);
      if (dual) {
        const float* pm = xf_.fast_tg_post_row(i);
        tg_q0[i] = Simd4f::load(pm);
        tg_q1[i] = Simd4f::load(pm + 4);
        tg_q2[i] = Simd4f::load(pm + 8);
      }
    }

    struct PreLight {
      Simd4f lc, lp, ld, lca, lda, ldn;
    };
    struct PreChannel {
      bool lighting, from_v, alpha_v, amb_v;
      u32 diff, att;
      u32 mat, amb;
      Simd4f amb_rgb;
      u32 num_lights;
      PreLight lights[8];
    };
    PreChannel chs[2];
    for (u32 c = 0; c < ncolors; ++c) {
      PreChannel& ch = chs[c];
      ch.lighting = xf_.fast_color_lighting(c);
      ch.from_v = xf_.fast_color_from_vertex(c);
      ch.alpha_v = xf_.fast_alpha_from_vertex(c);
      ch.amb_v = xf_.fast_color_amb_from_vertex(c);
      ch.diff = xf_.fast_color_diffuse(c);
      ch.att = xf_.fast_color_attenuation(c);
      ch.mat = xf_.fast_material_packed(c);
      ch.amb = xf_.fast_ambient_packed(c);
      ch.amb_rgb = Simd4f::make(static_cast<float>(static_cast<u8>(ch.amb)),
                                static_cast<float>(static_cast<u8>(ch.amb >> 8)),
                                static_cast<float>(static_cast<u8>(ch.amb >> 16)), 0.0f);
      ch.num_lights = 0;
      if (ch.lighting) {
        for (u32 msk = xf_.fast_color_mask(c); msk; msk &= msk - 1) {
          const u32 li = static_cast<u32>(std::countr_zero(msk));
          PreLight& pl = ch.lights[ch.num_lights++];
          const float* lc = xf_.fast_light_color(li);
          const float* lp = xf_.fast_light_pos(li);
          pl.lc = Simd4f::make(lc[0], lc[1], lc[2], 0.0f);
          pl.lp = Simd4f::make(lp[0], lp[1], lp[2], 0.0f);
          if (ch.att == 1 || ch.att == 3) {
            const float* ld = xf_.fast_light_dir(li);
            const float* lca = xf_.fast_light_cosatt(li);
            const float* lda = xf_.fast_light_distatt(li);
            const float* ldn = xf_.fast_light_distatt_norm(li);
            pl.ld = Simd4f::make(ld[0], ld[1], ld[2], 0.0f);
            pl.lca = Simd4f::make(lca[0], lca[1], lca[2], 0.0f);
            pl.lda = Simd4f::make(lda[0], lda[1], lda[2], 0.0f);
            pl.ldn = Simd4f::make(ldn[0], ldn[1], ldn[2], 0.0f);
          }
        }
      }
    }

    const Simd4f mr0 = Simd4f::load(m), mr1 = Simd4f::load(m + 4), mr2 = Simd4f::load(m + 8);
    const Simd4f nmr0 = Simd4f::make(nm[0], nm[1], nm[2], 0.0f);
    const Simd4f nmr1 = Simd4f::make(nm[3], nm[4], nm[5], 0.0f);
    const Simd4f nmr2 = Simd4f::make(nm[6], nm[7], nm[8], 0.0f);
    const Simd4f pr0 = Simd4f::load(pp);
    const Simd4f pr1 = Simd4f::make(pp[4], pp[5], 1.0f - 1e-7f, 0.0f);
    const Simd4f vpr0 = Simd4f::make(vp.wd, vp.ht, vp.zrange, vp.farz);
    const Simd4f vpr1 = Simd4f::make(vp.x0, vp.y0, inv_efb_width_, 2.0f / kEfbHeight);
    const Simd4f vzs = Simd4f::splat(1.0f / 16777216.0f);
    const Simd4f vzero = Simd4f::splat(0.0f), vone = Simd4f::splat(1.0f), vhalf = Simd4f::splat(0.5f);
    const DefaultTexFiller def_tex;

    const u32 col_idx_bytes = col_type == 2 ? 1u : col_type == 3 ? 2u : 0u;
    const bool need_vcol = (ncolors > 0 && (chs[0].from_v || chs[0].alpha_v || (chs[0].lighting && chs[0].amb_v))) ||
                           (ncolors > 1 && (chs[1].from_v || chs[1].alpha_v || (chs[1].lighting && chs[1].amb_v)));
    const u8* __restrict const vdata = vertices.data();
    Vertex* __restrict const vout_base = f.vertices.data() + base;
    float* __restrict const cx_ptr = need_clip ? clip_x_.data() : nullptr;
    float* __restrict const cy_ptr = need_clip ? clip_y_.data() : nullptr;
    float* __restrict const cw_ptr = need_clip ? clip_w_.data() : nullptr;
    u8* __restrict const sk_ptr = skip_.data();

    Simd4f last_n_vec = Simd4f::make(input_.normal[0][0], input_.normal[0][1], input_.normal[0][2], 0.0f);

    auto eval_channel4 = [&](u32 c, const PreChannel& ch, const u32 vcols0[4], Simd4f vx, Simd4f vy, Simd4f vz,
                             Simd4f nwx, Simd4f nwy, Simd4f nwz, u32 out[4]) GX_LAMBDA_INLINE {
      u32 m0, m1, m2, m3, a0, a1, a2, a3;
      if (c == 0) {
        m0 = ch.from_v ? vcols0[0] : ch.mat;
        m1 = ch.from_v ? vcols0[1] : ch.mat;
        m2 = ch.from_v ? vcols0[2] : ch.mat;
        m3 = ch.from_v ? vcols0[3] : ch.mat;
        a0 = (ch.alpha_v ? vcols0[0] : ch.mat) & 0xFF000000u;
        a1 = (ch.alpha_v ? vcols0[1] : ch.mat) & 0xFF000000u;
        a2 = (ch.alpha_v ? vcols0[2] : ch.mat) & 0xFF000000u;
        a3 = (ch.alpha_v ? vcols0[3] : ch.mat) & 0xFF000000u;
      } else {
        m0 = m1 = m2 = m3 = ch.from_v ? 0xFFFFFFFFu : ch.mat;
        a0 = a1 = a2 = a3 = ch.alpha_v ? 0xFF000000u : (ch.mat & 0xFF000000u);
      }
      if (!ch.lighting) {
        out[0] = (m0 & 0x00FFFFFFu) | a0;
        out[1] = (m1 & 0x00FFFFFFu) | a1;
        out[2] = (m2 & 0x00FFFFFFu) | a2;
        out[3] = (m3 & 0x00FFFFFFu) | a3;
        return;
      }
      Simd4f lit_r, lit_g, lit_b;
      if (ch.amb_v) {
        if (c == 0) {
          lit_r = Simd4f::make(static_cast<float>(static_cast<u8>(vcols0[0])),
                               static_cast<float>(static_cast<u8>(vcols0[1])),
                               static_cast<float>(static_cast<u8>(vcols0[2])),
                               static_cast<float>(static_cast<u8>(vcols0[3])));
          lit_g = Simd4f::make(static_cast<float>(static_cast<u8>(vcols0[0] >> 8)),
                               static_cast<float>(static_cast<u8>(vcols0[1] >> 8)),
                               static_cast<float>(static_cast<u8>(vcols0[2] >> 8)),
                               static_cast<float>(static_cast<u8>(vcols0[3] >> 8)));
          lit_b = Simd4f::make(static_cast<float>(static_cast<u8>(vcols0[0] >> 16)),
                               static_cast<float>(static_cast<u8>(vcols0[1] >> 16)),
                               static_cast<float>(static_cast<u8>(vcols0[2] >> 16)),
                               static_cast<float>(static_cast<u8>(vcols0[3] >> 16)));
        } else {
          lit_r = lit_g = lit_b = Simd4f::splat(255.0f);
        }
      } else {
        lit_r = Simd4f::dup_lane<0>(ch.amb_rgb);
        lit_g = Simd4f::dup_lane<1>(ch.amb_rgb);
        lit_b = Simd4f::dup_lane<2>(ch.amb_rgb);
      }

      if (ch.att == 0 || ch.att == 2) {
        for (u32 li = 0; li < ch.num_lights; ++li) {
          const PreLight& pl = ch.lights[li];
          Simd4f ldx = Simd4f::sub(Simd4f::dup_lane<0>(pl.lp), vx);
          Simd4f ldy = Simd4f::sub(Simd4f::dup_lane<1>(pl.lp), vy);
          Simd4f ldz = Simd4f::sub(Simd4f::dup_lane<2>(pl.lp), vz);
          const Simd4f len = Simd4f::sqrt(
              Simd4f::add(Simd4f::add(Simd4f::mul(ldx, ldx), Simd4f::mul(ldy, ldy)), Simd4f::mul(ldz, ldz)));
          const Simd4m nz = Simd4f::cmpneq(len, vzero);
          ldx = Simd4f::select(nz, Simd4f::div(ldx, len), ldx);
          ldy = Simd4f::select(nz, Simd4f::div(ldy, len), ldy);
          ldz = Simd4f::select(nz, Simd4f::div(ldz, len), ldz);
          const Simd4m isz =
              Simd4f::mask_and(Simd4f::mask_and(Simd4f::cmpeq(ldx, vzero), Simd4f::cmpeq(ldy, vzero)),
                               Simd4f::cmpeq(ldz, vzero));
          ldx = Simd4f::select(isz, nwx, ldx);
          ldy = Simd4f::select(isz, nwy, ldy);
          ldz = Simd4f::select(isz, nwz, ldz);
          Simd4f s = vone;
          if (ch.diff != 0) {
            const Simd4f dif =
                Simd4f::add(Simd4f::add(Simd4f::mul(ldx, nwx), Simd4f::mul(ldy, nwy)), Simd4f::mul(ldz, nwz));
            s = ch.diff == 1 ? dif : simd_max_zero(dif);
          }
          lit_r = Simd4f::add(lit_r, Simd4f::mul_lane<0>(s, pl.lc));
          lit_g = Simd4f::add(lit_g, Simd4f::mul_lane<1>(s, pl.lc));
          lit_b = Simd4f::add(lit_b, Simd4f::mul_lane<2>(s, pl.lc));
        }
      } else if (ch.att == 1) {
        for (u32 li = 0; li < ch.num_lights; ++li) {
          const PreLight& pl = ch.lights[li];
          Simd4f ldx = Simd4f::sub(Simd4f::dup_lane<0>(pl.lp), vx);
          Simd4f ldy = Simd4f::sub(Simd4f::dup_lane<1>(pl.lp), vy);
          Simd4f ldz = Simd4f::sub(Simd4f::dup_lane<2>(pl.lp), vz);
          const Simd4f len = Simd4f::sqrt(
              Simd4f::add(Simd4f::add(Simd4f::mul(ldx, ldx), Simd4f::mul(ldy, ldy)), Simd4f::mul(ldz, ldz)));
          const Simd4m nz = Simd4f::cmpneq(len, vzero);
          ldx = Simd4f::select(nz, Simd4f::div(ldx, len), ldx);
          ldy = Simd4f::select(nz, Simd4f::div(ldy, len), ldy);
          ldz = Simd4f::select(nz, Simd4f::div(ldz, len), ldz);
          const Simd4f dif =
              Simd4f::add(Simd4f::add(Simd4f::mul(ldx, nwx), Simd4f::mul(ldy, nwy)), Simd4f::mul(ldz, nwz));
          const Simd4f ld_dot_nw =
              Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(nwx, pl.ld), Simd4f::mul_lane<1>(nwy, pl.ld)),
                          Simd4f::mul_lane<2>(nwz, pl.ld));
          const Simd4f a = Simd4f::select(Simd4f::cmpge(dif, vzero), simd_max_zero(ld_dot_nw), vzero);
          const Simd4f a2 = Simd4f::mul(a, a);
          const Simd4f cos_dot = Simd4f::add(
              Simd4f::add(Simd4f::mul_lane<0>(vone, pl.lca), Simd4f::mul_lane<1>(a, pl.lca)),
              Simd4f::mul_lane<2>(a2, pl.lca));
          const Simd4f dv = ch.diff != 0 ? pl.ldn : pl.lda;
          const Simd4f dist_dot = Simd4f::add(
              Simd4f::add(Simd4f::mul_lane<0>(vone, dv), Simd4f::mul_lane<1>(a, dv)), Simd4f::mul_lane<2>(a2, dv));
          const Simd4f attn = simd_safe_divide(simd_max_zero(cos_dot), dist_dot);
          const Simd4f s =
              ch.diff == 0 ? attn : ch.diff == 1 ? Simd4f::mul(attn, dif) : Simd4f::mul(attn, simd_max_zero(dif));
          lit_r = Simd4f::add(lit_r, Simd4f::mul_lane<0>(s, pl.lc));
          lit_g = Simd4f::add(lit_g, Simd4f::mul_lane<1>(s, pl.lc));
          lit_b = Simd4f::add(lit_b, Simd4f::mul_lane<2>(s, pl.lc));
        }
      } else {
        for (u32 li = 0; li < ch.num_lights; ++li) {
          const PreLight& pl = ch.lights[li];
          Simd4f ldx = Simd4f::sub(Simd4f::dup_lane<0>(pl.lp), vx);
          Simd4f ldy = Simd4f::sub(Simd4f::dup_lane<1>(pl.lp), vy);
          Simd4f ldz = Simd4f::sub(Simd4f::dup_lane<2>(pl.lp), vz);
          const Simd4f dist2 =
              Simd4f::add(Simd4f::add(Simd4f::mul(ldx, ldx), Simd4f::mul(ldy, ldy)), Simd4f::mul(ldz, ldz));
          const Simd4f dist = Simd4f::sqrt(dist2);
          ldx = Simd4f::div(ldx, dist);
          ldy = Simd4f::div(ldy, dist);
          ldz = Simd4f::div(ldz, dist);
          const Simd4f a = simd_max_zero(
              Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(ldx, pl.ld), Simd4f::mul_lane<1>(ldy, pl.ld)),
                          Simd4f::mul_lane<2>(ldz, pl.ld)));
          const Simd4f cos_att = Simd4f::add(
              Simd4f::add(Simd4f::dup_lane<0>(pl.lca), Simd4f::mul_lane<1>(a, pl.lca)),
              Simd4f::mul(Simd4f::mul_lane<2>(a, pl.lca), a));
          const Simd4f dist_att = Simd4f::add(
              Simd4f::add(Simd4f::dup_lane<0>(pl.lda), Simd4f::mul_lane<1>(dist, pl.lda)),
              Simd4f::mul_lane<2>(dist2, pl.lda));
          const Simd4f attn = simd_safe_divide(simd_max_zero(cos_att), dist_att);
          const Simd4f dif =
              Simd4f::add(Simd4f::add(Simd4f::mul(ldx, nwx), Simd4f::mul(ldy, nwy)), Simd4f::mul(ldz, nwz));
          const Simd4f s =
              ch.diff == 0 ? attn : ch.diff == 1 ? Simd4f::mul(attn, dif) : Simd4f::mul(attn, simd_max_zero(dif));
          lit_r = Simd4f::add(lit_r, Simd4f::mul_lane<0>(s, pl.lc));
          lit_g = Simd4f::add(lit_g, Simd4f::mul_lane<1>(s, pl.lc));
          lit_b = Simd4f::add(lit_b, Simd4f::mul_lane<2>(s, pl.lc));
        }
      }
      Simd4f::modulate_pack4_u32(lit_r, lit_g, lit_b, m0, m1, m2, m3, a0, a1, a2, a3, out);
    };

    auto eval_texgen4 = [&](u32 idx, Simd4f x, Simd4f y, Simd4f z, Simd4f nx, Simd4f ny, Simd4f nz, Simd4f u0,
                            Simd4f v0, Simd4f u1, Simd4f v1, Simd4f& odx, Simd4f& ody, Simd4f& odz) GX_LAMBDA_INLINE {
      const u32 src = tg_src[idx];
      Simd4f sx, sy, sz;
      if (src == 1) {
        sx = nx, sy = ny, sz = nz;
      } else if (src == 5) {
        sx = u0, sy = v0, sz = vone;
      } else if (src == 6) {
        sx = u1, sy = v1, sz = vone;
      } else {
        sx = x, sy = y, sz = z;
      }
      sx = simd_replace_nan_one(sx);
      sy = simd_replace_nan_one(sy);
      sz = tg_abc1[idx] ? simd_replace_nan_one(sz) : vone;
      const Simd4f t0 = tg_t0[idx], t1 = tg_t1[idx];
      Simd4f dx = Simd4f::add(
          Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(sx, t0), Simd4f::mul_lane<1>(sy, t0)),
                      Simd4f::mul_lane<2>(sz, t0)),
          Simd4f::dup_lane<3>(t0));
      Simd4f dy = Simd4f::add(
          Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(sx, t1), Simd4f::mul_lane<1>(sy, t1)),
                      Simd4f::mul_lane<2>(sz, t1)),
          Simd4f::dup_lane<3>(t1));
      Simd4f dz = vone;
      if (tg_stq[idx]) {
        const Simd4f t2 = tg_t2[idx];
        dz = Simd4f::add(
            Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(sx, t2), Simd4f::mul_lane<1>(sy, t2)),
                        Simd4f::mul_lane<2>(sz, t2)),
            Simd4f::dup_lane<3>(t2));
      }
      if (dual) {
        if (tg_post_norm[idx]) {
          const Simd4f len = Simd4f::sqrt(
              Simd4f::add(Simd4f::add(Simd4f::mul(dx, dx), Simd4f::mul(dy, dy)), Simd4f::mul(dz, dz)));
          const Simd4m nzm = Simd4f::cmpneq(len, vzero);
          dx = Simd4f::select(nzm, Simd4f::div(dx, len), dx);
          dy = Simd4f::select(nzm, Simd4f::div(dy, len), dy);
          dz = Simd4f::select(nzm, Simd4f::div(dz, len), dz);
        }
        const Simd4f q0 = tg_q0[idx], q1 = tg_q1[idx], q2 = tg_q2[idx];
        const Simd4f qx = Simd4f::add(
            Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(dx, q0), Simd4f::mul_lane<1>(dy, q0)),
                        Simd4f::mul_lane<2>(dz, q0)),
            Simd4f::dup_lane<3>(q0));
        const Simd4f qy = Simd4f::add(
            Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(dx, q1), Simd4f::mul_lane<1>(dy, q1)),
                        Simd4f::mul_lane<2>(dz, q1)),
            Simd4f::dup_lane<3>(q1));
        const Simd4f qz = Simd4f::add(
            Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(dx, q2), Simd4f::mul_lane<1>(dy, q2)),
                        Simd4f::mul_lane<2>(dz, q2)),
            Simd4f::dup_lane<3>(q2));
        dx = qx, dy = qy, dz = qz;
      }
      if (dual || tg_stq[idx]) {
        const Simd4m z0 = Simd4f::cmpeq(dz, vzero);
        dx = Simd4f::select(z0, simd_clamp_m1_1(Simd4f::mul(dx, vhalf)), dx);
        dy = Simd4f::select(z0, simd_clamp_m1_1(Simd4f::mul(dy, vhalf)), dy);
      }
      odx = dx, ody = dy, odz = dz;
    };

    auto process_lit_chunk = [&](u32 i, auto full4_tag, u32 n) GX_LAMBDA_INLINE {
      constexpr bool FULL4 = decltype(full4_tag)::value;
      const u32 lim = FULL4 ? 4u : n;
      Simd4f p_in[4], n_in[4];
      u64 uv0_raw[4] = {0, 0, 0, 0}, uv1_raw[4] = {0, 0, 0, 0};
      u32 vcols0[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
      u8 sks[4] = {0, 0, 0, 0};

      for (u32 k = 0; k < lim; ++k) {
        const u8* src = vdata + std::size_t{i + k} * stride;
        u32 pi;
        u8 sk;
        if (pos16) {
          pi = be16(src);
          src += 2;
          sk = pi == 0xFFFFu ? 1u : 0u;
        } else {
          pi = *src++;
          sk = pi == 0xFFu ? 1u : 0u;
        }
        const u32 pa = (pos_base + pi * pos_stride) & 0x1FFFFFFF;
        if (u64{pa} + 12 <= ram_size) [[likely]] {
          p_in[k] = Simd4f::load_be_f3(ram + pa);
        } else {
          p_in[k] = vzero;
          sk = 1;
        }
        sks[k] = sk;
        any_skip = any_skip || (sk != 0);

        u32 ni;
        if (norm16) {
          ni = be16(src);
          src += 2;
        } else {
          ni = *src++;
        }
        const u32 na = (norm_base + ni * norm_stride) & 0x1FFFFFFF;
        if (norm_fmt >= 4) {
          if (u64{na} + 12 <= ram_size) [[likely]] last_n_vec = Simd4f::load_be_f3(ram + na);
        } else if (norm_fmt == 3) {
          if (u64{na} + 6 <= ram_size) [[likely]] last_n_vec = Simd4f::load_be_s16_3(ram + na, 1.0f / 16384.0f);
        } else {
          if (u64{na} + 3 <= ram_size) [[likely]] {
            const u8* p = ram + na;
            constexpr float kS8Scale = 1.0f / 64.0f;
            last_n_vec = Simd4f::make(static_cast<s8>(p[0]) * kS8Scale, static_cast<s8>(p[1]) * kS8Scale,
                                      static_cast<s8>(p[2]) * kS8Scale, 0.0f);
          }
        }
        n_in[k] = last_n_vec;

        u32 vcol0 = 0xFFFFFFFFu;
        if (col_type == 1) {
          if (need_vcol) std::memcpy(&vcol0, src, 4);
          src += 4;
        } else if (col_type == 2 || col_type == 3) {
          const u32 ci = col_type == 2 ? *src : be16(src);
          src += col_idx_bytes;
          if (need_vcol) {
            const u32 ca = (col_base + ci * col_stride) & 0x1FFFFFFF;
            if (u64{ca} + 4 <= ram_size) [[likely]] std::memcpy(&vcol0, ram + ca, 4);
          }
        }
        vcols0[k] = vcol0;

        if (num_vtex >= 1) {
          const u32 ti = tex0_16 ? be16(src) : *src;
          src += tex0_16 ? 2 : 1;
          const u32 ta = (tex_base + ti * tex_stride) & 0x1FFFFFFF;
          if (u64{ta} + 8 <= ram_size) [[likely]] std::memcpy(&uv0_raw[k], ram + ta, 8);
        }
        if (num_vtex >= 2) {
          const u32 ti = tex1_16 ? be16(src) : *src;
          src += tex1_16 ? 2 : 1;
          const u32 ta = (tex1_base + ti * tex1_stride) & 0x1FFFFFFF;
          if (u64{ta} + 8 <= ram_size) [[likely]] std::memcpy(&uv1_raw[k], ram + ta, 8);
        }
      }
      if constexpr (!FULL4) {
        for (u32 k = lim; k < 4; ++k) {
          p_in[k] = p_in[0];
          n_in[k] = n_in[0];
          vcols0[k] = vcols0[0];
          uv0_raw[k] = uv0_raw[0];
          uv1_raw[k] = uv1_raw[0];
        }
      }

      Simd4f::transpose4(p_in[0], p_in[1], p_in[2], p_in[3]);
      Simd4f::transpose4(n_in[0], n_in[1], n_in[2], n_in[3]);
      const Simd4f x = p_in[0], y = p_in[1], z = p_in[2];
      const Simd4f vx = Simd4f::add(
          Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(x, mr0), Simd4f::mul_lane<1>(y, mr0)),
                      Simd4f::mul_lane<2>(z, mr0)),
          Simd4f::dup_lane<3>(mr0));
      const Simd4f vy = Simd4f::add(
          Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(x, mr1), Simd4f::mul_lane<1>(y, mr1)),
                      Simd4f::mul_lane<2>(z, mr1)),
          Simd4f::dup_lane<3>(mr1));
      const Simd4f vz = Simd4f::add(
          Simd4f::add(Simd4f::add(Simd4f::mul_lane<0>(x, mr2), Simd4f::mul_lane<1>(y, mr2)),
                      Simd4f::mul_lane<2>(z, mr2)),
          Simd4f::dup_lane<3>(mr2));
      const Simd4f c0 = Simd4f::add(Simd4f::mul_lane<0>(vx, pr0), Simd4f::mul_lane<1>(vz, pr0));
      const Simd4f c1 = Simd4f::add(Simd4f::mul_lane<2>(vy, pr0), Simd4f::mul_lane<3>(vz, pr0));
      const Simd4f c2 = Simd4f::mul_lane<2>(Simd4f::add(Simd4f::mul_lane<0>(vz, pr1), Simd4f::dup_lane<1>(pr1)), pr1);
      const Simd4f c3 = Simd4f::neg(vz);

      if (need_clip) {
        c0.store(cx_ptr + i);
        c1.store(cy_ptr + i);
        c3.store(cw_ptr + i);
      }

      Simd4f ox = Simd4f::sub(
          Simd4f::mul_lane<2>(Simd4f::add(Simd4f::mul_lane<0>(c0, vpr0), Simd4f::mul_lane<0>(c3, vpr1)), vpr1), c3);
      Simd4f oy = Simd4f::sub(
          c3, Simd4f::mul_lane<3>(Simd4f::add(Simd4f::mul_lane<1>(c1, vpr0), Simd4f::mul_lane<1>(c3, vpr1)), vpr1));
      Simd4f oz = Simd4f::mul(Simd4f::add(Simd4f::mul_lane<2>(c2, vpr0), Simd4f::mul_lane<3>(c3, vpr0)), vzs);
      Simd4f ow = c3;
      Simd4f::transpose4(ox, oy, oz, ow);

      const Simd4f snx = n_in[0], sny = n_in[1], snz = n_in[2];
      Simd4f nwx = Simd4f::add(
          Simd4f::add(Simd4f::mul_lane<0>(snx, nmr0), Simd4f::mul_lane<1>(sny, nmr0)), Simd4f::mul_lane<2>(snz, nmr0));
      Simd4f nwy = Simd4f::add(
          Simd4f::add(Simd4f::mul_lane<0>(snx, nmr1), Simd4f::mul_lane<1>(sny, nmr1)), Simd4f::mul_lane<2>(snz, nmr1));
      Simd4f nwz = Simd4f::add(
          Simd4f::add(Simd4f::mul_lane<0>(snx, nmr2), Simd4f::mul_lane<1>(sny, nmr2)), Simd4f::mul_lane<2>(snz, nmr2));
      const Simd4f nlen = Simd4f::sqrt(
          Simd4f::add(Simd4f::add(Simd4f::mul(nwx, nwx), Simd4f::mul(nwy, nwy)), Simd4f::mul(nwz, nwz)));
      const Simd4m nnz = Simd4f::cmpneq(nlen, vzero);
      nwx = Simd4f::select(nnz, Simd4f::div(nwx, nlen), nwx);
      nwy = Simd4f::select(nnz, Simd4f::div(nwy, nlen), nwy);
      nwz = Simd4f::select(nnz, Simd4f::div(nwz, nlen), nwz);

      alignas(16) u32 out_col0[4], out_col1[4] = {0, 0, 0, 0};
      eval_channel4(0, chs[0], vcols0, vx, vy, vz, nwx, nwy, nwz, out_col0);
      if (ncolors > 1) eval_channel4(1, chs[1], vcols0, vx, vy, vz, nwx, nwy, nwz, out_col1);

      Simd4f vu0 = vzero, vv0 = vzero, vu1 = vzero, vv1 = vzero;
      if (num_vtex >= 1) Simd4f::load_be_f2_4(uv0_raw[0], uv0_raw[1], uv0_raw[2], uv0_raw[3], vu0, vv0);
      if (num_vtex >= 2) Simd4f::load_be_f2_4(uv1_raw[0], uv1_raw[1], uv1_raw[2], uv1_raw[3], vu1, vv1);
      const Simd4f opos[4] = {ox, oy, oz, ow};
      if constexpr (FULL4) std::memcpy(sk_ptr + i, sks, 4);
      else for (u32 k = 0; k < lim; ++k) sk_ptr[i + k] = sks[k];

      if (ntex == 0) {
        for (u32 k = 0; k < lim; ++k) {
          Vertex& v = vout_base[i + k];
          opos[k].store(v.pos);
          v.color[0] = out_col0[k];
          v.color[1] = out_col1[k];
          def_tex.fill_from_0(&v.tex[0][0]);
        }
      } else if (ntex == 1) {
        Simd4f t0x, t0y, t0z, t0w = vzero;
        eval_texgen4(0, x, y, z, snx, sny, snz, vu0, vv0, vu1, vv1, t0x, t0y, t0z);
        Simd4f::transpose4(t0x, t0y, t0z, t0w);
        const Simd4f otex0[4] = {t0x, t0y, t0z, t0w};
        for (u32 k = 0; k < lim; ++k) {
          Vertex& v = vout_base[i + k];
          opos[k].store(v.pos);
          v.color[0] = out_col0[k];
          v.color[1] = out_col1[k];
          def_tex.fill_from_1_after_tex0(&v.tex[0][0], otex0[k]);
        }
      } else {
        Simd4f t0x, t0y, t0z, t1x, t1y, t1z;
        eval_texgen4(0, x, y, z, snx, sny, snz, vu0, vv0, vu1, vv1, t0x, t0y, t0z);
        eval_texgen4(1, x, y, z, snx, sny, snz, vu0, vv0, vu1, vv1, t1x, t1y, t1z);
        Simd4f r0 = t0x, r1 = t0y, r2 = t0z, r3 = t1x;
        Simd4f::transpose4(r0, r1, r2, r3);
        const Simd4f ot0[4] = {r0, r1, r2, r3};
        alignas(16) float s1y[4], s1z[4];
        t1y.store(s1y);
        t1z.store(s1z);
        for (u32 k = 0; k < lim; ++k) {
          Vertex& v = vout_base[i + k];
          opos[k].store(v.pos);
          v.color[0] = out_col0[k];
          v.color[1] = out_col1[k];
          ot0[k].store(&v.tex[0][0]);  // writes tex[0][0..2] + tex[1][0]!
          v.tex[1][1] = s1y[k];
          v.tex[1][2] = s1z[k];
          def_tex.fill_from_2(&v.tex[2][0]);
        }
      }
    };
    u32 i = 0;
    for (; i + 4 <= count; i += 4) process_lit_chunk(i, std::true_type{}, 4);
    if (i < count) process_lit_chunk(i, std::false_type{}, count - i);
    alignas(16) float final_n[4];
    last_n_vec.store(final_n);
    input_.normal[0][0] = final_n[0], input_.normal[0][1] = final_n[1], input_.normal[0][2] = final_n[2];
  } else {
    loader_.begin(mia, mib, input_);
    TransformedVertex t{};  // an emboss generator may read a later, not yet written coordinate
    xf_.begin(t);
    for (u32 i = 0; i < count; ++i) {
      loader_.load(vertices.data() + std::size_t{i} * stride, input_);
      xf_.transform(input_, t);
      Vertex& v = f.vertices[base + i];
      vp.apply(t.clip, v.pos);
      v.color[0] = t.color[0];
      v.color[1] = t.color[1];
      std::memcpy(v.tex, t.tex, sizeof(v.tex));
      if (need_clip) clip_x_[i] = t.clip[0], clip_y_[i] = t.clip[1], clip_w_[i] = t.clip[3];
      skip_[i] = input_.skip;
      any_skip = any_skip || input_.skip;
    }
  }

  const u32 first = static_cast<u32>(f.indices.size());
  assemble(primitive, base, count, vp, any_skip);
  if (++draws_since_flush_ >= 4096) flush_stats();
  if (side_ && f.indices.size() > first) {
    if (xf_.perspective()) {
      run_.active = false;
      widen_overlay(base, f.states[state]);
    } else if (!widen_2d(base)) {
      extend_edges(base);
    }
  }
  const u32 added = static_cast<u32>(f.indices.size()) - first;

  if (dumping_) {
    if (state != dumped_state_) {
      dumped_state_ = state;
      const DrawState& s = f.states[state];
      const PixelUniforms& u = f.uniforms[s.uniforms];
      const u32 genmode = bp_[BP_GENMODE];
      std::fprintf(stderr,
                   "[gx]  state %u: pipeline %06X scissor %d,%d %dx%d genmode %06X (%u stages, %u texgens, %u ind, "
                   "cull %u) xf texgens %u colors %u alpha test %06X zmode %02X blend %04X pe %02X\n",
                   state, s.pipeline.bits, s.scissor[0], s.scissor[1], s.scissor[2], s.scissor[3], genmode,
                   genmode_num_tev_stages(genmode), genmode_num_texgens(genmode), genmode_num_ind_stages(genmode),
                   genmode_cull_mode(genmode), xf_.num_texgens(), xf_.reg(XF_NUM_COLORS), bp_[BP_ALPHA_COMPARE],
                   bp_[BP_ZMODE], bp_[BP_BLENDMODE], bp_[BP_ZCOMPARE]);
      for (u32 i = 0; i < genmode_num_tev_stages(genmode); ++i)
        std::fprintf(stderr, "[gx]    stage %u: color %06X alpha %06X order %06X ksel %06X ind %06X\n", i,
                     u.stages[i][0], u.stages[i][1], (bp_[BP_TREF + i / 2] >> ((i & 1) ? 12 : 0)) & 0xFFF,
                     bp_[BP_TEV_KSEL + i / 2], u.stages[i][2]);
      std::fprintf(stderr, "[gx]    regs %d,%d,%d,%d / %d,%d,%d,%d / %d,%d,%d,%d / %d,%d,%d,%d\n", u.colors[0][0],
                   u.colors[0][1], u.colors[0][2], u.colors[0][3], u.colors[1][0], u.colors[1][1], u.colors[1][2],
                   u.colors[1][3], u.colors[2][0], u.colors[2][1], u.colors[2][2], u.colors[2][3], u.colors[3][0],
                   u.colors[3][1], u.colors[3][2], u.colors[3][3]);
      for (u32 m = 0; m < 8; ++m)
        if (s.textures[m].texture || texsizes_[m][0] > 1)
          std::fprintf(stderr, "[gx]    texmap %u: handle %u %dx%d mode %06X/%04X\n", m, s.textures[m].texture,
                       texsizes_[m][0], texsizes_[m][1], s.textures[m].mode0, s.textures[m].mode1);
    }
    const Vertex& v = f.vertices[base];
    const float w = v.pos[3] != 0.0f ? v.pos[3] : 1.0f;
    // The draw's extent in game pixels (after any widescreen stretch).
    float lo = std::numeric_limits<float>::max(), hi = std::numeric_limits<float>::lowest();
    for (std::size_t i = base; i < f.vertices.size(); ++i) {
      const float vw = f.vertices[i].pos[3] != 0.0f ? f.vertices[i].pos[3] : 1.0f;
      lo = std::min(lo, f.vertices[i].pos[0] / vw);
      hi = std::max(hi, f.vertices[i].pos[0] / vw);
    }
    const float half = static_cast<float>(efb_width()) * 0.5f, side = static_cast<float>(side_);
    std::fprintf(stderr,
                 "[gx]  draw prim %u vat %u count %u -> %u indices; %s x %.1f..%.1f; v0 ndc %.3f,%.3f z %.5f w %.3f "
                 "color %08X/%08X tex0 %.3f,%.3f,%.3f\n",
                 primitive, vat, count, added, xf_.perspective() ? "persp" : "ortho", (lo + 1.0f) * half - side,
                 (hi + 1.0f) * half - side, v.pos[0] / w, v.pos[1] / w, v.pos[2] / w, v.pos[3], v.color[0], v.color[1],
                 v.tex[0][0], v.tex[0][1], v.tex[0][2]);
  }
  if (added == 0) {
    f.vertices.resize(base);  // nothing refers to them: not uploaded
    return;
  }
  efb_changed();

  // Extend the previous draw if nothing else happened in between.
  if (!f.commands.empty() && f.commands.back().type == Command::Type::Draw) {
    DrawCmd& last = f.draws[f.commands.back().index];
    if (last.state == state && last.first_index + last.index_count == first) {
      last.index_count += added;
      return;
    }
  }
  f.draws.push_back({state, first, added});
  f.commands.push_back({Command::Type::Draw, static_cast<u32>(f.draws.size() - 1)});
}

// Widescreen, for 2D (orthographic) draws: 2D that spans the game's whole
// width (a background, a fade) is stretched over the wide EFB, unless it
// already covers it. Backgrounds are often drawn as a row of tiles, one draw
// each, so a run of draws of the same height, each starting where the last
// one ended, counts as one. Returns true if it stretched.
bool Frontend::widen_2d(u32 first_vertex) {
  Frame& f = frame();
  // Orthographic, so w is 1 and x/y are NDC.
  float x0 = std::numeric_limits<float>::max(), x1 = std::numeric_limits<float>::lowest();
  float y0 = x0, y1 = x1;
  for (std::size_t i = first_vertex; i < f.vertices.size(); ++i) {
    const float* p = f.vertices[i].pos;
    x0 = std::min(x0, p[0]), x1 = std::max(x1, p[0]);
    y0 = std::min(y0, p[1]), y1 = std::max(y1, p[1]);
  }
  // In game pixels.
  const float half_width = static_cast<float>(efb_width()) * 0.5f, side = static_cast<float>(side_);
  const float left = (x0 + 1.0f) * half_width - side, right = (x1 + 1.0f) * half_width - side;
  const float top = (1.0f - y1) * (kEfbHeight * 0.5f), bottom = (1.0f - y0) * (kEfbHeight * 0.5f);

  Run& run = run_;
  if (run.active && std::abs(left - run.right) <= 1.0f && std::abs(top - run.top) <= 1.0f &&
      std::abs(bottom - run.bottom) <= 1.0f) {
    run.right = std::max(run.right, right);
  } else {
    run = {true, first_vertex, left, right, top, bottom};
  }
  const float width = static_cast<float>(kEfbWidth);
  const bool spans = run.left <= 1.0f && run.right >= width - 1.0f;
  const bool covers_wide = run.left <= -side && run.right >= width + side;
  if (!spans || covers_wide) return false;
  // Mapping the game's 640 pixels onto the whole wide EFB scales NDC x.
  // (Edges extended on the run's first draws end up off the sides.)
  const float scale = static_cast<float>(efb_width()) / width;
  for (std::size_t i = run.first_vertex; i < f.vertices.size(); ++i) f.vertices[i].pos[0] *= scale;
  run.active = false;
  return true;
}

// Widescreen, for other 2D draws: they keep their place, but one that
// reaches the game's left or right screen edge (a banner running off the
// side) is continued to the wide EFB's edge with its edge's texels, so that
// it does not end short of it. Each pair of neighbouring vertices on the
// edge gets a quad out to the wide edge, their attributes copied.
void Frontend::extend_edges(u32 first_vertex) {
  Frame& f = frame();
  const u32 end = static_cast<u32>(f.vertices.size());
  const float half_width = static_cast<float>(efb_width()) * 0.5f, side = static_cast<float>(side_);
  const float width = static_cast<float>(kEfbWidth);
  auto game_x = [&](const Vertex& v) { return (v.pos[0] + 1.0f) * half_width - side; };  // w is 1
  float lo = std::numeric_limits<float>::max(), hi = std::numeric_limits<float>::lowest();
  for (u32 i = first_vertex; i < end; ++i) {
    lo = std::min(lo, game_x(f.vertices[i]));
    hi = std::max(hi, game_x(f.vertices[i]));
  }
  auto extend = [&](float edge, float out_ndc) {
    std::vector<u32>& on_edge = scratch_;
    on_edge.clear();
    for (u32 i = first_vertex; i < end; ++i)
      if (std::abs(game_x(f.vertices[i]) - edge) < 1.0f) on_edge.push_back(i);
    if (on_edge.size() < 2) return;
    std::sort(on_edge.begin(), on_edge.end(), [&](u32 a, u32 b) { return f.vertices[a].pos[1] < f.vertices[b].pos[1]; });
    for (std::size_t k = 0; k + 1 < on_edge.size(); ++k) {
      const Vertex a = f.vertices[on_edge[k]], b = f.vertices[on_edge[k + 1]];
      if (b.pos[1] - a.pos[1] < 1e-4f) continue;
      Vertex a_out = a, b_out = b;
      a_out.pos[0] = b_out.pos[0] = out_ndc;
      const u32 q = static_cast<u32>(f.vertices.size());
      f.vertices.insert(f.vertices.end(), {a_out, a, b_out, b});
      f.indices.insert(f.indices.end(), {q, q + 1, q + 2, q + 1, q + 3, q + 2});
    }
  };
  if (lo <= 0.5f && lo > -side) extend(lo, -1.0f);
  if (hi >= width - 0.5f && hi < width + side) extend(hi, 1.0f);
}

// Widescreen, for 3D (perspective) draws: a full-screen overlay drawn with
// the 3D projection (a flat draw facing the camera, so every vertex has the
// same w) that spans exactly the game's width, such as GP 2's rain and the
// fade at the end of its attract mode's demo race, is widened to the wide EFB
// as 2D is. (Large particles near the camera also face it, but don't end at
// the game's screen edges.) If its textures repeat, its texture coordinates
// carry on across the added sides, so the pattern keeps its size; otherwise
// it is stretched.
void Frontend::widen_overlay(u32 first_vertex, const DrawState& state) {
  Frame& f = frame();
  const u32 end = static_cast<u32>(f.vertices.size());
  const float w = f.vertices[first_vertex].pos[3];
  if (!(w > 0.0f)) return;
  float lo = std::numeric_limits<float>::max(), hi = std::numeric_limits<float>::lowest();
  for (u32 i = first_vertex; i < end; ++i) {
    const float* p = f.vertices[i].pos;
    if (std::abs(p[3] - w) > w * 1e-5f) return;
    lo = std::min(lo, p[0] / w), hi = std::max(hi, p[0] / w);
  }
  // In game pixels.
  const float half_width = static_cast<float>(efb_width()) * 0.5f, side = static_cast<float>(side_);
  const float width = static_cast<float>(kEfbWidth);
  const float left = (lo + 1.0f) * half_width - side, right = (hi + 1.0f) * half_width - side;
  if (std::abs(left) > 1.0f || std::abs(right - width) > 1.0f) return;
  const float scale = static_cast<float>(efb_width()) / width;

  // Flat at one depth, the draw's texture coordinates are affine in its NDC
  // x and y: each one's slope in x, from the three vertices that span the
  // largest triangle, and checked against the others.
  bool carry = true;
  for (const TextureBinding& t : state.textures)
    if (t.texture && (t.mode0 & 3) == 0) carry = false;  // clamped in s
  const u32 texgens = std::min(xf_.num_texgens(), 8u);  // the register holds up to 15
  float slope[8][3] = {};
  if (carry && texgens > 0) {
    auto ndc = [&](u32 i, u32 axis) { return f.vertices[i].pos[axis] / w; };
    u32 a = first_vertex, b = first_vertex, c = first_vertex;
    float best = 0.0f;
    for (u32 i = first_vertex; i < end; ++i) {
      const float dx = ndc(i, 0) - ndc(a, 0), dy = ndc(i, 1) - ndc(a, 1), d = dx * dx + dy * dy;
      if (d > best) best = d, b = i;
    }
    best = 0.0f;
    const float bx = ndc(b, 0) - ndc(a, 0), by = ndc(b, 1) - ndc(a, 1);
    for (u32 i = first_vertex; i < end; ++i) {
      const float d = std::abs(bx * (ndc(i, 1) - ndc(a, 1)) - by * (ndc(i, 0) - ndc(a, 0)));
      if (d > best) best = d, c = i;
    }
    const float cx = ndc(c, 0) - ndc(a, 0), cy = ndc(c, 1) - ndc(a, 1);
    const float det = bx * cy - cx * by;
    if (std::abs(det) < 1e-6f) {
      carry = false;
    } else {
      for (u32 t = 0; t < texgens && carry; ++t) {
        for (u32 k = 0; k < 3 && carry; ++k) {
          const float a0 = f.vertices[a].tex[t][k];
          const float vb = f.vertices[b].tex[t][k] - a0, vc = f.vertices[c].tex[t][k] - a0;
          const float sx = (vb * cy - vc * by) / det, sy = (bx * vc - cx * vb) / det;
          for (u32 i = first_vertex; i < end && carry; ++i) {
            const float expected = a0 + sx * (ndc(i, 0) - ndc(a, 0)) + sy * (ndc(i, 1) - ndc(a, 1));
            if (std::abs(f.vertices[i].tex[t][k] - expected) > 1e-3f * (1.0f + std::abs(expected))) carry = false;
          }
          slope[t][k] = sx;
        }
      }
    }
  }
  for (u32 i = first_vertex; i < end; ++i) {
    Vertex& v = f.vertices[i];
    if (carry) {
      const float dx = v.pos[0] / w * (scale - 1.0f);
      for (u32 t = 0; t < texgens; ++t)
        for (u32 k = 0; k < 3; ++k) v.tex[t][k] += slope[t][k] * dx;
    }
    v.pos[0] *= scale;
  }
}

void Frontend::assemble(u8 primitive, u32 base, u16 count, const Viewport& vp, bool any_skip) {
  Frame& f = frame();
  const u32 cull = genmode_cull_mode(bp_[BP_GENMODE]);
  const bool flip = vp.ht > 0;  // a positive viewport height mirrors y, and with it the winding

  // Triangles write their indices straight into room made for all of them
  // (a vector insert per triangle was a measurable part of a draw).
  u32 max_triangles = 0;
  switch (primitive) {
    case 0:
    case 1: max_triangles = count / 4 * 2; break;
    case 2: max_triangles = count / 3; break;
    case 3:
    case 4: max_triangles = count >= 3 ? count - 2u : 0u; break;
    default: break;
  }
  if (max_triangles && cull == 3) return;
  const std::size_t first_index = f.indices.size();
  f.indices.resize(first_index + std::size_t{max_triangles} * 3);
  u32* out = f.indices.data() + first_index;

  const float* const cx = clip_x_.data();
  const float* const cy = clip_y_.data();
  const float* const cw = clip_w_.data();
  const u8* const sk = skip_.data();
  const bool keep_le = (cull == 1) != flip;
  const Simd4f vzero = Simd4f::splat(0.0f);

  // Homogeneous orientation test (Dolphin's Clipper::IsBackface; Dolphin's
  // Clipper.cpp has portions by Markus Trenkwalder, BSD-3-Clause, see
  // THIRD-PARTY-NOTICES.md). Bit-exact with scalar IEEE-754 left-to-right eval.
  auto keep_mask4 = [&](Simd4f ax, Simd4f ay, Simd4f aw, Simd4f bx, Simd4f by, Simd4f bw, Simd4f cxv, Simd4f cyv,
                        Simd4f cwv) GX_LAMBDA_INLINE -> u32 {
    const Simd4f t0 = Simd4f::mul(Simd4f::sub(Simd4f::mul(ax, cwv), Simd4f::mul(cxv, aw)), by);
    const Simd4f t1 = Simd4f::mul(Simd4f::sub(Simd4f::mul(cxv, ay), Simd4f::mul(ax, cyv)), bw);
    const Simd4f t2 = Simd4f::mul(Simd4f::sub(Simd4f::mul(cyv, aw), Simd4f::mul(ay, cwv)), bx);
    const Simd4f nz = Simd4f::add(Simd4f::add(t0, t1), t2);
    Simd4m m = Simd4f::cmple(nz, vzero);
    if (!keep_le) m = Simd4f::mask_not(m);
    return Simd4f::movemask(m);
  };

  // Branchless index emission: `f.indices` has room for all `max_triangles`
  // triangles, so before triangle `t` at least 3 slots remain at `out`.
  auto tri = [&](u32 a, u32 b, u32 c) GX_LAMBDA_INLINE {
    bool keep = !(any_skip && (sk[a] | sk[b] | sk[c]));
    if (cull != 0) {
      const float nz = (cx[a] * cw[c] - cx[c] * cw[a]) * cy[b] + (cx[c] * cy[a] - cx[a] * cy[c]) * cw[b] +
                       (cy[c] * cw[a] - cy[a] * cw[c]) * cx[b];
      keep = keep && ((nz <= 0.0f) == keep_le);
    }
    out[0] = base + a, out[1] = base + b, out[2] = base + c;
    out += keep ? 3 : 0;
  };

  // Lines and points become quads of the configured width (in 1/6 pixels).
  const u32 lp = bp_[BP_LINE_POINT_WIDTH];
  auto quad_from = [&](u32 src, float dx, float dy, u32 pair_src, float pdx, float pdy) {
    // Appends 4 vertices: src +/- (dx, dy) and pair_src +/- (pdx, pdy) (NDC offsets, scaled by w).
    const u32 q = static_cast<u32>(f.vertices.size());
    const Vertex a = f.vertices[base + src], b = f.vertices[base + pair_src];
    Vertex v[4] = {a, a, b, b};
    v[0].pos[0] -= dx * a.pos[3], v[0].pos[1] -= dy * a.pos[3];
    v[1].pos[0] += dx * a.pos[3], v[1].pos[1] += dy * a.pos[3];
    v[2].pos[0] -= pdx * b.pos[3], v[2].pos[1] -= pdy * b.pos[3];
    v[3].pos[0] += pdx * b.pos[3], v[3].pos[1] += pdy * b.pos[3];
    f.vertices.insert(f.vertices.end(), v, v + 4);
    f.indices.insert(f.indices.end(), {q, q + 1, q + 2, q + 1, q + 3, q + 2});
  };
  auto line = [&](u32 a, u32 b) {
    if (sk[a] || sk[b]) return;
    const float width = static_cast<float>(bits(lp, 0, 8)) / 6.0f;
    const Vertex& va = f.vertices[base + a];
    const Vertex& vb = f.vertices[base + b];
    const float ax = va.pos[0] / va.pos[3], ay = va.pos[1] / va.pos[3];
    const float bx = vb.pos[0] / vb.pos[3], by = vb.pos[1] / vb.pos[3];
    // Expand perpendicular to the major axis (in pixels), half the width each side.
    const float px = std::abs(bx - ax) * vp.efb_width, py = std::abs(by - ay) * kEfbHeight;
    const float dx = py > px ? width / vp.efb_width : 0.0f;
    const float dy = py > px ? 0.0f : width / kEfbHeight;
    quad_from(a, dx, dy, b, dx, dy);
  };
  auto point = [&](u32 a) {
    if (sk[a]) return;
    const float size = static_cast<float>(bits(lp, 8, 8)) / 6.0f;
    const float dx = size / vp.efb_width, dy = size / kEfbHeight;
    // Top edge (a - dy) and bottom edge (a + dy), each spanning -dx..+dx.
    const u32 q = static_cast<u32>(f.vertices.size());
    const Vertex v = f.vertices[base + a];
    Vertex c[4] = {v, v, v, v};
    const float w = v.pos[3];
    c[0].pos[0] -= dx * w, c[0].pos[1] += dy * w;
    c[1].pos[0] += dx * w, c[1].pos[1] += dy * w;
    c[2].pos[0] -= dx * w, c[2].pos[1] -= dy * w;
    c[3].pos[0] += dx * w, c[3].pos[1] -= dy * w;
    f.vertices.insert(f.vertices.end(), c, c + 4);
    f.indices.insert(f.indices.end(), {q, q + 1, q + 2, q + 1, q + 3, q + 2});
  };

  switch (primitive) {
    case 0:  // quads
    case 1:  // quads (2)
      if (cull == 0 && !any_skip) {
        for (u32 i = 0; i + 4 <= count; i += 4) {
          const u32 bi = base + i;
          out[0] = bi, out[1] = bi + 1, out[2] = bi + 2;
          out[3] = bi, out[4] = bi + 2, out[5] = bi + 3;
          out += 6;
        }
      } else {
        for (u32 i = 0; i + 4 <= count; i += 4) {
          tri(i, i + 1, i + 2);
          tri(i, i + 2, i + 3);
        }
      }
      break;
    case 2:  // triangles
      if (cull == 0 && !any_skip) {
        for (u32 i = 0; i + 3 <= count; i += 3) {
          const u32 bi = base + i;
          out[0] = bi, out[1] = bi + 1, out[2] = bi + 2;
          out += 3;
        }
      } else {
        for (u32 i = 0; i + 3 <= count; i += 3) tri(i, i + 1, i + 2);
      }
      break;
    case 3:  // triangle strip
      if (cull == 0 && !any_skip) {
        u32 i = 0;
        for (; i + 4 <= count; i += 2) {
          const u32 bi = base + i;
          out[0] = bi, out[1] = bi + 1, out[2] = bi + 2;
          out[3] = bi + 1, out[4] = bi + 3, out[5] = bi + 2;
          out += 6;
        }
        if (i + 3 <= count) {
          const u32 bi = base + i;
          out[0] = bi, out[1] = bi + 1, out[2] = bi + 2;
          out += 3;
        }
      } else if (cull != 0) {
        // 4-wide SIMD strip culling: exact even/odd vertex ordering per lane.
        u32 i = 0;
        for (; i + 6 <= count; i += 4) {
          Simd4f ax, bx, cxv, ay, by, cyv, aw, bw, cwv;
          Simd4f::strip_shuffle(Simd4f::load(cx + i), Simd4f::load(cx + i + 2), ax, bx, cxv);
          Simd4f::strip_shuffle(Simd4f::load(cy + i), Simd4f::load(cy + i + 2), ay, by, cyv);
          Simd4f::strip_shuffle(Simd4f::load(cw + i), Simd4f::load(cw + i + 2), aw, bw, cwv);
          u32 m = keep_mask4(ax, ay, aw, bx, by, bw, cxv, cyv, cwv);
          if (m == 0) continue;
          if (any_skip) [[unlikely]] {
            if (sk[i] | sk[i + 1] | sk[i + 2]) m &= ~1u;
            if (sk[i + 1] | sk[i + 3] | sk[i + 2]) m &= ~2u;
            if (sk[i + 2] | sk[i + 3] | sk[i + 4]) m &= ~4u;
            if (sk[i + 3] | sk[i + 5] | sk[i + 4]) m &= ~8u;
          }
          const u32 bi = base + i;
          out[0] = bi, out[1] = bi + 1, out[2] = bi + 2;
          out += (m & 1u) ? 3 : 0;
          out[0] = bi + 1, out[1] = bi + 3, out[2] = bi + 2;
          out += (m & 2u) ? 3 : 0;
          out[0] = bi + 2, out[1] = bi + 3, out[2] = bi + 4;
          out += (m & 4u) ? 3 : 0;
          out[0] = bi + 3, out[1] = bi + 5, out[2] = bi + 4;
          out += (m & 8u) ? 3 : 0;
        }
        for (; i + 3 <= count; ++i) {
          if (i & 1) tri(i, i + 2, i + 1);
          else tri(i, i + 1, i + 2);
        }
      } else {
        for (u32 i = 0; i + 3 <= count; ++i) {
          if (i & 1) tri(i, i + 2, i + 1);
          else tri(i, i + 1, i + 2);
        }
      }
      break;
    case 4:  // triangle fan
      if (cull == 0 && !any_skip) {
        for (u32 i = 1; i + 2 <= count; ++i) {
          out[0] = base, out[1] = base + i, out[2] = base + i + 1;
          out += 3;
        }
      } else if (cull != 0 && (!any_skip || !sk[0])) {
        const Simd4f ax = Simd4f::splat(cx[0]), ay = Simd4f::splat(cy[0]), aw = Simd4f::splat(cw[0]);
        u32 i = 1;
        for (; i + 5 <= count; i += 4) {
          u32 m = keep_mask4(ax, ay, aw, Simd4f::load(cx + i), Simd4f::load(cy + i), Simd4f::load(cw + i),
                             Simd4f::load(cx + i + 1), Simd4f::load(cy + i + 1), Simd4f::load(cw + i + 1));
          if (m == 0) continue;
          for (u32 k = 0; k < 4; ++k) {
            const bool keep = ((m & (1u << k)) != 0) && !(any_skip && (sk[i + k] | sk[i + k + 1]));
            out[0] = base, out[1] = base + i + k, out[2] = base + i + k + 1;
            out += keep ? 3 : 0;
          }
        }
        for (; i + 2 <= count; ++i) tri(0, i, i + 1);
      } else {
        for (u32 i = 1; i + 2 <= count; ++i) tri(0, i, i + 1);
      }
      break;
    case 5:  // lines
      for (u32 i = 0; i + 2 <= count; i += 2) line(i, i + 1);
      break;
    case 6:  // line strip
      for (u32 i = 0; i + 2 <= count; ++i) line(i, i + 1);
      break;
    case 7:  // points
      for (u32 i = 0; i < count; ++i) point(i);
      break;
    default: break;
  }
  if (max_triangles) f.indices.resize(static_cast<std::size_t>(out - f.indices.data()));
}

}  // namespace gx
