// SPDX-License-Identifier: GPL-3.0-or-later

#include "disc/sha1.h"

#include <cstring>

#if defined(__aarch64__) && !defined(__AARCH64EB__) && (defined(__ARM_FEATURE_CRYPTO) || defined(__ARM_FEATURE_SHA2))
#define OPENGP_SHA1_ARM64 1
#include <arm_neon.h>
#elif (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
#define OPENGP_SHA1_X86 1
#include <immintrin.h>
#if !(defined(__SHA__) && defined(__SSSE3__) && defined(__SSE4_1__))
#ifdef _WIN32
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#endif
#endif

namespace disc {

namespace {

using gekko::u32;
using gekko::u64;
using gekko::u8;

#if !defined(OPENGP_SHA1_ARM64) && !(defined(OPENGP_SHA1_X86) && defined(__SHA__) && defined(__SSSE3__) && defined(__SSE4_1__))
constexpr u32 rotl(u32 x, int n) { return (x << n) | (x >> (32 - n)); }

void process_blocks_scalar(u32 h[5], const u8* p, std::size_t num_blocks) {
  for (std::size_t blk = 0; blk < num_blocks; ++blk, p += 64) {
    u32 w[80];
    for (int i = 0; i < 16; ++i)
      w[i] = (u32{p[4 * i]} << 24) | (u32{p[4 * i + 1]} << 16) | (u32{p[4 * i + 2]} << 8) | p[4 * i + 3];
    for (int i = 16; i < 80; ++i) w[i] = rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

    u32 a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 20; ++i) {
      const u32 t = rotl(a, 5) + ((b & c) | (~b & d)) + e + 0x5A827999u + w[i];
      e = d;
      d = c;
      c = rotl(b, 30);
      b = a;
      a = t;
    }
    for (int i = 20; i < 40; ++i) {
      const u32 t = rotl(a, 5) + (b ^ c ^ d) + e + 0x6ED9EBA1u + w[i];
      e = d;
      d = c;
      c = rotl(b, 30);
      b = a;
      a = t;
    }
    for (int i = 40; i < 60; ++i) {
      const u32 t = rotl(a, 5) + ((b & c) | (b & d) | (c & d)) + e + 0x8F1BBCDCu + w[i];
      e = d;
      d = c;
      c = rotl(b, 30);
      b = a;
      a = t;
    }
    for (int i = 60; i < 80; ++i) {
      const u32 t = rotl(a, 5) + (b ^ c ^ d) + e + 0xCA62C1D6u + w[i];
      e = d;
      d = c;
      c = rotl(b, 30);
      b = a;
      a = t;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
  }
}
#endif

#if defined(OPENGP_SHA1_ARM64)
void process_blocks_arm64(u32 h[5], const u8* p, std::size_t num_blocks) {
  const uint32x4_t k0 = vdupq_n_u32(0x5A827999u);
  const uint32x4_t k1 = vdupq_n_u32(0x6ED9EBA1u);
  const uint32x4_t k2 = vdupq_n_u32(0x8F1BBCDCu);
  const uint32x4_t k3 = vdupq_n_u32(0xCA62C1D6u);

  uint32x4_t abcd = vld1q_u32(h);
  u32 e0 = h[4];

  for (std::size_t blk = 0; blk < num_blocks; ++blk, p += 64) {
    const uint32x4_t abcd_saved = abcd;
    const u32 e0_saved = e0;

    uint32x4_t msg0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 0)));
    uint32x4_t msg1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 16)));
    uint32x4_t msg2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 32)));
    uint32x4_t msg3 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 48)));

    uint32x4_t tmp0 = vaddq_u32(msg0, k0);
    uint32x4_t tmp1 = vaddq_u32(msg1, k0);
    u32 e1;

    // Rounds 0..3
    e1 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1cq_u32(abcd, e0, tmp0);
    tmp0 = vaddq_u32(msg2, k0);
    msg0 = vsha1su1q_u32(vsha1su0q_u32(msg0, msg1, msg2), msg3);

    // Rounds 4..7
    e0 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1cq_u32(abcd, e1, tmp1);
    tmp1 = vaddq_u32(msg3, k0);
    msg1 = vsha1su1q_u32(vsha1su0q_u32(msg1, msg2, msg3), msg0);

    // Rounds 8..11
    e1 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1cq_u32(abcd, e0, tmp0);
    tmp0 = vaddq_u32(msg0, k0);
    msg2 = vsha1su1q_u32(vsha1su0q_u32(msg2, msg3, msg0), msg1);

    // Rounds 12..15
    e0 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1cq_u32(abcd, e1, tmp1);
    tmp1 = vaddq_u32(msg1, k1);
    msg3 = vsha1su1q_u32(vsha1su0q_u32(msg3, msg0, msg1), msg2);

    // Rounds 16..19
    e1 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1cq_u32(abcd, e0, tmp0);
    tmp0 = vaddq_u32(msg2, k1);
    msg0 = vsha1su1q_u32(vsha1su0q_u32(msg0, msg1, msg2), msg3);

    // Rounds 20..23
    e0 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1pq_u32(abcd, e1, tmp1);
    tmp1 = vaddq_u32(msg3, k1);
    msg1 = vsha1su1q_u32(vsha1su0q_u32(msg1, msg2, msg3), msg0);

    // Rounds 24..27
    e1 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1pq_u32(abcd, e0, tmp0);
    tmp0 = vaddq_u32(msg0, k1);
    msg2 = vsha1su1q_u32(vsha1su0q_u32(msg2, msg3, msg0), msg1);

    // Rounds 28..31
    e0 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1pq_u32(abcd, e1, tmp1);
    tmp1 = vaddq_u32(msg1, k1);
    msg3 = vsha1su1q_u32(vsha1su0q_u32(msg3, msg0, msg1), msg2);

    // Rounds 32..35
    e1 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1pq_u32(abcd, e0, tmp0);
    tmp0 = vaddq_u32(msg2, k2);
    msg0 = vsha1su1q_u32(vsha1su0q_u32(msg0, msg1, msg2), msg3);

    // Rounds 36..39
    e0 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1pq_u32(abcd, e1, tmp1);
    tmp1 = vaddq_u32(msg3, k2);
    msg1 = vsha1su1q_u32(vsha1su0q_u32(msg1, msg2, msg3), msg0);

    // Rounds 40..43
    e1 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1mq_u32(abcd, e0, tmp0);
    tmp0 = vaddq_u32(msg0, k2);
    msg2 = vsha1su1q_u32(vsha1su0q_u32(msg2, msg3, msg0), msg1);

    // Rounds 44..47
    e0 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1mq_u32(abcd, e1, tmp1);
    tmp1 = vaddq_u32(msg1, k2);
    msg3 = vsha1su1q_u32(vsha1su0q_u32(msg3, msg0, msg1), msg2);

    // Rounds 48..51
    e1 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1mq_u32(abcd, e0, tmp0);
    tmp0 = vaddq_u32(msg2, k2);
    msg0 = vsha1su1q_u32(vsha1su0q_u32(msg0, msg1, msg2), msg3);

    // Rounds 52..55
    e0 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1mq_u32(abcd, e1, tmp1);
    tmp1 = vaddq_u32(msg3, k3);
    msg1 = vsha1su1q_u32(vsha1su0q_u32(msg1, msg2, msg3), msg0);

    // Rounds 56..59
    e1 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1mq_u32(abcd, e0, tmp0);
    tmp0 = vaddq_u32(msg0, k3);
    msg2 = vsha1su1q_u32(vsha1su0q_u32(msg2, msg3, msg0), msg1);

    // Rounds 60..63
    e0 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1pq_u32(abcd, e1, tmp1);
    tmp1 = vaddq_u32(msg1, k3);
    msg3 = vsha1su1q_u32(vsha1su0q_u32(msg3, msg0, msg1), msg2);

    // Rounds 64..67
    e1 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1pq_u32(abcd, e0, tmp0);
    tmp0 = vaddq_u32(msg2, k3);

    // Rounds 68..71
    e0 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1pq_u32(abcd, e1, tmp1);
    tmp1 = vaddq_u32(msg3, k3);

    // Rounds 72..75
    e1 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1pq_u32(abcd, e0, tmp0);

    // Rounds 76..79
    e0 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
    abcd = vsha1pq_u32(abcd, e1, tmp1);

    abcd = vaddq_u32(abcd, abcd_saved);
    e0 += e0_saved;
  }

  vst1q_u32(h, abcd);
  h[4] = e0;
}
#endif

#if defined(OPENGP_SHA1_X86)
#if !(defined(__SHA__) && defined(__SSSE3__) && defined(__SSE4_1__))
bool cpu_has_x86_sha() {
#ifdef _WIN32
  int info[4] = {};
  __cpuid(info, 0);
  if (info[0] < 7) return false;
  __cpuid(info, 1);
  const bool has_ssse3 = (info[2] & (1 << 9)) != 0;
  const bool has_sse41 = (info[2] & (1 << 19)) != 0;
  __cpuidex(info, 7, 0);
  const bool has_sha = (info[1] & (1 << 29)) != 0;
  return has_ssse3 && has_sse41 && has_sha;
#else
  unsigned eax = 0, ebx = 0, ecx = 0, edx = 0;
  if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx)) return false;
  const bool has_ssse3 = (ecx & (1u << 9)) != 0;
  const bool has_sse41 = (ecx & (1u << 19)) != 0;
  if (!__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx)) return false;
  const bool has_sha = (ebx & (1u << 29)) != 0;
  return has_ssse3 && has_sse41 && has_sha;
#endif
}
#endif

__attribute__((target("sha,ssse3,sse4.1"))) void process_blocks_x86_sha(u32 h[5], const u8* p, std::size_t num_blocks) {
  const __m128i shuf = _mm_set_epi64x(0x0001020304050607LL, 0x08090a0b0c0d0e0fLL);
  __m128i abcd = _mm_set_epi32(static_cast<int>(h[0]), static_cast<int>(h[1]), static_cast<int>(h[2]),
                               static_cast<int>(h[3]));
  __m128i e0 = _mm_set_epi32(static_cast<int>(h[4]), 0, 0, 0);

  for (std::size_t blk = 0; blk < num_blocks; ++blk, p += 64) {
    const __m128i abcd_saved = abcd;
    const __m128i e0_saved = e0;

    // Rounds 0..3
    __m128i msg0 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 0)), shuf);
    e0 = _mm_add_epi32(e0, msg0);
    __m128i e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 0);

    // Rounds 4..7
    __m128i msg1 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 16)), shuf);
    e1 = _mm_sha1nexte_epu32(e1, msg1);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 0);
    msg0 = _mm_sha1msg1_epu32(msg0, msg1);

    // Rounds 8..11
    __m128i msg2 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 32)), shuf);
    e0 = _mm_sha1nexte_epu32(e0, msg2);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 0);
    msg1 = _mm_sha1msg1_epu32(msg1, msg2);
    msg0 = _mm_xor_si128(msg0, msg2);

    // Rounds 12..15
    __m128i msg3 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 48)), shuf);
    e1 = _mm_sha1nexte_epu32(e1, msg3);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 0);
    msg0 = _mm_sha1msg2_epu32(msg0, msg3);
    msg2 = _mm_sha1msg1_epu32(msg2, msg3);
    msg1 = _mm_xor_si128(msg1, msg3);

    // Rounds 16..19
    e0 = _mm_sha1nexte_epu32(e0, msg0);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 0);
    msg1 = _mm_sha1msg2_epu32(msg1, msg0);
    msg3 = _mm_sha1msg1_epu32(msg3, msg0);
    msg2 = _mm_xor_si128(msg2, msg0);

    // Rounds 20..23
    e1 = _mm_sha1nexte_epu32(e1, msg1);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 1);
    msg2 = _mm_sha1msg2_epu32(msg2, msg1);
    msg0 = _mm_sha1msg1_epu32(msg0, msg1);
    msg3 = _mm_xor_si128(msg3, msg1);

    // Rounds 24..27
    e0 = _mm_sha1nexte_epu32(e0, msg2);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 1);
    msg3 = _mm_sha1msg2_epu32(msg3, msg2);
    msg1 = _mm_sha1msg1_epu32(msg1, msg2);
    msg0 = _mm_xor_si128(msg0, msg2);

    // Rounds 28..31
    e1 = _mm_sha1nexte_epu32(e1, msg3);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 1);
    msg0 = _mm_sha1msg2_epu32(msg0, msg3);
    msg2 = _mm_sha1msg1_epu32(msg2, msg3);
    msg1 = _mm_xor_si128(msg1, msg3);

    // Rounds 32..35
    e0 = _mm_sha1nexte_epu32(e0, msg0);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 1);
    msg1 = _mm_sha1msg2_epu32(msg1, msg0);
    msg3 = _mm_sha1msg1_epu32(msg3, msg0);
    msg2 = _mm_xor_si128(msg2, msg0);

    // Rounds 36..39
    e1 = _mm_sha1nexte_epu32(e1, msg1);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 1);
    msg2 = _mm_sha1msg2_epu32(msg2, msg1);
    msg0 = _mm_sha1msg1_epu32(msg0, msg1);
    msg3 = _mm_xor_si128(msg3, msg1);

    // Rounds 40..43
    e0 = _mm_sha1nexte_epu32(e0, msg2);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 2);
    msg3 = _mm_sha1msg2_epu32(msg3, msg2);
    msg1 = _mm_sha1msg1_epu32(msg1, msg2);
    msg0 = _mm_xor_si128(msg0, msg2);

    // Rounds 44..47
    e1 = _mm_sha1nexte_epu32(e1, msg3);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 2);
    msg0 = _mm_sha1msg2_epu32(msg0, msg3);
    msg2 = _mm_sha1msg1_epu32(msg2, msg3);
    msg1 = _mm_xor_si128(msg1, msg3);

    // Rounds 48..51
    e0 = _mm_sha1nexte_epu32(e0, msg0);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 2);
    msg1 = _mm_sha1msg2_epu32(msg1, msg0);
    msg3 = _mm_sha1msg1_epu32(msg3, msg0);
    msg2 = _mm_xor_si128(msg2, msg0);

    // Rounds 52..55
    e1 = _mm_sha1nexte_epu32(e1, msg1);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 2);
    msg2 = _mm_sha1msg2_epu32(msg2, msg1);
    msg0 = _mm_sha1msg1_epu32(msg0, msg1);
    msg3 = _mm_xor_si128(msg3, msg1);

    // Rounds 56..59
    e0 = _mm_sha1nexte_epu32(e0, msg2);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 2);
    msg3 = _mm_sha1msg2_epu32(msg3, msg2);
    msg1 = _mm_sha1msg1_epu32(msg1, msg2);
    msg0 = _mm_xor_si128(msg0, msg2);

    // Rounds 60..63
    e1 = _mm_sha1nexte_epu32(e1, msg3);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 3);
    msg0 = _mm_sha1msg2_epu32(msg0, msg3);
    msg2 = _mm_sha1msg1_epu32(msg2, msg3);
    msg1 = _mm_xor_si128(msg1, msg3);

    // Rounds 64..67
    e0 = _mm_sha1nexte_epu32(e0, msg0);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 3);
    msg1 = _mm_sha1msg2_epu32(msg1, msg0);
    msg3 = _mm_sha1msg1_epu32(msg3, msg0);
    msg2 = _mm_xor_si128(msg2, msg0);

    // Rounds 68..71
    e1 = _mm_sha1nexte_epu32(e1, msg1);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 3);
    msg2 = _mm_sha1msg2_epu32(msg2, msg1);
    msg3 = _mm_xor_si128(msg3, msg1);

    // Rounds 72..75
    e0 = _mm_sha1nexte_epu32(e0, msg2);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 3);
    msg3 = _mm_sha1msg2_epu32(msg3, msg2);

    // Rounds 76..79
    e1 = _mm_sha1nexte_epu32(e1, msg3);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 3);

    e0 = _mm_sha1nexte_epu32(e0, e0_saved);
    abcd = _mm_add_epi32(abcd, abcd_saved);
  }

  _mm_storeu_si128(reinterpret_cast<__m128i*>(h), _mm_shuffle_epi32(abcd, 0x1B));
  h[4] = static_cast<u32>(_mm_extract_epi32(e0, 3));
}
#endif

void process_blocks(u32 h[5], const u8* p, std::size_t num_blocks) {
  if (num_blocks == 0) return;
#if defined(OPENGP_SHA1_ARM64)
  process_blocks_arm64(h, p, num_blocks);
#elif defined(OPENGP_SHA1_X86)
#if defined(__SHA__) && defined(__SSSE3__) && defined(__SSE4_1__)
  process_blocks_x86_sha(h, p, num_blocks);
#else
  static const bool has_sha = cpu_has_x86_sha();
  if (has_sha)
    process_blocks_x86_sha(h, p, num_blocks);
  else
    process_blocks_scalar(h, p, num_blocks);
#endif
#else
  process_blocks_scalar(h, p, num_blocks);
#endif
}

}  // namespace

Sha1Digest sha1(const void* data, std::size_t size) {
  u32 h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
  const u8* p = static_cast<const u8*>(data);
  const std::size_t full_blocks = size / 64;
  const std::size_t full = full_blocks * 64;
  process_blocks(h, p, full_blocks);

  // The tail: the remaining bytes, 0x80, zeros, and the length in bits.
  u8 tail[128] = {};
  const std::size_t rest = size - full;
  if (rest) std::memcpy(tail, p + full, rest);
  tail[rest] = 0x80;
  const std::size_t tail_size = rest < 56 ? 64 : 128;
  const u64 bits = static_cast<u64>(size) * 8;
  for (int i = 0; i < 8; ++i) tail[tail_size - 1 - i] = static_cast<u8>(bits >> (8 * i));
  process_blocks(h, tail, tail_size / 64);

  Sha1Digest out;
  for (int i = 0; i < 5; ++i)
    for (int j = 0; j < 4; ++j) out[4 * i + j] = static_cast<u8>(h[i] >> (24 - 8 * j));
  return out;
}

std::string to_hex(const Sha1Digest& digest) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string s;
  for (u8 b : digest) {
    s += kHex[b >> 4];
    s += kHex[b & 15];
  }
  return s;
}

}  // namespace disc
