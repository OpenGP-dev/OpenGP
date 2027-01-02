// SPDX-License-Identifier: GPL-3.0-or-later
//
// Textures: telling mipmaps that make a texture fade in with distance (an
// effect) from downscaled copies (gx::fades_with_distance).
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

#include "gx/texture.h"

using namespace gx;

namespace {

gekko::u32 rgba(gekko::u32 r, gekko::u32 g, gekko::u32 b, gekko::u32 a) { return r | (g << 8) | (b << 16) | (a << 24); }

gekko::u16 ref_be16(const gekko::u8* p) { return static_cast<gekko::u16>((gekko::u16{p[0]} << 8) | p[1]); }
gekko::u8 ref_expand3(gekko::u32 v) { return static_cast<gekko::u8>((v << 5) | (v << 2) | (v >> 1)); }
gekko::u8 ref_expand4(gekko::u32 v) { return static_cast<gekko::u8>((v << 4) | v); }
gekko::u8 ref_expand5(gekko::u32 v) { return static_cast<gekko::u8>((v << 3) | (v >> 2)); }
gekko::u8 ref_expand6(gekko::u32 v) { return static_cast<gekko::u8>((v << 2) | (v >> 4)); }

gekko::u32 ref_rgb565(gekko::u16 v) {
  return rgba(ref_expand5(v >> 11), ref_expand6((v >> 5) & 0x3F), ref_expand5(v & 0x1F), 255);
}

gekko::u32 ref_rgb5a3(gekko::u16 v) {
  if (v & 0x8000) return rgba(ref_expand5((v >> 10) & 0x1F), ref_expand5((v >> 5) & 0x1F), ref_expand5(v & 0x1F), 255);
  return rgba(ref_expand4((v >> 8) & 0xF), ref_expand4((v >> 4) & 0xF), ref_expand4(v & 0xF),
              ref_expand3((v >> 12) & 0x7));
}

gekko::u32 ref_tlut(const gekko::u8* tlut, TlutFormat fmt, gekko::u32 index) {
  if (!tlut) return 0;
  const gekko::u16 v = ref_be16(tlut + index * 2);
  switch (fmt) {
    case TlutFormat::IA8: {
      const gekko::u8 i = static_cast<gekko::u8>(v), a = static_cast<gekko::u8>(v >> 8);
      return rgba(i, i, i, a);
    }
    case TlutFormat::RGB565: return ref_rgb565(v);
    case TlutFormat::RGB5A3: return ref_rgb5a3(v);
  }
  return 0;
}

// Standalone scalar reference decoder matching the GX tiled texture layout.
void ref_decode_texture(gekko::u32* out, const gekko::u8* src, TexFormat format, gekko::u32 width, gekko::u32 height,
                        const gekko::u8* tlut, TlutFormat tlut_format) {
  const gekko::u32 bw = block_width(format), bh = block_height(format);
  const gekko::u32 bx_count = (width + bw - 1) / bw, by_count = (height + bh - 1) / bh;
  auto put = [&](gekko::u32 x, gekko::u32 y, gekko::u32 px) {
    if (x < width && y < height) out[y * width + x] = px;
  };
  for (gekko::u32 by = 0; by < by_count; ++by) {
    for (gekko::u32 bx = 0; bx < bx_count; ++bx) {
      const gekko::u32 x0 = bx * bw, y0 = by * bh;
      switch (format) {
        case TexFormat::I4:
          for (gekko::u32 y = 0; y < 8; ++y)
            for (gekko::u32 x = 0; x < 8; x += 2) {
              const gekko::u8 b = *src++;
              const gekko::u8 hi = ref_expand4(b >> 4), lo = ref_expand4(b & 0xF);
              put(x0 + x, y0 + y, rgba(hi, hi, hi, hi));
              put(x0 + x + 1, y0 + y, rgba(lo, lo, lo, lo));
            }
          break;
        case TexFormat::I8:
          for (gekko::u32 y = 0; y < 4; ++y)
            for (gekko::u32 x = 0; x < 8; ++x) {
              const gekko::u8 v = *src++;
              put(x0 + x, y0 + y, rgba(v, v, v, v));
            }
          break;
        case TexFormat::IA4:
          for (gekko::u32 y = 0; y < 4; ++y)
            for (gekko::u32 x = 0; x < 8; ++x) {
              const gekko::u8 b = *src++;
              const gekko::u8 i = ref_expand4(b & 0xF), a = ref_expand4(b >> 4);
              put(x0 + x, y0 + y, rgba(i, i, i, a));
            }
          break;
        case TexFormat::IA8:
          for (gekko::u32 y = 0; y < 4; ++y)
            for (gekko::u32 x = 0; x < 4; ++x) {
              const gekko::u8 a = src[0], i = src[1];
              src += 2;
              put(x0 + x, y0 + y, rgba(i, i, i, a));
            }
          break;
        case TexFormat::RGB565:
          for (gekko::u32 y = 0; y < 4; ++y)
            for (gekko::u32 x = 0; x < 4; ++x, src += 2) put(x0 + x, y0 + y, ref_rgb565(ref_be16(src)));
          break;
        case TexFormat::RGB5A3:
          for (gekko::u32 y = 0; y < 4; ++y)
            for (gekko::u32 x = 0; x < 4; ++x, src += 2) put(x0 + x, y0 + y, ref_rgb5a3(ref_be16(src)));
          break;
        case TexFormat::RGBA8:
          for (gekko::u32 y = 0; y < 4; ++y)
            for (gekko::u32 x = 0; x < 4; ++x) {
              const gekko::u32 idx = (y * 4 + x) * 2;
              put(x0 + x, y0 + y, rgba(src[idx + 1], src[32 + idx], src[32 + idx + 1], src[idx]));
            }
          src += 64;
          break;
        case TexFormat::C4:
          for (gekko::u32 y = 0; y < 8; ++y)
            for (gekko::u32 x = 0; x < 8; x += 2) {
              const gekko::u8 b = *src++;
              put(x0 + x, y0 + y, ref_tlut(tlut, tlut_format, b >> 4));
              put(x0 + x + 1, y0 + y, ref_tlut(tlut, tlut_format, b & 0xF));
            }
          break;
        case TexFormat::C8:
          for (gekko::u32 y = 0; y < 4; ++y)
            for (gekko::u32 x = 0; x < 8; ++x) put(x0 + x, y0 + y, ref_tlut(tlut, tlut_format, *src++));
          break;
        case TexFormat::C14X2:
          for (gekko::u32 y = 0; y < 4; ++y)
            for (gekko::u32 x = 0; x < 4; ++x, src += 2)
              put(x0 + x, y0 + y, ref_tlut(tlut, tlut_format, ref_be16(src) & 0x3FFF));
          break;
        case TexFormat::CMPR:
          for (gekko::u32 sy = 0; sy < 8; sy += 4)
            for (gekko::u32 sx = 0; sx < 8; sx += 4, src += 8) {
              const gekko::u16 c0 = ref_be16(src), c1 = ref_be16(src + 2);
              const gekko::u8 r0 = ref_expand5(c0 >> 11), g0 = ref_expand6((c0 >> 5) & 0x3F), b0 = ref_expand5(c0 & 0x1F);
              const gekko::u8 r1 = ref_expand5(c1 >> 11), g1 = ref_expand6((c1 >> 5) & 0x3F), b1 = ref_expand5(c1 & 0x1F);
              gekko::u32 p[4] = {rgba(r0, g0, b0, 255), rgba(r1, g1, b1, 255), 0, 0};
              if (c0 > c1) {
                p[2] = rgba((5 * r0 + 3 * r1) >> 3, (5 * g0 + 3 * g1) >> 3, (5 * b0 + 3 * b1) >> 3, 255);
                p[3] = rgba((3 * r0 + 5 * r1) >> 3, (3 * g0 + 5 * g1) >> 3, (3 * b0 + 5 * b1) >> 3, 255);
              } else {
                p[2] = rgba((r0 + r1) / 2, (g0 + g1) / 2, (b0 + b1) / 2, 255);
                p[3] = rgba((r0 + r1) / 2, (g0 + g1) / 2, (b0 + b1) / 2, 0);
              }
              for (gekko::u32 y = 0; y < 4; ++y) {
                const gekko::u8 bits = src[4 + y];
                for (gekko::u32 x = 0; x < 4; ++x) put(x0 + sx + x, y0 + sy + y, p[(bits >> (6 - 2 * x)) & 3]);
              }
            }
          break;
      }
    }
  }
}

void fill_pattern(std::vector<gekko::u8>& buf, gekko::u64 seed) {
  gekko::u64 s = seed;
  for (gekko::u8& b : buf) {
    s = s * 6364136223846793005ull + 1442695040888963407ull;
    b = static_cast<gekko::u8>(s >> 56);
  }
}

// A smooth 64x64 picture and its levels, each a 2x2 box average of the one above.
std::vector<gekko::u32> box_filtered(gekko::u32 levels) {
  std::vector<gekko::u32> t;
  for (gekko::u32 y = 0; y < 64; ++y)
    for (gekko::u32 x = 0; x < 64; ++x) t.push_back(rgba(x * 4, y * 4, (x + y) * 2, 255));
  std::size_t prev = 0;
  for (gekko::u32 l = 1, w = 32; l < levels; ++l, w /= 2) {
    const std::size_t here = t.size();
    for (gekko::u32 y = 0; y < w; ++y) {
      for (gekko::u32 x = 0; x < w; ++x) {
        gekko::u32 out = 0;
        for (gekko::u32 k = 0; k < 32; k += 8) {
          auto c = [&](gekko::u32 dx, gekko::u32 dy) { return (t[prev + (2 * y + dy) * (2 * w) + 2 * x + dx] >> k) & 0xFF; };
          out |= ((c(0, 0) + c(1, 0) + c(0, 1) + c(1, 1) + 2) / 4) << k;
        }
        t.push_back(out);
      }
    }
    prev = here;
  }
  return t;
}

}  // namespace

TEST_CASE("downscaled mipmaps are not an effect") {
  const auto t = box_filtered(7);
  CHECK_FALSE(fades_with_distance(t.data(), 64, 64, 7));
  CHECK_FALSE(fades_with_distance(t.data(), 64, 64, 1));
}

TEST_CASE("a transparent level 0 over visible arcs is an effect (GP 2's rainbows)") {
  // Level 0 invisible everywhere; level 1 opaque on one row in eight.
  std::vector<gekko::u32> t(128 * 128, rgba(145, 130, 116, 0));
  for (gekko::u32 y = 0; y < 64; ++y)
    for (gekko::u32 x = 0; x < 64; ++x) t.push_back(rgba(145, 130, 116, y % 8 == 0 ? 255 : 0));
  CHECK(fades_with_distance(t.data(), 128, 128, 2));
}

TEST_CASE("levels compressed apart, or of another colour, are not flagged") {
  auto t = box_filtered(7);
  for (std::size_t i = 64 * 64; i < 64 * 64 + 32 * 32; ++i) t[i] = rgba(255, 0, 0, 255);
  CHECK_FALSE(fades_with_distance(t.data(), 64, 64, 7));
}

TEST_CASE("a transparent texture with transparent levels is not flagged") {
  std::vector<gekko::u32> t(64 * 64 + 32 * 32, rgba(1, 2, 3, 0));
  CHECK_FALSE(fades_with_distance(t.data(), 64, 64, 2));
}

TEST_CASE("all 11 GX texture formats decode bit-exact across aligned and odd dimensions") {
  constexpr TexFormat kFormats[] = {
      TexFormat::I4,     TexFormat::I8,    TexFormat::IA4,  TexFormat::IA8, TexFormat::RGB565, TexFormat::RGB5A3,
      TexFormat::RGBA8,  TexFormat::C4,    TexFormat::C8,   TexFormat::C14X2, TexFormat::CMPR,
  };
  constexpr TlutFormat kTlutFormats[] = {TlutFormat::IA8, TlutFormat::RGB565, TlutFormat::RGB5A3};
  constexpr std::pair<gekko::u32, gekko::u32> kSizes[] = {{1, 1}, {7, 5}, {13, 19}, {33, 17}, {64, 64}, {128, 128}};

  std::vector<gekko::u8> tlut(16384 * 2);
  fill_pattern(tlut, 0xCAFEBABE12345678ull);
  std::vector<gekko::u32> scratch;

  for (TexFormat fmt : kFormats) {
    const gekko::u32 n_tluts = is_paletted(fmt) ? 3u : 1u;
    for (gekko::u32 tf_i = 0; tf_i < n_tluts; ++tf_i) {
      const TlutFormat tlut_fmt = kTlutFormats[tf_i];
      for (auto [w, h] : kSizes) {
        std::vector<gekko::u8> src(texture_level_size(fmt, w, h));
        fill_pattern(src, 0x1000003ull * static_cast<gekko::u32>(fmt) + w * 97 + h * 13 + tf_i);
        std::vector<gekko::u32> got(std::size_t{w} * h, 0xDEADBEEFu);
        std::vector<gekko::u32> expected(std::size_t{w} * h, 0xCAFEBABEu);
        const gekko::u32 pw = (w + 7) & ~7u, ph = (h + 7) & ~7u;
        if (scratch.size() < std::size_t{pw} * ph) scratch.resize(std::size_t{pw} * ph);
        decode_texture(got.data(), src.data(), fmt, w, h, tlut.data(), tlut_fmt, scratch);
        ref_decode_texture(expected.data(), src.data(), fmt, w, h, tlut.data(), tlut_fmt);
        REQUIRE(std::memcmp(got.data(), expected.data(), got.size() * sizeof(gekko::u32)) == 0);
      }
    }
  }
}

TEST_CASE("exhaustive codepoint bit-exactness for RGB565, RGB5A3, IA8, I4, I8, IA4, C4, and C8") {
  std::vector<gekko::u32> scratch(256 * 256);

  // Exhaustive 65,536 16-bit codepoints packed in 256x256 blocks (4x4 pixels per block).
  std::vector<gekko::u8> all16(65536 * 2);
  for (gekko::u32 v = 0; v < 65536; ++v) {
    all16[v * 2] = static_cast<gekko::u8>(v >> 8);
    all16[v * 2 + 1] = static_cast<gekko::u8>(v & 0xFF);
  }
  for (TexFormat fmt : {TexFormat::RGB565, TexFormat::RGB5A3, TexFormat::IA8}) {
    std::vector<gekko::u32> got(65536), expected(65536);
    decode_texture(got.data(), all16.data(), fmt, 256, 256, nullptr, TlutFormat::IA8, scratch);
    ref_decode_texture(expected.data(), all16.data(), fmt, 256, 256, nullptr, TlutFormat::IA8);
    REQUIRE(std::memcmp(got.data(), expected.data(), got.size() * sizeof(gekko::u32)) == 0);
  }

  // Exhaustive 256 byte values for I4 (256 nibble pairs -> 32x16), I8/IA4/C8 (256 bytes -> 16x16), C4 (32x16).
  std::vector<gekko::u8> all8(256);
  for (gekko::u32 v = 0; v < 256; ++v) all8[v] = static_cast<gekko::u8>(v);
  std::vector<gekko::u8> tlut(256 * 2);
  fill_pattern(tlut, 0x9E3779B97F4A7C15ull);

  for (TexFormat fmt : {TexFormat::I4, TexFormat::C4}) {
    for (TlutFormat tf : {TlutFormat::IA8, TlutFormat::RGB565, TlutFormat::RGB5A3}) {
      std::vector<gekko::u32> got(32 * 16), expected(32 * 16);
      decode_texture(got.data(), all8.data(), fmt, 32, 16, tlut.data(), tf, scratch);
      ref_decode_texture(expected.data(), all8.data(), fmt, 32, 16, tlut.data(), tf);
      REQUIRE(std::memcmp(got.data(), expected.data(), got.size() * sizeof(gekko::u32)) == 0);
    }
  }
  for (TexFormat fmt : {TexFormat::I8, TexFormat::IA4, TexFormat::C8}) {
    for (TlutFormat tf : {TlutFormat::IA8, TlutFormat::RGB565, TlutFormat::RGB5A3}) {
      std::vector<gekko::u32> got(16 * 16), expected(16 * 16);
      decode_texture(got.data(), all8.data(), fmt, 16, 16, tlut.data(), tf, scratch);
      ref_decode_texture(expected.data(), all8.data(), fmt, 16, 16, tlut.data(), tf);
      REQUIRE(std::memcmp(got.data(), expected.data(), got.size() * sizeof(gekko::u32)) == 0);
    }
  }
}
