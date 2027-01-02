// SPDX-License-Identifier: GPL-3.0-or-later

#include "os/zlib_inflate.h"

#include <algorithm>
#include <cstdint>

#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#endif

// Match the feature flags libchdr's unity.c compiles miniz with so the header
// matches the linked opengp_chd archive identically.
#define MINIZ_NO_ARCHIVE_APIS
#define MINIZ_NO_DEFLATE_APIS
#define MINIZ_NO_STDIO
#define MINIZ_NO_TIME
#include "miniz.h"

namespace {

// Fast RFC 1950 Adler-32 checksum over [data, data + len).
gekko::u32 adler32_fast(const gekko::u8* data, std::size_t len) {
  constexpr gekko::u32 kMod = 65521u;
  constexpr std::size_t kBlock = 4096u;  // multiple of 16, well below NMAX=5552
  gekko::u32 s1 = 1u;
  gekko::u32 s2 = 0u;

#if defined(__aarch64__) || defined(_M_ARM64)
  static constexpr gekko::u8 kWeightsLo[8] = {16, 15, 14, 13, 12, 11, 10, 9};
  static constexpr gekko::u8 kWeightsHi[8] = {8, 7, 6, 5, 4, 3, 2, 1};
  const uint8x8_t w_lo = vld1_u8(kWeightsLo);
  const uint8x8_t w_hi = vld1_u8(kWeightsHi);

  while (len >= 16u) {
    const std::size_t chunks = std::min(len, kBlock) / 16u;
    uint32x4_t v_s1 = vdupq_n_u32(0);
    uint32x4_t v_ps1 = vdupq_n_u32(0);
    uint32x4_t v_w = vdupq_n_u32(0);

    for (std::size_t c = 0; c < chunks; ++c) {
      const uint8x16_t bytes = vld1q_u8(data);
      data += 16;
      v_ps1 = vaddq_u32(v_ps1, v_s1);
      v_s1 = vpadalq_u16(v_s1, vpaddlq_u8(bytes));
      v_w = vpadalq_u16(v_w, vmull_u8(vget_low_u8(bytes), w_lo));
      v_w = vpadalq_u16(v_w, vmull_u8(vget_high_u8(bytes), w_hi));
    }

    const gekko::u32 block_bytes = static_cast<gekko::u32>(chunks * 16u);
    const gekko::u32 sum_s1 = vaddvq_u32(v_s1);
    const gekko::u32 sum_ps1 = vaddvq_u32(v_ps1);
    const gekko::u32 sum_w = vaddvq_u32(v_w);
    s2 += s1 * block_bytes + sum_ps1 * 16u + sum_w;
    s1 += sum_s1;
    s1 %= kMod;
    s2 %= kMod;
    len -= chunks * 16u;
  }
#endif

  while (len > 0) {
    const std::size_t chunk = std::min(len, kBlock);
    std::size_t i = 0;
    for (; i + 16u <= chunk; i += 16u) {
      gekko::u32 sum = 0;
      gekko::u32 wsum = 0;
      for (int k = 0; k < 16; ++k) {
        const gekko::u32 b = data[i + static_cast<std::size_t>(k)];
        sum += b;
        wsum += b * static_cast<gekko::u32>(16 - k);
      }
      s2 += s1 * 16u + wsum;
      s1 += sum;
    }
    for (; i < chunk; ++i) {
      s1 += data[i];
      s2 += s1;
    }
    s1 %= kMod;
    s2 %= kMod;
    data += chunk;
    len -= chunk;
  }

  return (s2 << 16) | s1;
}

}  // namespace

namespace os {

bool zlib_inflate(const gekko::u8* src, std::size_t src_size, gekko::u8* dst, std::size_t dst_capacity,
                  std::size_t* out_size) {
  if (out_size) *out_size = 0;
  // Minimum valid RFC 1950 zlib stream is 2-byte header + 4-byte Adler-32 trailer.
  if (!src || src_size < 6) return false;
  if (dst_capacity > 0 && !dst) return false;

  // Validate RFC 1950 2-byte zlib header: CM == 8 (deflate), CINFO <= 7
  // (32 KiB max window), FCHECK divisible by 31, and no preset dictionary.
  const gekko::u8 cmf = src[0];
  const gekko::u8 flg = src[1];
  if ((cmf & 0x0Fu) != 8u || (cmf >> 4) > 7u) return false;
  if (((gekko::u32{cmf} * 256u + flg) % 31u) != 0u) return false;
  if ((flg & 0x20u) != 0u) return false;

  // Always pass a valid non-null output pointer (avoiding null pointer
  // arithmetic inside miniz when dst == nullptr and dst_capacity == 0).
  gekko::u8 empty_sentinel = 0;
  gekko::u8* out_ptr = dst ? dst : &empty_sentinel;

  // Run miniz on the raw deflate payload so we can validate the trailing
  // Adler-32 checksum with adler32_fast() instead of miniz's scalar loop.
  tinfl_decompressor decomp;
  tinfl_init(&decomp);
  std::size_t in_bytes = src_size - 2u;
  std::size_t out_bytes = dst_capacity;
  const tinfl_status status = tinfl_decompress(&decomp, src + 2u, &in_bytes, out_ptr, out_ptr, &out_bytes,
                                               TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
  if (status != TINFL_STATUS_DONE) return false;

  // Verify the 4-byte big-endian Adler-32 trailer immediately following the deflate stream.
  const std::size_t trailer_offset = 2u + in_bytes;
  if (trailer_offset + 4u > src_size) return false;
  const gekko::u8* tr = src + trailer_offset;
  const gekko::u32 expected_adler =
      (gekko::u32{tr[0]} << 24) | (gekko::u32{tr[1]} << 16) | (gekko::u32{tr[2]} << 8) | tr[3];
  if (adler32_fast(out_ptr, out_bytes) != expected_adler) return false;

  if (out_size) *out_size = out_bytes;
  return true;
}

}  // namespace os
