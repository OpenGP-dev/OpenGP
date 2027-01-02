// SPDX-License-Identifier: GPL-3.0-or-later
//
// Decoders ported from Dolphin's TextureDecoder_Generic.cpp,
// TextureDecoder_Util.h and LookUpTables.h (Copyright Dolphin Emulator
// Project, GPL-2.0-or-later).

#include "gx/texture.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <memory>

#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define GX_TEX_NEON 1
#endif

namespace gx {

namespace {

u32 rgba(u32 r, u32 g, u32 b, u32 a) { return r | (g << 8) | (b << 16) | (a << 24); }
u32 c3(u32 v) { return (v << 5) | (v << 2) | (v >> 1); }
u32 c4(u32 v) { return (v << 4) | v; }
u32 c5(u32 v) { return (v << 3) | (v >> 2); }
u32 c6(u32 v) { return (v << 2) | (v >> 4); }
inline u16 raw16(const u8* p) {
  u16 v;
  std::memcpy(&v, p, 2);
  return v;
}
inline u16 be16(const u8* p) { return static_cast<u16>((p[0] << 8) | p[1]); }

// Two bytes, alpha first.
inline u32 decode_ia8(const u8* p) { return rgba(p[1], p[1], p[1], p[0]); }
u32 decode_rgb565(u32 v) { return rgba(c5(v >> 11), c6((v >> 5) & 0x3F), c5(v & 0x1F), 0xFF); }
u32 decode_rgb5a3(u32 v) {
  if (v & 0x8000) return rgba(c5((v >> 10) & 0x1F), c5((v >> 5) & 0x1F), c5(v & 0x1F), 0xFF);
  return rgba(c4((v >> 8) & 0xF), c4((v >> 4) & 0xF), c4(v & 0xF), c3((v >> 12) & 0x7));
}

struct PixelPair {
  u32 a, b;
};

// Native-endian-indexed 64K LUTs for RGB565 and RGB5A3: eliminate per-pixel
// byte-swaps, shifts, masks and branches (100% bit-exact with decode_rgb*).
const u32* rgb565_lut() {
  static const std::unique_ptr<u32[]> lut = [] {
    auto t = std::make_unique<u32[]>(65536);
    for (u32 raw = 0; raw < 65536; ++raw) {
      const u32 be = std::endian::native == std::endian::little ? (((raw & 0xFFu) << 8) | (raw >> 8)) : raw;
      t[raw] = decode_rgb565(be);
    }
    return t;
  }();
  return lut.get();
}

const u32* rgb5a3_lut() {
  static const std::unique_ptr<u32[]> lut = [] {
    auto t = std::make_unique<u32[]>(65536);
    for (u32 raw = 0; raw < 65536; ++raw) {
      const u32 be = std::endian::native == std::endian::little ? (((raw & 0xFFu) << 8) | (raw >> 8)) : raw;
      t[raw] = decode_rgb5a3(be);
    }
    return t;
  }();
  return lut.get();
}

// 256-entry byte-pair LUT for I4 (2 KiB, L1-resident).
const PixelPair* i4_lut() {
  static const std::array<PixelPair, 256> lut = [] {
    std::array<PixelPair, 256> t{};
    for (u32 v = 0; v < 256; ++v) {
      const u32 i1 = c4(v >> 4), i2 = c4(v & 0xF);
      t[v] = {rgba(i1, i1, i1, i1), rgba(i2, i2, i2, i2)};
    }
    return t;
  }();
  return lut.data();
}

// 256-entry LUT for IA4 (1 KiB, L1-resident).
const u32* ia4_lut() {
  static const std::array<u32, 256> lut = [] {
    std::array<u32, 256> t{};
    for (u32 v = 0; v < 256; ++v) {
      const u32 a = c4(v >> 4), l = c4(v & 0xF);
      t[v] = rgba(l, l, l, a);
    }
    return t;
  }();
  return lut.data();
}

void decode_palette_table(u32* out, u32 count, const u8* tlut, TlutFormat format) {
  if (!tlut) {
    std::memset(out, 0, count * sizeof(u32));
    return;
  }
  switch (format) {
    case TlutFormat::IA8:
      for (u32 i = 0; i < count; ++i) out[i] = decode_ia8(tlut + 2 * i);
      break;
    case TlutFormat::RGB565: {
      const u32* lut = rgb565_lut();
      for (u32 i = 0; i < count; ++i) out[i] = lut[raw16(tlut + 2 * i)];
      break;
    }
    case TlutFormat::RGB5A3: {
      const u32* lut = rgb5a3_lut();
      for (u32 i = 0; i < count; ++i) out[i] = lut[raw16(tlut + 2 * i)];
      break;
    }
    default: std::memset(out, 0, count * sizeof(u32)); break;
  }
}

// One 4x4 CMPR (S3TC-like) sub-block. The GameCube decodes it differently
// from PC DXT1: colour 3 in the 3-colour mode is the average, transparent.
inline void decode_dxt_block(u32* dst, const u8* src, u32 pitch) {
  const u32 c1 = be16(src), c2 = be16(src + 2);
  const u32 b1 = c5(c1 & 0x1F), b2 = c5(c2 & 0x1F);
  const u32 g1 = c6((c1 >> 5) & 0x3F), g2 = c6((c2 >> 5) & 0x3F);
  const u32 r1 = c5((c1 >> 11) & 0x1F), r2 = c5((c2 >> 11) & 0x1F);
  auto blend = [](u32 a, u32 b) { return (a * 3 + b * 5) >> 3; };  // 3/8 blend, close to 1/3
  u32 colors[4];
  colors[0] = rgba(r1, g1, b1, 255);
  colors[1] = rgba(r2, g2, b2, 255);
  if (c1 > c2) {
    colors[2] = rgba(blend(r2, r1), blend(g2, g1), blend(b2, b1), 255);
    colors[3] = rgba(blend(r1, r2), blend(g1, g2), blend(b1, b2), 255);
  } else {
    colors[2] = rgba((r1 + r2) / 2, (g1 + g2) / 2, (b1 + b2) / 2, 255);
    colors[3] = rgba((r1 + r2) / 2, (g1 + g2) / 2, (b1 + b2) / 2, 0);
  }
  for (u32 y = 0; y < 4; ++y) {
    const u8 val = src[4 + y];
    dst[0] = colors[val >> 6];
    dst[1] = colors[(val >> 4) & 3];
    dst[2] = colors[(val >> 2) & 3];
    dst[3] = colors[val & 3];
    dst += pitch;
  }
}

// Decodes a whole block-padded level of `width` x `height` (multiples of
// the block size) into `dst` with a pitch of `width`.
void decode_padded(u32* __restrict dst, const u8* __restrict src, TexFormat format, u32 width, u32 height,
                   const u8* __restrict tlut, TlutFormat tf) {
  switch (format) {
    case TexFormat::I4: {
      const PixelPair* lut = i4_lut();
      for (u32 y = 0; y < height; y += 8) {
        u32* row_base = dst + std::size_t{y} * width;
        for (u32 x = 0; x < width; x += 8) {
          u32* row = row_base + x;
          for (u32 iy = 0; iy < 8; ++iy, src += 4, row += width) {
            std::memcpy(row + 0, &lut[src[0]], 8);
            std::memcpy(row + 2, &lut[src[1]], 8);
            std::memcpy(row + 4, &lut[src[2]], 8);
            std::memcpy(row + 6, &lut[src[3]], 8);
          }
        }
      }
      break;
    }
    case TexFormat::I8:
      for (u32 y = 0; y < height; y += 4) {
        u32* row_base = dst + std::size_t{y} * width;
        for (u32 x = 0; x < width; x += 8) {
          u32* row = row_base + x;
          for (u32 iy = 0; iy < 4; ++iy, src += 8, row += width) {
#if defined(GX_TEX_NEON)
            const uint8x8_t v = vld1_u8(src);
            const uint8x8x4_t q = {{v, v, v, v}};
            vst4_u8(reinterpret_cast<u8*>(row), q);
#else
            for (u32 ix = 0; ix < 8; ++ix) row[ix] = u32{src[ix]} * 0x01010101u;
#endif
          }
        }
      }
      break;
    case TexFormat::IA4: {
      const u32* lut = ia4_lut();
      for (u32 y = 0; y < height; y += 4) {
        u32* row_base = dst + std::size_t{y} * width;
        for (u32 x = 0; x < width; x += 8) {
          u32* row = row_base + x;
          for (u32 iy = 0; iy < 4; ++iy, src += 8, row += width) {
            row[0] = lut[src[0]];
            row[1] = lut[src[1]];
            row[2] = lut[src[2]];
            row[3] = lut[src[3]];
            row[4] = lut[src[4]];
            row[5] = lut[src[5]];
            row[6] = lut[src[6]];
            row[7] = lut[src[7]];
          }
        }
      }
      break;
    }
    case TexFormat::IA8:
      for (u32 y = 0; y < height; y += 4) {
        u32* row_base = dst + std::size_t{y} * width;
        for (u32 x = 0; x < width; x += 4) {
          u32* row = row_base + x;
#if defined(GX_TEX_NEON)
          for (u32 pair = 0; pair < 2; ++pair, src += 16, row += 2 * width) {
            const uint8x8x2_t al = vld2_u8(src);
            const uint8x8_t a = al.val[0], l = al.val[1];
            const uint8x8_t ll0 = vzip1_u8(l, l), ll1 = vzip2_u8(l, l);
            const uint8x8_t la0 = vzip1_u8(l, a), la1 = vzip2_u8(l, a);
            const uint16x4_t u_ll0 = vreinterpret_u16_u8(ll0), u_la0 = vreinterpret_u16_u8(la0);
            const uint16x4_t u_ll1 = vreinterpret_u16_u8(ll1), u_la1 = vreinterpret_u16_u8(la1);
            vst1q_u16(reinterpret_cast<u16*>(row), vcombine_u16(vzip1_u16(u_ll0, u_la0), vzip2_u16(u_ll0, u_la0)));
            vst1q_u16(reinterpret_cast<u16*>(row + width),
                      vcombine_u16(vzip1_u16(u_ll1, u_la1), vzip2_u16(u_ll1, u_la1)));
          }
#else
          for (u32 iy = 0; iy < 4; ++iy, src += 8, row += width) {
            row[0] = decode_ia8(src);
            row[1] = decode_ia8(src + 2);
            row[2] = decode_ia8(src + 4);
            row[3] = decode_ia8(src + 6);
          }
#endif
        }
      }
      break;
    case TexFormat::RGB565: {
#if defined(GX_TEX_NEON)
      const uint16x8_t m31 = vdupq_n_u16(0x1Fu), m63 = vdupq_n_u16(0x3Fu);
      const uint8x8_t alpha = vdup_n_u8(0xFFu);
      for (u32 y = 0; y < height; y += 4) {
        u32* row_base = dst + std::size_t{y} * width;
        for (u32 x = 0; x < width; x += 4) {
          u32* row = row_base + x;
          for (u32 pair = 0; pair < 2; ++pair, src += 16, row += 2 * width) {
            const uint16x8_t v = vreinterpretq_u16_u8(vrev16q_u8(vld1q_u8(src)));
            const uint8x8_t r5 = vmovn_u16(vshrq_n_u16(v, 11));
            const uint8x8_t g6 = vmovn_u16(vandq_u16(vshrq_n_u16(v, 5), m63));
            const uint8x8_t b5 = vmovn_u16(vandq_u16(v, m31));
            const uint8x8_t r = vorr_u8(vshl_n_u8(r5, 3), vshr_n_u8(r5, 2));
            const uint8x8_t g = vorr_u8(vshl_n_u8(g6, 2), vshr_n_u8(g6, 4));
            const uint8x8_t b = vorr_u8(vshl_n_u8(b5, 3), vshr_n_u8(b5, 2));
            const uint8x8x4_t pix = {{r, g, b, alpha}};
            alignas(16) u32 tmp[8];
            vst4_u8(reinterpret_cast<u8*>(tmp), pix);
            std::memcpy(row, tmp, 16);
            std::memcpy(row + width, tmp + 4, 16);
          }
        }
      }
#else
      const u32* lut = rgb565_lut();
      for (u32 y = 0; y < height; y += 4) {
        u32* row_base = dst + std::size_t{y} * width;
        for (u32 x = 0; x < width; x += 4) {
          u32* row = row_base + x;
          for (u32 iy = 0; iy < 4; ++iy, src += 8, row += width) {
            row[0] = lut[raw16(src)];
            row[1] = lut[raw16(src + 2)];
            row[2] = lut[raw16(src + 4)];
            row[3] = lut[raw16(src + 6)];
          }
        }
      }
#endif
      break;
    }
    case TexFormat::RGB5A3: {
#if defined(GX_TEX_NEON)
      const uint16x8_t m31 = vdupq_n_u16(0x1Fu), m15 = vdupq_n_u16(0x0Fu), m7 = vdupq_n_u16(0x07u);
      const uint16x8_t hi_bit = vdupq_n_u16(0x8000u);
      const uint8x8_t ff = vdup_n_u8(0xFFu);
      for (u32 y = 0; y < height; y += 4) {
        u32* row_base = dst + std::size_t{y} * width;
        for (u32 x = 0; x < width; x += 4) {
          u32* row = row_base + x;
          for (u32 pair = 0; pair < 2; ++pair, src += 16, row += 2 * width) {
            const uint16x8_t v = vreinterpretq_u16_u8(vrev16q_u8(vld1q_u8(src)));
            const uint8x8_t opaque = vmovn_u16(vtstq_u16(v, hi_bit));
            // Opaque 555: bits 10..14 R, 5..9 G, 0..4 B, A = 255.
            const uint8x8_t r5 = vmovn_u16(vandq_u16(vshrq_n_u16(v, 10), m31));
            const uint8x8_t g5 = vmovn_u16(vandq_u16(vshrq_n_u16(v, 5), m31));
            const uint8x8_t b5 = vmovn_u16(vandq_u16(v, m31));
            const uint8x8_t r_op = vorr_u8(vshl_n_u8(r5, 3), vshr_n_u8(r5, 2));
            const uint8x8_t g_op = vorr_u8(vshl_n_u8(g5, 3), vshr_n_u8(g5, 2));
            const uint8x8_t b_op = vorr_u8(vshl_n_u8(b5, 3), vshr_n_u8(b5, 2));
            // Translucent 3444: bits 12..14 A, 8..11 R, 4..7 G, 0..3 B.
            const uint8x8_t a3 = vmovn_u16(vandq_u16(vshrq_n_u16(v, 12), m7));
            const uint8x8_t r4 = vmovn_u16(vandq_u16(vshrq_n_u16(v, 8), m15));
            const uint8x8_t g4 = vmovn_u16(vandq_u16(vshrq_n_u16(v, 4), m15));
            const uint8x8_t b4 = vmovn_u16(vandq_u16(v, m15));
            const uint8x8_t a_al = vorr_u8(vorr_u8(vshl_n_u8(a3, 5), vshl_n_u8(a3, 2)), vshr_n_u8(a3, 1));
            const uint8x8_t r_al = vorr_u8(vshl_n_u8(r4, 4), r4);
            const uint8x8_t g_al = vorr_u8(vshl_n_u8(g4, 4), g4);
            const uint8x8_t b_al = vorr_u8(vshl_n_u8(b4, 4), b4);
            const uint8x8x4_t pix = {{vbsl_u8(opaque, r_op, r_al), vbsl_u8(opaque, g_op, g_al),
                                      vbsl_u8(opaque, b_op, b_al), vbsl_u8(opaque, ff, a_al)}};
            alignas(16) u32 tmp[8];
            vst4_u8(reinterpret_cast<u8*>(tmp), pix);
            std::memcpy(row, tmp, 16);
            std::memcpy(row + width, tmp + 4, 16);
          }
        }
      }
#else
      const u32* lut = rgb5a3_lut();
      for (u32 y = 0; y < height; y += 4) {
        u32* row_base = dst + std::size_t{y} * width;
        for (u32 x = 0; x < width; x += 4) {
          u32* row = row_base + x;
          for (u32 iy = 0; iy < 4; ++iy, src += 8, row += width) {
            row[0] = lut[raw16(src)];
            row[1] = lut[raw16(src + 2)];
            row[2] = lut[raw16(src + 4)];
            row[3] = lut[raw16(src + 6)];
          }
        }
      }
#endif
      break;
    }
    case TexFormat::RGBA8:
      // 64-byte blocks: 16 alpha/red pairs, then 16 green/blue pairs.
      for (u32 y = 0; y < height; y += 4) {
        u32* row_base = dst + std::size_t{y} * width;
        for (u32 x = 0; x < width; x += 4, src += 64) {
          u32* row = row_base + x;
#if defined(GX_TEX_NEON)
          const uint8x16x2_t ar = vld2q_u8(src);
          const uint8x16x2_t gb = vld2q_u8(src + 32);
          const uint8x16x4_t pix = {{ar.val[1], gb.val[0], gb.val[1], ar.val[0]}};
          alignas(16) u32 tmp[16];
          vst4q_u8(reinterpret_cast<u8*>(tmp), pix);
          std::memcpy(row, tmp, 16);
          std::memcpy(row + width, tmp + 4, 16);
          std::memcpy(row + 2 * width, tmp + 8, 16);
          std::memcpy(row + 3 * width, tmp + 12, 16);
#else
          for (u32 iy = 0; iy < 4; ++iy, row += width) {
            for (u32 ix = 0; ix < 4; ++ix) {
              const u8* ar = src + 2 * (4 * iy + ix);
              const u8* gb = ar + 32;
              row[ix] = rgba(ar[1], gb[0], gb[1], ar[0]);
            }
          }
#endif
        }
      }
      break;
    case TexFormat::C4: {
      u32 pal[16];
      decode_palette_table(pal, 16, tlut, tf);
      if (std::size_t{width} * height <= 64) {
        for (u32 y = 0; y < height; y += 8) {
          u32* row_base = dst + std::size_t{y} * width;
          for (u32 x = 0; x < width; x += 8) {
            u32* row = row_base + x;
            for (u32 iy = 0; iy < 8; ++iy, src += 4, row += width) {
              for (u32 ix = 0; ix < 4; ++ix) {
                const u8 v = src[ix];
                row[2 * ix] = pal[v >> 4];
                row[2 * ix + 1] = pal[v & 0xF];
              }
            }
          }
        }
      } else {
        PixelPair pair_lut[256];
        for (u32 hi = 0; hi < 16; ++hi) {
          const u32 p_hi = pal[hi];
          PixelPair* out = pair_lut + (hi << 4);
          for (u32 lo = 0; lo < 16; ++lo) out[lo] = {p_hi, pal[lo]};
        }
        for (u32 y = 0; y < height; y += 8) {
          u32* row_base = dst + std::size_t{y} * width;
          for (u32 x = 0; x < width; x += 8) {
            u32* row = row_base + x;
            for (u32 iy = 0; iy < 8; ++iy, src += 4, row += width) {
              std::memcpy(row + 0, &pair_lut[src[0]], 8);
              std::memcpy(row + 2, &pair_lut[src[1]], 8);
              std::memcpy(row + 4, &pair_lut[src[2]], 8);
              std::memcpy(row + 6, &pair_lut[src[3]], 8);
            }
          }
        }
      }
      break;
    }
    case TexFormat::C8: {
      u32 pal[256];
      decode_palette_table(pal, 256, tlut, tf);
      for (u32 y = 0; y < height; y += 4) {
        u32* row_base = dst + std::size_t{y} * width;
        for (u32 x = 0; x < width; x += 8) {
          u32* row = row_base + x;
          for (u32 iy = 0; iy < 4; ++iy, src += 8, row += width) {
            row[0] = pal[src[0]];
            row[1] = pal[src[1]];
            row[2] = pal[src[2]];
            row[3] = pal[src[3]];
            row[4] = pal[src[4]];
            row[5] = pal[src[5]];
            row[6] = pal[src[6]];
            row[7] = pal[src[7]];
          }
        }
      }
      break;
    }
    case TexFormat::C14X2: {
      if (!tlut) {
        std::memset(dst, 0, std::size_t{width} * height * sizeof(u32));
        break;
      }
      auto decode_c14 = [&](auto&& lookup) {
        for (u32 y = 0; y < height; y += 4) {
          u32* row_base = dst + std::size_t{y} * width;
          for (u32 x = 0; x < width; x += 4) {
            u32* row = row_base + x;
            for (u32 iy = 0; iy < 4; ++iy, src += 8, row += width) {
              row[0] = lookup(be16(src) & 0x3FFFu);
              row[1] = lookup(be16(src + 2) & 0x3FFFu);
              row[2] = lookup(be16(src + 4) & 0x3FFFu);
              row[3] = lookup(be16(src + 6) & 0x3FFFu);
            }
          }
        }
      };
      switch (tf) {
        case TlutFormat::IA8:
          decode_c14([tlut](u32 idx) { return decode_ia8(tlut + 2 * idx); });
          break;
        case TlutFormat::RGB565: {
          const u32* lut = rgb565_lut();
          decode_c14([tlut, lut](u32 idx) { return lut[raw16(tlut + 2 * idx)]; });
          break;
        }
        case TlutFormat::RGB5A3: {
          const u32* lut = rgb5a3_lut();
          decode_c14([tlut, lut](u32 idx) { return lut[raw16(tlut + 2 * idx)]; });
          break;
        }
        default: std::memset(dst, 0, std::size_t{width} * height * sizeof(u32)); break;
      }
      break;
    }
    case TexFormat::CMPR:
      for (u32 y = 0; y < height; y += 8)
        for (u32 x = 0; x < width; x += 8) {
          decode_dxt_block(dst + std::size_t{y} * width + x, src, width);
          decode_dxt_block(dst + std::size_t{y} * width + x + 4, src + 8, width);
          decode_dxt_block(dst + std::size_t{y + 4} * width + x, src + 16, width);
          decode_dxt_block(dst + std::size_t{y + 4} * width + x + 4, src + 24, width);
          src += 32;
        }
      break;
  }
}

}  // namespace

u32 block_width(TexFormat format) {
  switch (format) {
    case TexFormat::I4:
    case TexFormat::I8:
    case TexFormat::IA4:
    case TexFormat::C4:
    case TexFormat::C8:
    case TexFormat::CMPR: return 8;
    default: return 4;
  }
}

u32 block_height(TexFormat format) {
  switch (format) {
    case TexFormat::I4:
    case TexFormat::C4:
    case TexFormat::CMPR: return 8;
    default: return 4;
  }
}

u32 texture_level_size(TexFormat format, u32 width, u32 height) {
  const u32 bw = block_width(format), bh = block_height(format);
  const u32 blocks = ((width + bw - 1) / bw) * ((height + bh - 1) / bh);
  return blocks * (format == TexFormat::RGBA8 ? 64 : 32);
}

u32 texture_size(TexFormat format, u32 width, u32 height, u32 levels) {
  u32 size = 0;
  for (u32 l = 0; l < levels; ++l) {
    size += texture_level_size(format, width, height);
    width = width > 1 ? width / 2 : 1;
    height = height > 1 ? height / 2 : 1;
  }
  return size;
}

bool is_paletted(TexFormat format) {
  return format == TexFormat::C4 || format == TexFormat::C8 || format == TexFormat::C14X2;
}

u32 palette_entries(TexFormat format) {
  switch (format) {
    case TexFormat::C4: return 16;
    case TexFormat::C8: return 256;
    case TexFormat::C14X2: return 16384;
    default: return 0;
  }
}

bool is_valid_format(u32 format) { return format <= 0x6 || format == 0x8 || format == 0x9 || format == 0xA || format == 0xE; }

void decode_texture(u32* dst, const u8* src, TexFormat format, u32 width, u32 height, const u8* tlut,
                    TlutFormat tlut_format, std::span<u32> scratch) {
  const u32 bw = block_width(format), bh = block_height(format);
  const u32 pw = (width + bw - 1) / bw * bw, ph = (height + bh - 1) / bh * bh;
  if (pw == width && ph == height) {
    decode_padded(dst, src, format, pw, ph, tlut, tlut_format);
    return;
  }
  decode_padded(scratch.data(), src, format, pw, ph, tlut, tlut_format);
  for (u32 y = 0; y < height; ++y)
    std::memcpy(dst + std::size_t{y} * width, scratch.data() + std::size_t{y} * pw, width * sizeof(u32));
}

TexFormat copy_texture_format(CopyFormat format) {
  switch (format) {
    case CopyFormat::R4: return TexFormat::I4;
    case CopyFormat::RA4: return TexFormat::IA4;
    case CopyFormat::RA8:
    case CopyFormat::RG8:
    case CopyFormat::GB8: return TexFormat::IA8;
    case CopyFormat::RGB565: return TexFormat::RGB565;
    case CopyFormat::RGB5A3: return TexFormat::RGB5A3;
    case CopyFormat::RGBA8:
    case CopyFormat::XFB: return TexFormat::RGBA8;
    default: return TexFormat::I8;  // R8, A8, G8, B8
  }
}

bool fades_with_distance(const u32* texels, u32 width, u32 height, u32 levels) {
  // Level 0 nearly all transparent (99%), a smaller level visible (1%).
  auto transparent = [](const u32* level, std::size_t n) {
    std::size_t clear = 0;
    for (std::size_t i = 0; i < n; ++i) clear += (level[i] >> 24) == 0;
    return clear;
  };
  const std::size_t n0 = std::size_t{width} * height;
  if (transparent(texels, n0) * 100 < n0 * 99) return false;
  const u32* level = texels + n0;
  for (u32 l = 1, w = std::max(1u, width / 2), h = std::max(1u, height / 2); l < levels; ++l) {
    const std::size_t n = std::size_t{w} * h;
    if ((n - transparent(level, n)) * 100 >= n) return true;
    level += n;
    w = std::max(1u, w / 2), h = std::max(1u, h / 2);
  }
  return false;
}

}  // namespace gx
