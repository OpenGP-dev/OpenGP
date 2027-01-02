// SPDX-License-Identifier: GPL-3.0-or-later
//
// Minimal PNG writer for screenshots: RGBA8, zlib "stored" (uncompressed)
// blocks, so it needs no compression library.

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <memory>

#include "os/utf8.h"
#include "video/renderer.h"

#if defined(__ARM_NEON) && (defined(__aarch64__) || defined(_M_ARM64))
#include <arm_neon.h>
#define OPENGP_PNG_NEON 1
#elif defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#define OPENGP_PNG_SSE2 1
#endif

#if defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#define OPENGP_PNG_ARM_CRC32 1
#endif

namespace video {

namespace {

u32 crc32(const u8* p, std::size_t n, u32 crc = 0) {
  crc = ~crc;
#ifdef OPENGP_PNG_ARM_CRC32
  while (n >= 8) {
    u64 v;
    std::memcpy(&v, p, 8);
    crc = __crc32d(crc, v);
    p += 8;
    n -= 8;
  }
  if (n >= 4) {
    u32 v;
    std::memcpy(&v, p, 4);
    crc = __crc32w(crc, v);
    p += 4;
    n -= 4;
  }
  if (n >= 2) {
    u16 v;
    std::memcpy(&v, p, 2);
    crc = __crc32h(crc, v);
    p += 2;
    n -= 2;
  }
  if (n) crc = __crc32b(crc, *p);
  return ~crc;
#else
  // Slice-by-8 IEEE 802.3 CRC-32 tables (8 KiB total).
  static const auto tables = [] {
    std::array<std::array<u32, 256>, 8> t{};
    for (u32 i = 0; i < 256; ++i) {
      u32 c = i;
      for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
      t[0][i] = c;
    }
    for (std::size_t s = 1; s < 8; ++s)
      for (u32 i = 0; i < 256; ++i) t[s][i] = (t[s - 1][i] >> 8) ^ t[0][t[s - 1][i] & 0xFF];
    return t;
  }();
  if constexpr (std::endian::native == std::endian::little) {
    while (n >= 8) {
      u32 lo, hi;
      std::memcpy(&lo, p, 4);
      std::memcpy(&hi, p + 4, 4);
      lo ^= crc;
      crc = tables[7][lo & 0xFF] ^ tables[6][(lo >> 8) & 0xFF] ^ tables[5][(lo >> 16) & 0xFF] ^
            tables[4][lo >> 24] ^ tables[3][hi & 0xFF] ^ tables[2][(hi >> 8) & 0xFF] ^
            tables[1][(hi >> 16) & 0xFF] ^ tables[0][hi >> 24];
      p += 8;
      n -= 8;
    }
  }
  for (std::size_t i = 0; i < n; ++i) crc = tables[0][(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
  return ~crc;
#endif
}

// Updates a running Adler-32 checksum (bit-exact with byte-by-byte modulo 65521).
// Batches up to NMAX = 5552 bytes between modulo reductions, using SIMD where
// available to accumulate 16 bytes per iteration without 32-bit overflow.
void adler32_update(u32& a, u32& b, const u8* p, std::size_t n) {
  constexpr u32 kMod = 65521;
  constexpr std::size_t kNMax = 5552;  // largest n with 255*n*(n+1)/2 + (n+1)*(kMod-1) < 2^32

  while (n > 0) {
    std::size_t chunk = std::min(n, kNMax);
    n -= chunk;

#ifdef OPENGP_PNG_NEON
    if (chunk >= 16) {
      const std::size_t blocks = chunk >> 4;
      const std::size_t vec_bytes = blocks << 4;
      static constexpr u8 kWeightsLo[8] = {16, 15, 14, 13, 12, 11, 10, 9};
      static constexpr u8 kWeightsHi[8] = {8, 7, 6, 5, 4, 3, 2, 1};
      const uint8x8_t w_lo = vld1_u8(kWeightsLo);
      const uint8x8_t w_hi = vld1_u8(kWeightsHi);
      uint32x4_t v_s1 = vdupq_n_u32(0);
      uint32x4_t v_s2 = vdupq_n_u32(0);
      uint32x4_t v_ps = vdupq_n_u32(0);
      b += static_cast<u32>(vec_bytes) * a;
      for (std::size_t i = 0; i < blocks; ++i, p += 16) {
        v_ps = vaddq_u32(v_ps, v_s1);
        const uint8x16_t bytes = vld1q_u8(p);
        v_s1 = vpadalq_u16(v_s1, vpaddlq_u8(bytes));
        uint16x8_t w = vmull_u8(vget_low_u8(bytes), w_lo);
        w = vmlal_u8(w, vget_high_u8(bytes), w_hi);
        v_s2 = vpadalq_u16(v_s2, w);
      }
      a += vaddvq_u32(v_s1);
      b += (vaddvq_u32(v_ps) << 4) + vaddvq_u32(v_s2);
      chunk -= vec_bytes;
    }
#elif defined(OPENGP_PNG_SSE2)
    if (chunk >= 16) {
      const std::size_t blocks = chunk >> 4;
      const std::size_t vec_bytes = blocks << 4;
      const __m128i zero = _mm_setzero_si128();
      const __m128i w_lo = _mm_setr_epi16(16, 15, 14, 13, 12, 11, 10, 9);
      const __m128i w_hi = _mm_setr_epi16(8, 7, 6, 5, 4, 3, 2, 1);
      __m128i v_s1 = zero;
      __m128i v_s2 = zero;
      __m128i v_ps = zero;
      b += static_cast<u32>(vec_bytes) * a;
      for (std::size_t i = 0; i < blocks; ++i, p += 16) {
        v_ps = _mm_add_epi32(v_ps, v_s1);
        const __m128i bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
        v_s1 = _mm_add_epi32(v_s1, _mm_sad_epu8(bytes, zero));
        const __m128i lo = _mm_unpacklo_epi8(bytes, zero);
        const __m128i hi = _mm_unpackhi_epi8(bytes, zero);
        v_s2 = _mm_add_epi32(v_s2, _mm_madd_epi16(lo, w_lo));
        v_s2 = _mm_add_epi32(v_s2, _mm_madd_epi16(hi, w_hi));
      }
      auto hsum_u32 = [](__m128i v) -> u32 {
        __m128i hi64 = _mm_unpackhi_epi64(v, v);
        __m128i sum64 = _mm_add_epi32(v, hi64);
        __m128i hi32 = _mm_shuffle_epi32(sum64, _MM_SHUFFLE(1, 1, 1, 1));
        return static_cast<u32>(_mm_cvtsi128_si32(_mm_add_epi32(sum64, hi32)));
      };
      a += hsum_u32(v_s1);
      b += (hsum_u32(v_ps) << 4) + hsum_u32(v_s2);
      chunk -= vec_bytes;
    }
#else
    while (chunk >= 16) {
      for (int i = 0; i < 16; ++i) {
        a += p[i];
        b += a;
      }
      p += 16;
      chunk -= 16;
    }
#endif
    while (chunk > 0) {
      a += *p++;
      b += a;
      --chunk;
    }
    a %= kMod;
    b %= kMod;
  }
}

inline void put_be32(u8* dst, u32 x) {
  dst[0] = static_cast<u8>(x >> 24);
  dst[1] = static_cast<u8>(x >> 16);
  dst[2] = static_cast<u8>(x >> 8);
  dst[3] = static_cast<u8>(x);
}

}  // namespace

bool write_png(const std::string& path, const Image& image) {
  if (image.width == 0 || image.height == 0) return false;
  const std::size_t stride = std::size_t{image.width} * 4;
  if (image.rgba.size() < stride * image.height) return false;

  std::FILE* f = os::fopen_utf8(path, "wb");
  if (!f) return false;

  const std::size_t raw_size = (stride + 1) * image.height;
  const std::size_t num_blocks = (raw_size + 65534) / 65535;
  const std::size_t idat_len = 2 + num_blocks * 5 + raw_size + 4;

  // Header: PNG signature (8) + IHDR chunk (25) + IDAT header & zlib prefix (10) = 43 bytes.
  u8 head[43];
  static constexpr u8 kSig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
  std::memcpy(head, kSig, 8);
  put_be32(head + 8, 13);
  std::memcpy(head + 12, "IHDR", 4);
  put_be32(head + 16, image.width);
  put_be32(head + 20, image.height);
  static constexpr u8 kIhdrTail[5] = {8, 6, 0, 0, 0};  // 8-bit RGBA
  std::memcpy(head + 24, kIhdrTail, 5);
  put_be32(head + 29, crc32(head + 12, 17));
  put_be32(head + 33, static_cast<u32>(idat_len));
  std::memcpy(head + 37, "IDAT", 4);
  head[41] = 0x78;
  head[42] = 0x01;

  // Stream zlib stored blocks through a 1 MiB L2-resident output buffer (zero
  // multi-tens-of-MB allocations and minimal write() syscalls), computing
  // Adler-32 and CRC-32 on each 64 KiB block while it is hot in cache.
  constexpr std::size_t kMaxBlock = 65535;
  constexpr std::size_t kChunkBufCap = 1024 * 1024;
  std::setvbuf(f, nullptr, _IONBF, 0);
  std::unique_ptr<u8[]> out_buf(new u8[kChunkBufCap]);
  std::size_t out_pos = 0;

  bool ok = true;
  auto flush_out = [&] {
    if (ok && out_pos > 0) {
      ok = std::fwrite(out_buf.get(), 1, out_pos, f) == out_pos;
      out_pos = 0;
    }
  };

  std::memcpy(out_buf.get(), head, sizeof(head));
  out_pos = sizeof(head);
  u32 idat_crc = crc32(head + 37, 6);  // "IDAT" + zlib header {0x78, 0x01}

  u32 adler_a = 1, adler_b = 0;
  std::size_t raw_left = raw_size;
  std::size_t block_cap = std::min(kMaxBlock, raw_left);
  std::size_t pos = 0;
  // Reserve space for the current stored block directly inside out_buf.
  if (out_pos + 5 + block_cap > kChunkBufCap) flush_out();
  u8* block = out_buf.get() + out_pos;

  auto flush_block = [&] {
    if (!ok || pos == 0) return;
    block[0] = pos == raw_left ? 1 : 0;
    block[1] = static_cast<u8>(pos);
    block[2] = static_cast<u8>(pos >> 8);
    block[3] = static_cast<u8>(~pos);
    block[4] = static_cast<u8>(~pos >> 8);
    adler32_update(adler_a, adler_b, block + 5, pos);
    idat_crc = crc32(block, 5 + pos, idat_crc);
    out_pos += 5 + pos;
    raw_left -= pos;
    block_cap = std::min(kMaxBlock, raw_left);
    pos = 0;
    if (raw_left > 0) {
      if (out_pos + 5 + block_cap > kChunkBufCap) flush_out();
      block = out_buf.get() + out_pos;
    }
  };

  auto emit_raw = [&](const u8* src, std::size_t len) {
    while (ok && len > 0) {
      const std::size_t take = std::min(len, block_cap - pos);
      std::memcpy(block + 5 + pos, src, take);
      src += take;
      len -= take;
      pos += take;
      if (pos == block_cap) flush_block();
    }
  };

  const u8 filter_zero = 0;
  const u8* rgba = image.rgba.data();
  for (u32 y = 0; ok && y < image.height; ++y) {
    emit_raw(&filter_zero, 1);
    emit_raw(rgba + static_cast<std::size_t>(y) * stride, stride);
  }
  flush_block();

  // Trailer: Adler-32 (4) + IDAT CRC (4) + IEND chunk (12) = 20 bytes.
  if (ok) {
    if (out_pos + 20 > kChunkBufCap) flush_out();
    u8* tail = out_buf.get() + out_pos;
    put_be32(tail, (adler_b << 16) | adler_a);
    idat_crc = crc32(tail, 4, idat_crc);
    put_be32(tail + 4, idat_crc);
    put_be32(tail + 8, 0);
    std::memcpy(tail + 12, "IEND", 4);
    put_be32(tail + 16, crc32(tail + 12, 4));
    out_pos += 20;
    flush_out();
  }
  if (std::fclose(f) != 0) ok = false;
  return ok;
}

}  // namespace video
