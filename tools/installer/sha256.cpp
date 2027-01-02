// SPDX-License-Identifier: GPL-3.0-or-later

#include "sha256.h"

#include <cstdio>
#include <cstring>
#include <memory>

#include "os/utf8.h"

#if (defined(__aarch64__) || defined(_M_ARM64)) && \
    (defined(__ARM_FEATURE_SHA2) || defined(__ARM_FEATURE_CRYPTO)) && \
    (!defined(__BYTE_ORDER__) || __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
#define OPENGP_SHA256_ARM64 1
#include <arm_neon.h>
#elif defined(__x86_64__) || defined(_M_X64)
#define OPENGP_SHA256_X86_64 1
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(__GNUC__) || defined(__clang__)
#include <cpuid.h>
#endif
#endif

namespace installer {

namespace {

alignas(16) constexpr std::uint32_t kK[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

#if defined(OPENGP_SHA256_ARM64)

void compress_arm64(std::uint32_t h[8], const std::uint8_t* p, std::size_t blocks) {
  uint32x4_t abcd = vld1q_u32(h);
  uint32x4_t efgh = vld1q_u32(h + 4);

  auto round4 = [&](uint32x4_t wk) {
    const uint32x4_t prev_abcd = abcd;
    abcd = vsha256hq_u32(abcd, efgh, wk);
    efgh = vsha256h2q_u32(efgh, prev_abcd, wk);
  };

  while (blocks-- > 0) {
    const uint32x4_t saved_abcd = abcd;
    const uint32x4_t saved_efgh = efgh;

    uint32x4_t m0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 0)));
    uint32x4_t m1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 16)));
    uint32x4_t m2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 32)));
    uint32x4_t m3 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 48)));
    p += 64;

    uint32x4_t wk = vaddq_u32(m0, vld1q_u32(kK + 0));
    uint32x4_t wk_next = vaddq_u32(m1, vld1q_u32(kK + 4));

    round4(wk);
    m0 = vsha256su1q_u32(vsha256su0q_u32(m0, m1), m2, m3);
    wk = vaddq_u32(m2, vld1q_u32(kK + 8));
    round4(wk_next);
    m1 = vsha256su1q_u32(vsha256su0q_u32(m1, m2), m3, m0);
    wk_next = vaddq_u32(m3, vld1q_u32(kK + 12));
    round4(wk);
    m2 = vsha256su1q_u32(vsha256su0q_u32(m2, m3), m0, m1);
    wk = vaddq_u32(m0, vld1q_u32(kK + 16));
    round4(wk_next);
    m3 = vsha256su1q_u32(vsha256su0q_u32(m3, m0), m1, m2);
    wk_next = vaddq_u32(m1, vld1q_u32(kK + 20));

    round4(wk);
    m0 = vsha256su1q_u32(vsha256su0q_u32(m0, m1), m2, m3);
    wk = vaddq_u32(m2, vld1q_u32(kK + 24));
    round4(wk_next);
    m1 = vsha256su1q_u32(vsha256su0q_u32(m1, m2), m3, m0);
    wk_next = vaddq_u32(m3, vld1q_u32(kK + 28));
    round4(wk);
    m2 = vsha256su1q_u32(vsha256su0q_u32(m2, m3), m0, m1);
    wk = vaddq_u32(m0, vld1q_u32(kK + 32));
    round4(wk_next);
    m3 = vsha256su1q_u32(vsha256su0q_u32(m3, m0), m1, m2);
    wk_next = vaddq_u32(m1, vld1q_u32(kK + 36));

    round4(wk);
    m0 = vsha256su1q_u32(vsha256su0q_u32(m0, m1), m2, m3);
    wk = vaddq_u32(m2, vld1q_u32(kK + 40));
    round4(wk_next);
    m1 = vsha256su1q_u32(vsha256su0q_u32(m1, m2), m3, m0);
    wk_next = vaddq_u32(m3, vld1q_u32(kK + 44));
    round4(wk);
    m2 = vsha256su1q_u32(vsha256su0q_u32(m2, m3), m0, m1);
    wk = vaddq_u32(m0, vld1q_u32(kK + 48));
    round4(wk_next);
    m3 = vsha256su1q_u32(vsha256su0q_u32(m3, m0), m1, m2);
    wk_next = vaddq_u32(m1, vld1q_u32(kK + 52));

    round4(wk);
    wk = vaddq_u32(m2, vld1q_u32(kK + 56));
    round4(wk_next);
    wk_next = vaddq_u32(m3, vld1q_u32(kK + 60));
    round4(wk);
    round4(wk_next);

    abcd = vaddq_u32(abcd, saved_abcd);
    efgh = vaddq_u32(efgh, saved_efgh);
  }

  vst1q_u32(h, abcd);
  vst1q_u32(h + 4, efgh);
}

#else

inline std::uint32_t rotr(std::uint32_t x, unsigned n) { return (x >> n) | (x << (32 - n)); }

inline std::uint32_t load_be32(const std::uint8_t* p) {
  return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) |
         (std::uint32_t{p[2]} << 8) | std::uint32_t{p[3]};
}

void compress_scalar(std::uint32_t h_state[8], const std::uint8_t* p, std::size_t blocks) {
  auto round = [](std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t& d,
                  std::uint32_t e, std::uint32_t f, std::uint32_t g, std::uint32_t& h,
                  std::uint32_t w, std::uint32_t k) {
    const std::uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
    const std::uint32_t ch = (e & f) ^ (~e & g);
    const std::uint32_t t1 = h + s1 + ch + k + w;
    const std::uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
    const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    d += t1;
    h = t1 + s0 + maj;
  };

  auto next_w = [](std::uint32_t w[16], int i) -> std::uint32_t {
    const std::uint32_t w15 = w[(i + 1) & 15];
    const std::uint32_t w2 = w[(i + 14) & 15];
    const std::uint32_t s0 = rotr(w15, 7) ^ rotr(w15, 18) ^ (w15 >> 3);
    const std::uint32_t s1 = rotr(w2, 17) ^ rotr(w2, 19) ^ (w2 >> 10);
    w[i & 15] += s0 + w[(i + 9) & 15] + s1;
    return w[i & 15];
  };

  while (blocks-- > 0) {
    std::uint32_t w[16];
    for (int i = 0; i < 16; ++i) w[i] = load_be32(p + 4 * i);
    p += 64;

    std::uint32_t a = h_state[0], b = h_state[1], c = h_state[2], d = h_state[3];
    std::uint32_t e = h_state[4], f = h_state[5], g = h_state[6], h = h_state[7];

    for (int i = 0; i < 16; i += 8) {
      round(a, b, c, d, e, f, g, h, w[i + 0], kK[i + 0]);
      round(h, a, b, c, d, e, f, g, w[i + 1], kK[i + 1]);
      round(g, h, a, b, c, d, e, f, w[i + 2], kK[i + 2]);
      round(f, g, h, a, b, c, d, e, w[i + 3], kK[i + 3]);
      round(e, f, g, h, a, b, c, d, w[i + 4], kK[i + 4]);
      round(d, e, f, g, h, a, b, c, w[i + 5], kK[i + 5]);
      round(c, d, e, f, g, h, a, b, w[i + 6], kK[i + 6]);
      round(b, c, d, e, f, g, h, a, w[i + 7], kK[i + 7]);
    }
    for (int i = 16; i < 64; i += 8) {
      round(a, b, c, d, e, f, g, h, next_w(w, i + 0), kK[i + 0]);
      round(h, a, b, c, d, e, f, g, next_w(w, i + 1), kK[i + 1]);
      round(g, h, a, b, c, d, e, f, next_w(w, i + 2), kK[i + 2]);
      round(f, g, h, a, b, c, d, e, next_w(w, i + 3), kK[i + 3]);
      round(e, f, g, h, a, b, c, d, next_w(w, i + 4), kK[i + 4]);
      round(d, e, f, g, h, a, b, c, next_w(w, i + 5), kK[i + 5]);
      round(c, d, e, f, g, h, a, b, next_w(w, i + 6), kK[i + 6]);
      round(b, c, d, e, f, g, h, a, next_w(w, i + 7), kK[i + 7]);
    }

    h_state[0] += a;
    h_state[1] += b;
    h_state[2] += c;
    h_state[3] += d;
    h_state[4] += e;
    h_state[5] += f;
    h_state[6] += g;
    h_state[7] += h;
  }
}

#if defined(OPENGP_SHA256_X86_64) && (defined(__GNUC__) || defined(__clang__))

bool cpu_has_sha_ni() {
#if defined(__SHA__) && defined(__SSSE3__) && defined(__SSE4_1__)
  return true;
#elif defined(_MSC_VER)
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
  unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
  if (__get_cpuid_max(0, nullptr) < 7) return false;
  if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx)) return false;
  const bool has_ssse3 = (ecx & (1u << 9)) != 0;
  const bool has_sse41 = (ecx & (1u << 19)) != 0;
  if (!__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx)) return false;
  const bool has_sha = (ebx & (1u << 29)) != 0;
  return has_ssse3 && has_sse41 && has_sha;
#endif
}

__attribute__((target("sha,ssse3,sse4.1"))) void compress_x86_shani(std::uint32_t h[8],
                                                                    const std::uint8_t* p,
                                                                    std::size_t blocks) {
  __m128i tmp = _mm_loadu_si128(reinterpret_cast<const __m128i*>(h));
  __m128i state1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(h + 4));
  tmp = _mm_shuffle_epi32(tmp, 0xB1);        // [C, D, A, B]
  state1 = _mm_shuffle_epi32(state1, 0x1B);  // [E, F, G, H]
  __m128i state0 = _mm_alignr_epi8(tmp, state1, 8);        // [A, B, E, F]
  state1 = _mm_blend_epi16(state1, tmp, 0xF0);             // [C, D, G, H]

  const __m128i shuf_mask = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);

#define OPENGP_SHANI_ROUND4(msg, r)                                                               \
  do {                                                                                            \
    __m128i wk = _mm_add_epi32((msg), _mm_load_si128(reinterpret_cast<const __m128i*>(kK + (r)))); \
    state1 = _mm_sha256rnds2_epu32(state1, state0, wk);                                           \
    wk = _mm_shuffle_epi32(wk, 0x0E);                                                             \
    state0 = _mm_sha256rnds2_epu32(state0, state1, wk);                                           \
  } while (0)

#define OPENGP_SHANI_SCHED4(m0, m1, m2, m3)                                 \
  do {                                                                      \
    (m0) = _mm_sha256msg1_epu32((m0), (m1));                                \
    (m0) = _mm_add_epi32((m0), _mm_alignr_epi8((m3), (m2), 4));             \
    (m0) = _mm_sha256msg2_epu32((m0), (m3));                                \
  } while (0)

  while (blocks-- > 0) {
    const __m128i saved0 = state0;
    const __m128i saved1 = state1;

    __m128i m0 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 0)), shuf_mask);
    __m128i m1 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 16)), shuf_mask);
    __m128i m2 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 32)), shuf_mask);
    __m128i m3 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 48)), shuf_mask);
    p += 64;

    OPENGP_SHANI_ROUND4(m0, 0);
    OPENGP_SHANI_SCHED4(m0, m1, m2, m3);
    OPENGP_SHANI_ROUND4(m1, 4);
    OPENGP_SHANI_SCHED4(m1, m2, m3, m0);
    OPENGP_SHANI_ROUND4(m2, 8);
    OPENGP_SHANI_SCHED4(m2, m3, m0, m1);
    OPENGP_SHANI_ROUND4(m3, 12);
    OPENGP_SHANI_SCHED4(m3, m0, m1, m2);

    OPENGP_SHANI_ROUND4(m0, 16);
    OPENGP_SHANI_SCHED4(m0, m1, m2, m3);
    OPENGP_SHANI_ROUND4(m1, 20);
    OPENGP_SHANI_SCHED4(m1, m2, m3, m0);
    OPENGP_SHANI_ROUND4(m2, 24);
    OPENGP_SHANI_SCHED4(m2, m3, m0, m1);
    OPENGP_SHANI_ROUND4(m3, 28);
    OPENGP_SHANI_SCHED4(m3, m0, m1, m2);

    OPENGP_SHANI_ROUND4(m0, 32);
    OPENGP_SHANI_SCHED4(m0, m1, m2, m3);
    OPENGP_SHANI_ROUND4(m1, 36);
    OPENGP_SHANI_SCHED4(m1, m2, m3, m0);
    OPENGP_SHANI_ROUND4(m2, 40);
    OPENGP_SHANI_SCHED4(m2, m3, m0, m1);
    OPENGP_SHANI_ROUND4(m3, 44);
    OPENGP_SHANI_SCHED4(m3, m0, m1, m2);

    OPENGP_SHANI_ROUND4(m0, 48);
    OPENGP_SHANI_ROUND4(m1, 52);
    OPENGP_SHANI_ROUND4(m2, 56);
    OPENGP_SHANI_ROUND4(m3, 60);

    state0 = _mm_add_epi32(state0, saved0);
    state1 = _mm_add_epi32(state1, saved1);
  }

#undef OPENGP_SHANI_ROUND4
#undef OPENGP_SHANI_SCHED4

  state0 = _mm_shuffle_epi32(state0, 0x1B);  // [F, E, B, A]
  state1 = _mm_shuffle_epi32(state1, 0xB1);  // [D, C, H, G]
  tmp = _mm_blend_epi16(state0, state1, 0xF0);        // [D, C, B, A]
  state1 = _mm_alignr_epi8(state1, state0, 8);        // [H, G, F, E]
  _mm_storeu_si128(reinterpret_cast<__m128i*>(h), tmp);
  _mm_storeu_si128(reinterpret_cast<__m128i*>(h + 4), state1);
}

#endif  // OPENGP_SHA256_X86_64 && (GNUC || clang)

#endif  // OPENGP_SHA256_ARM64

}  // namespace

void Sha256::compress_blocks(const std::uint8_t* p, std::size_t blocks) {
#if defined(OPENGP_SHA256_ARM64)
  compress_arm64(h_, p, blocks);
#elif defined(OPENGP_SHA256_X86_64) && (defined(__GNUC__) || defined(__clang__))
  static const bool has_sha_ni = cpu_has_sha_ni();
  if (has_sha_ni) {
    compress_x86_shani(h_, p, blocks);
    return;
  }
  compress_scalar(h_, p, blocks);
#else
  compress_scalar(h_, p, blocks);
#endif
}

void Sha256::update(const void* data, std::size_t size) {
  if (size == 0) return;
  const auto* p = static_cast<const std::uint8_t*>(data);
  length_ += size;

  const std::size_t space = sizeof(buf_) - buffered_;
  if (size < space) {
    if (size == 1) {
      buf_[buffered_++] = *p;
    } else {
      std::memcpy(buf_ + buffered_, p, size);
      buffered_ += size;
    }
    return;
  }

  if (buffered_ > 0) {
    std::memcpy(buf_ + buffered_, p, space);
    compress_blocks(buf_, 1);
    buffered_ = 0;
    p += space;
    size -= space;
  }

  if (size >= sizeof(buf_)) {
    const std::size_t blocks = size >> 6;
    compress_blocks(p, blocks);
    const std::size_t consumed = blocks << 6;
    p += consumed;
    size -= consumed;
  }

  if (size > 0) {
    std::memcpy(buf_, p, size);
    buffered_ = size;
  }
}

std::string Sha256::hex() {
  const std::uint64_t bits = length_ * 8;
  std::uint8_t tail[128] = {};
  tail[0] = 0x80;
  const std::size_t pad_len = buffered_ < 56 ? (56 - buffered_) : (120 - buffered_);
  for (int i = 0; i < 8; ++i)
    tail[pad_len + i] = static_cast<std::uint8_t>(bits >> (56 - 8 * i));
  update(tail, pad_len + 8);

  static constexpr char kHex[] = "0123456789abcdef";
  std::string out(64, '\0');
  for (std::size_t w = 0; w < 8; ++w) {
    const std::uint32_t v = h_[w];
    for (int i = 0; i < 8; ++i) out[w * 8 + i] = kHex[(v >> (28 - 4 * i)) & 15u];
  }
  return out;
}

std::string sha256_file(const std::string& path) {
  std::FILE* f = os::fopen_utf8(path, "rb");
  if (!f) return {};
  Sha256 sha;
  constexpr std::size_t kBufSize = 1u << 20;
  std::unique_ptr<std::uint8_t[]> buf(new std::uint8_t[kBufSize]);
  while (true) {
    const std::size_t n = std::fread(buf.get(), 1, kBufSize, f);
    if (n > 0) sha.update(buf.get(), n);
    if (n < kBufSize) {
      const bool had_error = std::ferror(f) != 0;
      std::fclose(f);
      if (had_error) return {};
      return sha.hex();
    }
  }
}

}  // namespace installer
