// SPDX-License-Identifier: GPL-3.0-or-later
//
// The GX front end's vertex pipeline (vertex loader, XF transform, the
// viewport, primitive assembly and the widescreen adjustments), fed random
// vertex formats, attribute layouts, matrices, lights, texture coordinate
// generators and primitives. The vertices and indices of the frames it makes
// must hash to known values: optimisations of this path must not change a
// single bit of what reaches the renderer.
//
// The values hold for x86-64, where every compiler does the same IEEE single
// precision operations in the order written. If a change to the maths is
// intended, update them (and say why in the commit).
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "gx/frontend.h"
#include "gx/regs.h"

using namespace gx;

namespace {

struct Rng {
  u64 s;
  u64 next() {
    u64 z = (s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }
  u32 below(u32 n) { return static_cast<u32>(next() % n); }
  bool chance(u32 percent) { return below(100) < percent; }
  // A finite float in [lo, hi), from 24 random bits.
  float real(float lo, float hi) {
    return lo + (hi - lo) * static_cast<float>(next() >> 40) * (1.0f / 16777216.0f);
  }
};

constexpr u32 kRamSize = 32 << 20;
constexpr u32 kArrayBase = 0x00100000;  // 16 CP arrays of 1 MiB from here
constexpr u32 kArraySize = 1 << 20;

struct Output : FrameOutput {
  std::vector<std::unique_ptr<Frame>> frames, spare;
  void submit(std::unique_ptr<Frame> frame) override { frames.push_back(std::move(frame)); }
  std::unique_ptr<Frame> recycle() override {
    if (spare.empty()) return nullptr;
    auto f = std::move(spare.back());
    spare.pop_back();
    return f;
  }
};

struct Hash {
  u64 h = 0xCBF29CE484222325ull;
  void add(const void* data, std::size_t size) {
    const u8* p = static_cast<const u8*>(data);
    for (std::size_t i = 0; i < size; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
  }
};

constexpr u32 kComponentSize[8] = {1, 1, 2, 2, 4, 4, 4, 4};
constexpr u32 kColorSize[8] = {2, 3, 4, 2, 3, 4, 4, 4};

class Test {
 public:
  explicit Test(u64 seed) : rng_{seed}, ram_(kRamSize) {
    // Arrays: every aligned word a modest float, so float attributes are
    // finite whatever the index; integer formats read their bytes.
    for (u32 a = kArrayBase; a < kArrayBase + 16 * kArraySize; a += 4) put32(a, std::bit_cast<u32>(rng_.real(-64, 64)));
    for (u32 i = 0; i < 16; ++i) {
      cp_[0xA0 + i] = kArrayBase + i * kArraySize;
      cp_[0xB0 + i] = 4 * (1 + rng_.below(16));  // stride: whole words, up to 64 bytes
    }
    frontend_.set_ram(ram_.data(), kRamSize);
    frontend_.set_output(&output_);
    bp(BP_SCISSOR_TL, 0);
    bp(BP_SCISSOR_BR, (639u << 12) | 527u);
    bp(BP_SCISSOR_OFFSET, 0);
  }

  // Draws `draws` random primitives as one frame, with the EFB widened by
  // `side` pixels; returns the frame's hash.
  u64 frame(u32 draws, u32 side, bool game_like = false) {
    game_like_ = game_like;
    frontend_.set_widescreen(side);
    for (u32 d = 0; d < draws; ++d) {
      if (d % 8 == 0) random_xf();
      bp(BP_GENMODE, rng_.below(4) << 14);  // cull mode
      random_draw();
    }
    // Copy to the XFB: ends the frame.
    bp(BP_EFB_TL, 0);
    bp(BP_EFB_WH, 639u | (479u << 10));
    bp(BP_COPY_Y_SCALE, 256);
    bp(BP_EFB_ADDR, 0x00F00000 >> 5);
    bp(BP_TRIGGER_EFB_COPY, 1u << 14);
    REQUIRE(!output_.frames.empty());
    const Frame& f = *output_.frames.back();
    Hash h;
    h.add(f.vertices.data(), f.vertices.size() * sizeof(Vertex));
    h.add(f.indices.data(), f.indices.size() * sizeof(f.indices[0]));
    const u64 counts[2] = {f.vertices.size(), f.indices.size()};
    h.add(counts, sizeof(counts));
    vertices_ += f.vertices.size();
    return h.h;
  }

  u64 vertices() const { return vertices_; }

  // A game frame: draws, a depth peek, a copy to a texture and one to the XFB,
  // each with a clear; its video left out or not (Slow PC mode).
  void whole_frame(bool left_out) {
    frontend_.set_skipping(left_out);
    random_xf();
    bp(BP_GENMODE, 0);
    for (u32 d = 0; d < 20; ++d) random_draw();
    frontend_.efb_read(0x00400000, 0);
    bp(BP_EFB_TL, 0);
    bp(BP_EFB_WH, 255u | (255u << 10));
    bp(BP_EFB_ADDR, 0x00E00000 >> 5);
    bp(BP_TRIGGER_EFB_COPY, 1u << 11);
    bp(BP_EFB_WH, 639u | (479u << 10));
    bp(BP_COPY_Y_SCALE, 256);
    bp(BP_EFB_ADDR, 0x00F00000 >> 5);
    bp(BP_TRIGGER_EFB_COPY, 1u << 14 | 1u << 11);
    frontend_.set_skipping(false);
  }
  const Output& output() const { return output_; }
  const Frontend& frontend() const { return frontend_; }

  // Draws like those the fused loops take (Frontend::draw), as one frame:
  // perspective, up to two regular texture coordinate generators, indexed
  // float attributes; some whose normals or texture coordinates are outside
  // memory, and some lit ones without normals, which use the last one loaded.
  u64 fused_frame(u32 draws, bool generic) {
    frontend_.set_generic_vertices(generic);
    for (u32 d = 0; d < draws; ++d) {
      if (d % 8 == 0) {
        random_xf();
        xff(XF_PROJECTION + 4, -1.0001f), xff(XF_PROJECTION + 5, -0.5f), xf(XF_PROJECTION + 6, 0);
        const bool lit = rng_.chance(70);
        for (u16 c = 0; c < 2; ++c) {
          xf(XF_COLOR0_CTRL + c, static_cast<u32>(rng_.next()) & (lit ? 0x7FFF : 0x41));
          xf(XF_ALPHA0_CTRL + c, rng_.below(2));
        }
        xf(XF_NUM_TEXGENS, lit ? rng_.below(3) : 1);
        constexpr u32 kSources[3] = {0, 1, 5};  // position, normal, texture coordinate 0
        for (u16 i = 0; i < 2; ++i) {
          const u32 source = lit ? kSources[rng_.below(3)] : rng_.below(2) * 5;
          xf(XF_TEXGEN + i, (lit ? rng_.below(4) << 1 : 0) | (source << 7));
        }
      }
      const bool normals = rng_.chance(60), color = rng_.chance(70), tex = rng_.chance(80);
      const u32 lo = (3u << 9) | (normals ? (2 + rng_.below(2)) << 11 : 0) | (color ? (1 + rng_.below(3)) << 13 : 0);
      const u32 hi = tex ? 3 : 0;
      cp_[0x50] = lo, cp_[0x60] = hi, cp_[0x70] = 0x41377009;  // GP 2's: floats and RGBA8 colours
      const u32 base[2] = {cp_[0xA1], cp_[0xA4]};
      if (rng_.chance(10)) cp_[0xA1] = kRamSize - 256;
      if (rng_.chance(10)) cp_[0xA4] = kRamSize - 256;
      const u16 count = static_cast<u16>(3 + rng_.below(40));
      stream_.clear();
      for (u32 v = 0; v < count; ++v) write_vertex(lo, hi, cp_[0x70], 0, 0);
      frontend_.draw(3, 0, count, stream_, cp_);
      cp_[0xA1] = base[0], cp_[0xA4] = base[1];
    }
    return frame(0, 0);
  }

  // The benchmark's workload: what the busiest courses draw most (81% of
  // Arena Stadium's vertices): indexed float positions, an RGBA8 colour and
  // a float texture coordinate, unlit, one texture coordinate generator with
  // dual texture matrices, in strips of 5-7 vertices and some longer ones. Returns the ns per vertex
  // of the fastest of `rounds` frames of `draws` draws.
  double benchmark(u32 draws, u32 rounds, u32 short_percent = 70) {
    bp(BP_EFB_TL, 0);
    bp(BP_EFB_WH, 639u | (479u << 10));
    bp(BP_COPY_Y_SCALE, 256);
    bp(BP_EFB_ADDR, 0x00F00000 >> 5);
    random_xf();
    xf(XF_NUM_COLORS, 1);
    xf(XF_COLOR0_CTRL, 1 << 0);  // material from the vertex, unlit
    xf(XF_ALPHA0_CTRL, 1 << 0);
    xf(XF_COLOR0_CTRL + 1, 0);
    xf(XF_ALPHA0_CTRL + 1, 0);
    xf(XF_DUAL_TEX, 1);  // as GP 2 has it
    xf(XF_NUM_TEXGENS, 1);
    xf(XF_TEXGEN, 5 << 7);  // regular, from texture coordinate 0
    xf(XF_POST_TEXGEN, 0);
    xff(XF_PROJECTION + 0, 1.2f), xff(XF_PROJECTION + 1, 0.0f), xff(XF_PROJECTION + 2, 1.6f);
    xff(XF_PROJECTION + 3, 0.0f), xff(XF_PROJECTION + 4, -1.0001f), xff(XF_PROJECTION + 5, -0.5f);
    xf(XF_PROJECTION + 6, 0);
    cp_[0x50] = (3u << 9) | (3u << 13);  // position and colour 0, index16
    cp_[0x60] = 3;                        // texture coordinate 0, index16
    cp_[0x70] = 0x41377009;  // GP 2's: float positions and texture coordinates, RGBA8 colours
    std::vector<std::vector<u8>> streams;
    std::vector<u16> counts;
    for (u32 d = 0; d < draws; ++d) {
      const u16 count = static_cast<u16>(rng_.chance(short_percent) ? 5 + rng_.below(3) : 20 + rng_.below(40));
      std::vector<u8> st;
      // Meshes index their arrays mostly in order.
      const u32 base = rng_.below(4000);
      for (u32 v = 0; v < count; ++v)
        for (u32 a = 0; a < 3; ++a) {
          const u32 index = base + v;
          st.push_back(static_cast<u8>(index >> 8));
          st.push_back(static_cast<u8>(index));
        }
      streams.push_back(std::move(st));
      counts.push_back(count);
    }
    double best = 1e30;
    for (u32 r = 0; r < rounds; ++r) {
      u64 vertices = 0;
      const auto start = std::chrono::steady_clock::now();
      for (u32 d = 0; d < draws; ++d) {
        frontend_.draw(3, 0, counts[d], streams[d], cp_);  // triangle strip
        vertices += counts[d];
      }
      bp(BP_TRIGGER_EFB_COPY, 1u << 14);
      const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count();
      best = std::min(best, ns / static_cast<double>(vertices));
      for (auto& f : output_.frames) output_.spare.push_back(std::move(f));
      output_.frames.clear();
    }
    return best;
  }

 private:
  static const u8* read(void* context, u32 addr, u32 size) {
    auto* t = static_cast<Test*>(context);
    addr &= 0x1FFFFFFF;
    return u64{addr} + size <= kRamSize ? t->ram_.data() + addr : nullptr;
  }

  void put32(u32 addr, u32 v) {
    for (u32 i = 0; i < 4; ++i) ram_[addr + i] = static_cast<u8>(v >> (24 - 8 * i));
  }
  void bp(u8 reg, u32 value) { frontend_.bp_write(reg, value); }
  void xf(u16 addr, u32 value) {
    const u8 w[4] = {static_cast<u8>(value >> 24), static_cast<u8>(value >> 16), static_cast<u8>(value >> 8),
                     static_cast<u8>(value)};
    frontend_.xf_write(addr, w);
  }
  void xff(u16 addr, float v) { xf(addr, std::bit_cast<u32>(v)); }

  void random_xf() {
    // Position/texture matrices (rows 0-63) and post-transform matrices.
    for (u16 i = 0; i < 64 * 4; ++i) xff(XF_POS_MATRICES + i, (i % 4 == 3) ? rng_.real(-50, 50) : rng_.real(-2, 2));
    for (u16 i = 0; i < 32 * 3; ++i) xff(XF_NORMAL_MATRICES + i, rng_.real(-1.5f, 1.5f));
    for (u16 i = 0; i < 64 * 4; ++i) xff(XF_POST_MATRICES + i, rng_.real(-2, 2));
    for (u16 l = 0; l < 8; ++l) {
      const u16 base = XF_LIGHTS + 16 * l;
      xf(base + 3, static_cast<u32>(rng_.next()));
      for (u16 k = 4; k < 16; ++k) xff(base + k, rng_.real(-100, 100));
    }
    xf(XF_NUM_COLORS, rng_.below(3));
    for (u16 c = 0; c < 2; ++c) {
      xf(XF_AMBIENT0 + c, static_cast<u32>(rng_.next()));
      xf(XF_MATERIAL0 + c, static_cast<u32>(rng_.next()));
      // Light masks, lighting enable, sources, diffuse and attenuation functions.
      xf(XF_COLOR0_CTRL + c, rng_.chance(40) ? static_cast<u32>(rng_.next()) & 0x7FFF : rng_.below(2) << 6 | rng_.below(2));
      xf(XF_ALPHA0_CTRL + c, rng_.chance(30) ? static_cast<u32>(rng_.next()) & 0x7FFF : rng_.below(2));
    }
    xf(XF_DUAL_TEX, rng_.below(2));
    xf(XF_MATRIX_INDEX_A, static_cast<u32>(rng_.next()) & 0x3FFFFFFF);
    xf(XF_MATRIX_INDEX_B, static_cast<u32>(rng_.next()) & 0x00FFFFFF);
    // The game's usual viewport.
    xff(XF_VIEWPORT + 0, 320.0f);
    xff(XF_VIEWPORT + 1, -264.0f);
    xff(XF_VIEWPORT + 2, 16777215.0f);
    xff(XF_VIEWPORT + 3, 342.0f + 320.0f);
    xff(XF_VIEWPORT + 4, 342.0f + 264.0f);
    xff(XF_VIEWPORT + 5, 16777215.0f);
    if (rng_.chance(70)) {  // perspective
      xff(XF_PROJECTION + 0, rng_.real(0.8f, 2.0f));
      xff(XF_PROJECTION + 1, rng_.real(-0.2f, 0.2f));
      xff(XF_PROJECTION + 2, rng_.real(0.8f, 2.0f));
      xff(XF_PROJECTION + 3, rng_.real(-0.2f, 0.2f));
      xff(XF_PROJECTION + 4, rng_.real(-1.01f, -1.0f));
      xff(XF_PROJECTION + 5, rng_.real(-2.0f, -0.1f));
      xf(XF_PROJECTION + 6, 0);
    } else {  // orthographic (2D)
      xff(XF_PROJECTION + 0, rng_.real(0.002f, 0.004f));
      xff(XF_PROJECTION + 1, rng_.real(-1.1f, -0.9f));
      xff(XF_PROJECTION + 2, rng_.real(-0.005f, -0.003f));
      xff(XF_PROJECTION + 3, rng_.real(0.9f, 1.1f));
      xff(XF_PROJECTION + 4, rng_.real(-0.001f, 0.0f));
      xff(XF_PROJECTION + 5, rng_.real(-1.0f, 0.0f));
      xf(XF_PROJECTION + 6, 1);
    }
    const u32 texgens = rng_.below(9);
    xf(XF_NUM_TEXGENS, texgens);
    for (u16 i = 0; i < 8; ++i) {
      // Mostly regular texgens from a texture coordinate or the position.
      u32 v;
      if (rng_.chance(80)) {
        const u32 source = rng_.chance(70) ? 5 + rng_.below(8) : rng_.below(5);
        v = (rng_.below(2) << 1) | (rng_.below(2) << 2) | (source << 7);
      } else {
        // Emboss and colour texgens too (types 1-3; 4-7 are not valid). An
        // emboss generator's source must be an earlier generator.
        const u32 type = 1 + rng_.below(3);
        v = (static_cast<u32>(rng_.next()) & 0x38F8E) | (type << 4);
        if (type == 1) v = i ? v | (rng_.below(i) << 12) : (v & ~0x70u) | (2u << 4);
      }
      xf(XF_TEXGEN + i, v);
      xf(XF_POST_TEXGEN + i, rng_.below(64) | (rng_.below(2) << 8));
    }
  }

  void random_draw() {
    // Vertex descriptor: matrix indices sometimes, a position always.
    u32 lo = rng_.chance(20) ? static_cast<u32>(rng_.next()) & 0x1FF : 0;
    lo |= (1 + rng_.below(3)) << 9;                         // position
    lo |= (rng_.chance(40) ? rng_.below(4) : 0) << 11;      // normal
    lo |= (rng_.chance(60) ? 1 + rng_.below(3) : 0) << 13;  // colour 0
    lo |= (rng_.chance(15) ? 1 + rng_.below(3) : 0) << 15;  // colour 1
    u32 hi = 0;
    for (u32 i = 0; i < 8; ++i)
      if (rng_.chance(i == 0 ? 75 : 12)) hi |= (1 + rng_.below(3)) << (2 * i);
    const u8 vat = static_cast<u8>(rng_.below(8));
    auto fmt = [&](u32 max) { return rng_.below(max); };
    // VAT A: position (count, format, frac), normal (NBT, format, index3), colours, texcoord 0.
    u32 a = rng_.below(2) | (fmt(5) << 1) | (rng_.below(16) << 4);
    a |= (rng_.below(2) << 9) | ((rng_.chance(50) ? 4u : 1 + 2 * rng_.below(2)) << 10);
    a |= fmt(6) << 14 | fmt(6) << 18;
    a |= rng_.below(2) << 21 | fmt(5) << 22 | rng_.below(16) << 25;
    a |= rng_.below(2) << 31;
    u32 b = 0, c = 0;
    const u32 bfields[4] = {0, 9, 18, 27};
    for (u32 sh : bfields) b |= (rng_.below(2) | fmt(5) << 1) << sh;
    for (u32 sh : {4u, 13u, 22u}) b |= rng_.below(16) << sh;
    for (u32 sh : {5u, 14u, 23u}) c |= (rng_.below(2) | fmt(5) << 1) << sh;
    for (u32 sh : {0u, 9u, 18u, 27u}) c |= rng_.below(16) << sh;
    if (game_like_ && rng_.chance(70)) {
      // GP 2's usual layout: indexed or direct float positions, an RGBA8
      // colour 0 (or none), a float texture coordinate 0 (or none).
      lo = ((1 + rng_.below(3)) << 9) | ((rng_.chance(80) ? 1 + rng_.below(3) : 0) << 13);
      hi = rng_.chance(85) ? 1 + rng_.below(3) : 0;
      a = (a & ~0x1FFu) | 1 | (4u << 1) | (rng_.below(16) << 4);  // position: xyz, float
      a = (a & ~(7u << 14)) | ((5 + rng_.below(3)) << 14);         // colour 0: RGBA8
      a = (a & ~(0xFu << 21)) | (1u << 21) | (4u << 22);           // texture coordinate 0: st, float
    }
    cp_[0x50] = lo;
    cp_[0x60] = hi;
    cp_[0x70 + vat] = a;
    cp_[0x80 + vat] = b;
    cp_[0x90 + vat] = c;

    const u8 primitive = static_cast<u8>(rng_.below(8));
    const u16 count = static_cast<u16>(1 + rng_.below(48));
    stream_.clear();
    for (u32 v = 0; v < count; ++v) write_vertex(lo, hi, a, b, c);
    frontend_.draw(primitive, vat, count, stream_, cp_);
  }

  void write_index(u32 type, bool position) {
    const u32 max = type == 2 ? 255 : 4095;
    u32 index = rng_.below(max + 1);
    if (position && rng_.chance(2)) index = type == 2 ? 0xFF : 0xFFFF;  // "skip"
    if (type == 3) stream_.push_back(static_cast<u8>(index >> 8));
    stream_.push_back(static_cast<u8>(index));
  }
  void write_direct(u32 components, u32 format) {
    for (u32 k = 0; k < components; ++k) {
      if (format >= 4) {
        const u32 v = std::bit_cast<u32>(rng_.real(-64, 64));
        for (u32 i = 0; i < 4; ++i) stream_.push_back(static_cast<u8>(v >> (24 - 8 * i)));
      } else {
        for (u32 i = 0; i < kComponentSize[format]; ++i) stream_.push_back(static_cast<u8>(rng_.next()));
      }
    }
  }
  static u32 bits(u32 v, u32 shift, u32 n) { return (v >> shift) & ((1u << n) - 1); }

  void write_vertex(u32 lo, u32 hi, u32 a, u32 b, u32 c) {
    for (u32 i = 0; i < 9; ++i)
      if (lo & (1u << i)) stream_.push_back(static_cast<u8>(rng_.below(64)));
    const u32 pos = bits(lo, 9, 2);
    if (pos == 1) write_direct(bits(a, 0, 1) ? 3 : 2, bits(a, 1, 3));
    else write_index(pos, true);
    if (const u32 n = bits(lo, 11, 2); n == 1) {
      write_direct(bits(a, 9, 1) ? 9 : 3, bits(a, 10, 3));
    } else if (n) {
      const u32 indices = bits(a, 9, 1) && bits(a, 31, 1) ? 3 : 1;
      for (u32 k = 0; k < indices; ++k) write_index(n, false);
    }
    for (u32 i = 0; i < 2; ++i) {
      const u32 t = bits(lo, 13 + 2 * i, 2);
      if (t == 1) {
        for (u32 k = 0; k < kColorSize[bits(a, 14 + 4 * i, 3)]; ++k) stream_.push_back(static_cast<u8>(rng_.next()));
      } else if (t) {
        write_index(t, false);
      }
    }
    struct Field {
      u32 word, shift;
    };
    const Field tex[8] = {{a, 21}, {b, 0}, {b, 9}, {b, 18}, {b, 27}, {c, 5}, {c, 14}, {c, 23}};
    for (u32 i = 0; i < 8; ++i) {
      const u32 t = bits(hi, 2 * i, 2);
      if (t == 1) write_direct(bits(tex[i].word, tex[i].shift, 1) ? 2 : 1, bits(tex[i].word, tex[i].shift + 1, 3));
      else if (t) write_index(t, false);
    }
  }

  Rng rng_;
  std::vector<u8> ram_;
  u32 cp_[0x100] = {};
  Output output_;
  Frontend frontend_{read, this};
  std::vector<u8> stream_;
  bool game_like_ = false;
  u64 vertices_ = 0;
};

}  // namespace

// The hashes change only on purpose. Last: draws whose triangles are all
// culled leave no vertices, and draws whose alpha test always passes test
// depth early, without the test in the shader (2026-10-18).
TEST_CASE("the vertex pipeline's output does not change") {
  const auto run = [](Test& t, u64* h) {
    h[0] = t.frame(600, 0);    // 4:3
    h[1] = t.frame(600, 107);  // 21:9
    h[2] = t.frame(600, 0);
    h[3] = t.frame(600, 249);
    h[4] = t.frame(600, 0, true);  // mostly the game's usual vertex layout
    h[5] = t.frame(600, 107, true);
  };
  Test t(20261015);
  u64 h[6];
  run(t, h);
  CHECK(t.vertices() > 20000);
  // Everywhere: the same input gives the same output.
  Test again(20261015);
  u64 h2[6];
  run(again, h2);
  for (int i = 0; i < 6; ++i) CHECK(h[i] == h2[i]);
#if defined(__x86_64__) || defined(_M_X64)
  // On x86-64, bit for bit what it was (the floating-point results differ
  // on other CPUs, for example where the compiler fuses multiply-adds).
  CHECK(h[0] == 0x25843781375B8E36ull);
  CHECK(h[1] == 0x0885CA7572B84872ull);
  CHECK(h[2] == 0xFCB3A7ED5E4B9D7Full);
  CHECK(h[3] == 0x9B327121C4674E40ull);
  CHECK(h[4] == 0x7BDDBBFA86390379ull);
  CHECK(h[5] == 0x30536AB7D7B1B127ull);
#else
  MESSAGE("bit-exact values are for x86-64 only; checked for determinism here");
#endif
}

// On any CPU, unlike the hashes above.
TEST_CASE("the fused loops give the general path's vertices") {
  Test fused(86), generic(86);
  for (int i = 0; i < 20; ++i) CHECK(fused.fused_frame(400, false) == generic.fused_frame(400, true));
  CHECK(fused.vertices() > 50000);
}

TEST_CASE("all fused SIMD vertex paths are bit-exact against the generic path") {
  // Exercises every fused path: specialized unlit (modes 1..7), general indexed
  // unlit (INDEX8/INDEX16, 0..2 texgens, abc1/stq/dual/post_norm), lit SIMD
  // (s8/s16/f32 normals, 0..2 texgens, all 4 attenuation x 3 diffuse modes),
  // all primitive types, odd vertex counts, cull modes, positive/negative vp.ht,
  // explicit skip indices, and NaN coordinates.
  constexpr u32 kMem = 1 << 20;
  std::vector<u8> ram(kMem, 0);
  Rng rng{0x10ACED00CAFEBABEull};
  auto put_be32 = [&](u32 addr, u32 v) {
    ram[addr] = static_cast<u8>(v >> 24);
    ram[addr + 1] = static_cast<u8>(v >> 16);
    ram[addr + 2] = static_cast<u8>(v >> 8);
    ram[addr + 3] = static_cast<u8>(v);
  };
  auto put_be16 = [&](u32 addr, u16 v) {
    ram[addr] = static_cast<u8>(v >> 8);
    ram[addr + 1] = static_cast<u8>(v);
  };
  // Populate position (array 0), normal f32/s16/s8 (array 1), color (array 2),
  // tex0 (array 4), tex1 (array 5).
  constexpr u32 kPosBase = 0x00000, kNormBase = 0x20000, kColBase = 0x40000, kTex0Base = 0x60000, kTex1Base = 0x80000;
  for (u32 i = 0; i < 512; ++i) {
    put_be32(kPosBase + i * 12 + 0, std::bit_cast<u32>(rng.real(-40, 40)));
    put_be32(kPosBase + i * 12 + 4, std::bit_cast<u32>(rng.real(-40, 40)));
    put_be32(kPosBase + i * 12 + 8, std::bit_cast<u32>(rng.real(-60, -2)));
    // Normals: f32 at stride 12 (first 256) and s16/s8 packed cleanly when stride changes
    put_be32(kNormBase + i * 12 + 0, std::bit_cast<u32>(rng.real(-1.5f, 1.5f)));
    put_be32(kNormBase + i * 12 + 4, std::bit_cast<u32>(rng.real(-1.5f, 1.5f)));
    put_be32(kNormBase + i * 12 + 8, std::bit_cast<u32>(rng.real(-1.5f, 1.5f)));
    for (u32 b = 0; b < 4; ++b) ram[kColBase + i * 4 + b] = static_cast<u8>(rng.next());
    put_be32(kTex0Base + i * 8 + 0, std::bit_cast<u32>(i == 11 ? std::numeric_limits<float>::quiet_NaN() : rng.real(-4, 4)));
    put_be32(kTex0Base + i * 8 + 4, std::bit_cast<u32>(rng.real(-4, 4)));
    put_be32(kTex1Base + i * 8 + 0, std::bit_cast<u32>(rng.real(-4, 4)));
    put_be32(kTex1Base + i * 8 + 4, std::bit_cast<u32>(rng.real(-4, 4)));
  }
  constexpr u32 kNormS16Base = 0xA0000, kNormS8Base = 0xB0000;
  for (u32 i = 0; i < 512; ++i) {
    put_be16(kNormS16Base + i * 6 + 0, static_cast<u16>(static_cast<s16>(rng.below(32768) - 16384)));
    put_be16(kNormS16Base + i * 6 + 2, static_cast<u16>(static_cast<s16>(rng.below(32768) - 16384)));
    put_be16(kNormS16Base + i * 6 + 4, static_cast<u16>(static_cast<s16>(rng.below(32768) - 16384)));
    ram[kNormS8Base + i * 3 + 0] = static_cast<u8>(static_cast<s8>(rng.below(128) - 64));
    ram[kNormS8Base + i * 3 + 1] = static_cast<u8>(static_cast<s8>(rng.below(128) - 64));
    ram[kNormS8Base + i * 3 + 2] = static_cast<u8>(static_cast<s8>(rng.below(128) - 64));
  }

  auto mem_read = [](void* ctx, u32 addr, u32 size) -> const u8* {
    auto* r = static_cast<const std::vector<u8>*>(ctx);
    addr &= 0x1FFFFFFF;
    return u64{addr} + size <= r->size() ? r->data() + addr : nullptr;
  };
  Output out_simd, out_gen;
  Frontend fe_simd(mem_read, &ram), fe_gen(mem_read, &ram);
  fe_simd.set_ram(ram.data(), kMem);
  fe_gen.set_ram(ram.data(), kMem);
  fe_simd.set_output(&out_simd);
  fe_gen.set_output(&out_gen);
  fe_simd.set_generic_vertices(false);
  fe_gen.set_generic_vertices(true);

  auto bp_both = [&](u8 reg, u32 val) {
    fe_simd.bp_write(reg, val);
    fe_gen.bp_write(reg, val);
  };
  auto xf_both = [&](u16 addr, u32 val) {
    const u8 w[4] = {static_cast<u8>(val >> 24), static_cast<u8>(val >> 16), static_cast<u8>(val >> 8), static_cast<u8>(val)};
    fe_simd.xf_write(addr, w);
    fe_gen.xf_write(addr, w);
  };
  auto xff_both = [&](u16 addr, float f) { xf_both(addr, std::bit_cast<u32>(f)); };

  bp_both(BP_SCISSOR_TL, 0);
  bp_both(BP_SCISSOR_BR, (639u << 12) | 527u);
  bp_both(BP_SCISSOR_OFFSET, 0);
  for (u16 i = 0; i < 64 * 4; ++i) xff_both(XF_POS_MATRICES + i, (i % 4 == 3) ? rng.real(-10, 10) : rng.real(-1.5f, 1.5f));
  for (u16 i = 0; i < 32 * 3; ++i) xff_both(XF_NORMAL_MATRICES + i, rng.real(-1.5f, 1.5f));
  for (u16 i = 0; i < 64 * 4; ++i) xff_both(XF_POST_MATRICES + i, rng.real(-1.5f, 1.5f));
  for (u16 l = 0; l < 4; ++l) {
    const u16 b = XF_LIGHTS + 16 * l;
    xf_both(b + 3, static_cast<u32>(rng.next()));
    for (u16 k = 4; k < 16; ++k) xff_both(b + k, rng.real(-20, 20));
  }
  xff_both(XF_PROJECTION + 0, 1.4f), xff_both(XF_PROJECTION + 1, 0.05f), xff_both(XF_PROJECTION + 2, 1.8f);
  xff_both(XF_PROJECTION + 3, -0.04f), xff_both(XF_PROJECTION + 4, -1.0001f), xff_both(XF_PROJECTION + 5, -0.5f);
  xf_both(XF_PROJECTION + 6, 0);
  xff_both(XF_VIEWPORT + 0, 320.0f), xff_both(XF_VIEWPORT + 2, 16777215.0f);
  xff_both(XF_VIEWPORT + 3, 662.0f), xff_both(XF_VIEWPORT + 4, 606.0f), xff_both(XF_VIEWPORT + 5, 16777215.0f);
  xf_both(XF_AMBIENT0, 0x203040FFu), xf_both(XF_AMBIENT0 + 1, 0x10182080u);
  xf_both(XF_MATERIAL0, 0xD0C0B0E0u), xf_both(XF_MATERIAL0 + 1, 0x90807060u);
  xf_both(XF_MATRIX_INDEX_A, 0 | (3u << 6) | (6u << 12));
  xf_both(XF_MATRIX_INDEX_B, 0);

  u32 cp[0x100] = {};
  cp[0xA0] = kPosBase, cp[0xB0] = 12;
  cp[0xA2] = kColBase, cp[0xB2] = 4;
  cp[0xA4] = kTex0Base, cp[0xB4] = 8;
  cp[0xA5] = kTex1Base, cp[0xB5] = 8;
  cp[0x70] = 0x41377009;  // f32 pos3, f32 norm3, RGBA8 col0/1, f32 tex0(st)
  cp[0x80] = (1u << 0) | (4u << 1);  // f32 tex1(st)

  auto push_idx = [](std::vector<u8>& st, u32 type, u32 idx) {
    if (type == 3) st.push_back(static_cast<u8>(idx >> 8));
    if (type >= 2) st.push_back(static_cast<u8>(idx));
  };

  auto check_draw = [&](u8 prim, u16 count, const std::vector<u8>& st) {
    fe_simd.draw(prim, 0, count, st, cp);
    fe_gen.draw(prim, 0, count, st, cp);
  };

  constexpr u16 kCounts[] = {1, 2, 3, 4, 5, 6, 7, 17, 50};
  constexpr u8 kPrims[] = {0, 2, 3, 4};

  // 1) Unlit specialized + general indexed SIMD (INDEX8/INDEX16, 0..2 texgens, dual/post_norm, flip, skip).
  u32 case_idx = 0;
  for (u32 pos_t : {2u, 3u}) {
    for (u32 col_t : {0u, 1u, 2u, 3u}) {
      for (u32 vtex : {0u, 1u, 2u}) {
        for (u32 ntex : {0u, 1u, 2u}) {
          const u32 c_i = case_idx++;
          xff_both(XF_VIEWPORT + 1, (c_i & 1) ? 264.0f : -264.0f);
          bp_both(BP_GENMODE, (c_i % 4) << 14);
          xf_both(XF_NUM_COLORS, c_i % 3);
          xf_both(XF_COLOR0_CTRL, (c_i & 2) ? 1u : 0u);
          xf_both(XF_ALPHA0_CTRL, (c_i & 4) ? 1u : 0u);
          xf_both(XF_COLOR0_CTRL + 1, (c_i & 1) ? 1u : 0u);
          xf_both(XF_ALPHA0_CTRL + 1, (c_i & 2) ? 1u : 0u);
          xf_both(XF_DUAL_TEX, (c_i >> 1) & 1u);
          xf_both(XF_NUM_TEXGENS, ntex);
          constexpr u32 kSrcs[3] = {0, 5, 6};
          for (u16 t = 0; t < ntex; ++t) {
            const u32 src = kSrcs[(c_i + t) % 3];
            const u32 stq = (ntex == 1 && pos_t == 3 && col_t != 2 && vtex <= 1 && src != 6 && (c_i & 1)) ? 0u : ((c_i >> 2) & 1u);
            const u32 abc1 = stq ? ((c_i >> 3) & 1u) : 0u;
            xf_both(XF_TEXGEN + t, (stq << 1) | (abc1 << 2) | (src << 7));
            xf_both(XF_POST_TEXGEN + t, ((c_i + t * 3) & 63u) | (((c_i >> 2) & 1u) << 8));
          }
          const u32 tex0_t = vtex >= 1 ? (2u + ((c_i + 0) & 1u)) : 0u;
          const u32 tex1_t = vtex >= 2 ? (2u + ((c_i + 1) & 1u)) : 0u;
          cp[0x50] = (pos_t << 9) | (col_t << 13);
          cp[0x60] = tex0_t | (tex1_t << 2);
          const u16 count = kCounts[c_i % std::size(kCounts)];
          const u8 prim = kPrims[c_i % std::size(kPrims)];
          std::vector<u8> st;
          for (u32 v = 0; v < count; ++v) {
            u32 pi = (v == 3 && (c_i % 5 == 0)) ? (pos_t == 2 ? 0xFFu : 0xFFFFu) : (v % 240);
            push_idx(st, pos_t, pi);
            if (col_t == 1) {
              for (u32 b = 0; b < 4; ++b) st.push_back(static_cast<u8>(v * 19 + b * 41));
            } else {
              push_idx(st, col_t, v % 240);
            }
            push_idx(st, tex0_t, v % 240);
            push_idx(st, tex1_t, (v + 5) % 240);
          }
          check_draw(prim, count, st);
        }
      }
    }
  }

  // 2) Lit SIMD: s8/s16/f32 normals x INDEX8/INDEX16 x all 4 attenuation x 3 diffuse x 0..2 texgens.
  constexpr u32 kNormFmts[3] = {1, 3, 4};  // s8, s16, f32
  constexpr u32 kNormBases[3] = {kNormS8Base, kNormS16Base, kNormBase};
  constexpr u32 kNormStrides[3] = {3, 6, 12};
  for (u32 nf_i = 0; nf_i < 3; ++nf_i) {
    cp[0xA1] = kNormBases[nf_i];
    cp[0xB1] = kNormStrides[nf_i];
    cp[0x70] = (0x41377009u & ~(7u << 10)) | (kNormFmts[nf_i] << 10);
    for (u32 att = 0; att < 4; ++att) {
      for (u32 diff = 0; diff < 3; ++diff) {
        const u32 c_i = nf_i * 12 + att * 3 + diff;
        const u32 pos_t = (c_i & 1) ? 2u : 3u;
        const u32 norm_t = (c_i & 2) ? 2u : 3u;
        const u32 col_t = c_i % 4;
        const u32 vtex = c_i % 3;
        const u32 tex0_t = vtex >= 1 ? (2u + (c_i & 1u)) : 0u;
        const u32 tex1_t = vtex >= 2 ? (2u + ((c_i >> 1) & 1u)) : 0u;
        const u32 ntex = (c_i + 1) % 3;
        xff_both(XF_VIEWPORT + 1, (c_i & 1) ? 264.0f : -264.0f);
        bp_both(BP_GENMODE, (c_i % 4) << 14);
        xf_both(XF_NUM_COLORS, 1u + (c_i & 1u));
        const u32 light_mask = 0x5u | ((c_i & 1u) << 1);  // 2-3 lights
        const u32 ctrl0 = (c_i & 1u) | (1u << 1) | ((light_mask & 0xFu) << 2) | (((c_i >> 1) & 1u) << 6) |
                          (diff << 7) | (att << 9);
        xf_both(XF_COLOR0_CTRL, ctrl0);
        xf_both(XF_ALPHA0_CTRL, (c_i >> 2) & 1u);
        xf_both(XF_COLOR0_CTRL + 1, (c_i & 2) ? (ctrl0 ^ 0x41u) : ((c_i & 1u) ? 1u : 0u));
        xf_both(XF_ALPHA0_CTRL + 1, (c_i & 1u));
        xf_both(XF_DUAL_TEX, c_i & 1u);
        xf_both(XF_NUM_TEXGENS, ntex);
        constexpr u32 kLitSrcs[4] = {0, 1, 5, 6};
        for (u16 t = 0; t < ntex; ++t) {
          const u32 src = kLitSrcs[(c_i + t) % 4];
          xf_both(XF_TEXGEN + t, (((c_i >> 1) & 1u) << 1) | (((c_i >> 2) & 1u) << 2) | (src << 7));
          xf_both(XF_POST_TEXGEN + t, ((c_i * 3 + t) & 63u) | (((c_i >> 1) & 1u) << 8));
        }
        cp[0x50] = (pos_t << 9) | (norm_t << 11) | (col_t << 13);
        cp[0x60] = tex0_t | (tex1_t << 2);
        const u16 count = kCounts[c_i % std::size(kCounts)];
        const u8 prim = kPrims[c_i % std::size(kPrims)];
        std::vector<u8> st;
        for (u32 v = 0; v < count; ++v) {
          u32 pi = (v == 2 && (c_i % 4 == 0)) ? (pos_t == 2 ? 0xFFu : 0xFFFFu) : (v % 240);
          push_idx(st, pos_t, pi);
          push_idx(st, norm_t, v % 240);
          if (col_t == 1) {
            for (u32 b = 0; b < 4; ++b) st.push_back(static_cast<u8>(v * 23 + b * 37));
          } else {
            push_idx(st, col_t, v % 240);
          }
          push_idx(st, tex0_t, v % 240);
          push_idx(st, tex1_t, (v + 3) % 240);
        }
        check_draw(prim, count, st);
      }
    }
  }

  bp_both(BP_EFB_TL, 0);
  bp_both(BP_EFB_WH, 639u | (479u << 10));
  bp_both(BP_COPY_Y_SCALE, 256);
  bp_both(BP_EFB_ADDR, 0x000E0000 >> 5);
  bp_both(BP_TRIGGER_EFB_COPY, 1u << 14);

  REQUIRE(out_simd.frames.size() == 1);
  REQUIRE(out_gen.frames.size() == 1);
  const Frame& fs = *out_simd.frames[0];
  const Frame& fg = *out_gen.frames[0];
  REQUIRE(fs.vertices.size() == fg.vertices.size());
  REQUIRE(fs.indices.size() == fg.indices.size());
  CHECK(fs.vertices.size() > 500);
  CHECK(fs.indices.size() > 500);
  CHECK(std::memcmp(fs.vertices.data(), fg.vertices.data(), fs.vertices.size() * sizeof(Vertex)) == 0);
  CHECK(std::memcmp(fs.indices.data(), fg.indices.data(), fs.indices.size() * sizeof(u32)) == 0);

  // Also verify NaN position coordinates are replaced with 1.0f by position-source texgens.
  put_be32(kPosBase + 0, std::bit_cast<u32>(std::numeric_limits<float>::quiet_NaN()));
  bp_both(BP_GENMODE, 0);  // no cull
  xf_both(XF_NUM_COLORS, 1);
  xf_both(XF_COLOR0_CTRL, 0), xf_both(XF_ALPHA0_CTRL, 0);
  xf_both(XF_DUAL_TEX, 0);
  xf_both(XF_NUM_TEXGENS, 1);
  xf_both(XF_TEXGEN, 0);  // source = 0 (position)
  cp[0x50] = 3u << 9;
  cp[0x60] = 0;
  std::vector<u8> nan_tri = {0, 0, 0, 1, 0, 2};
  check_draw(2, 3, nan_tri);
  bp_both(BP_TRIGGER_EFB_COPY, 1u << 14);
  REQUIRE(out_simd.frames.size() == 2);
  REQUIRE(out_gen.frames.size() == 2);
  const Vertex& ns = out_simd.frames[1]->vertices[0];
  const Vertex& ng = out_gen.frames[1]->vertices[0];
  CHECK(std::isnan(ns.pos[0]));
  CHECK(std::isnan(ng.pos[0]));
  CHECK(std::memcmp(ns.tex, ng.tex, sizeof(ns.tex)) == 0);
}

TEST_CASE("cull-only BP_GENMODE toggles, TLUT updates, and EFB copy invalidation") {
  constexpr u32 kMem = 1 << 20;
  std::vector<u8> ram(kMem, 0);
  auto mem_read = [](void* ctx, u32 addr, u32 size) -> const u8* {
    auto* r = static_cast<const std::vector<u8>*>(ctx);
    addr &= 0x1FFFFFFF;
    return u64{addr} + size <= r->size() ? r->data() + addr : nullptr;
  };
  Output out;
  Frontend fe(mem_read, &ram);
  fe.set_ram(ram.data(), kMem);
  fe.set_output(&out);

  auto xf = [&](u16 addr, u32 val) {
    const u8 w[4] = {static_cast<u8>(val >> 24), static_cast<u8>(val >> 16), static_cast<u8>(val >> 8), static_cast<u8>(val)};
    fe.xf_write(addr, w);
  };
  auto xff = [&](u16 addr, float f) { xf(addr, std::bit_cast<u32>(f)); };

  // Identity model-view and simple ortho projection for predictable winding.
  for (u16 i = 0; i < 12; ++i) xff(XF_POS_MATRICES + i, (i == 0 || i == 5 || i == 10) ? 1.0f : 0.0f);
  xff(XF_PROJECTION + 0, 1.0f), xff(XF_PROJECTION + 1, 0.0f);
  xff(XF_PROJECTION + 2, 1.0f), xff(XF_PROJECTION + 3, 0.0f);
  xff(XF_PROJECTION + 4, 1.0f), xff(XF_PROJECTION + 5, 0.0f);
  xf(XF_PROJECTION + 6, 1);  // ortho
  xff(XF_VIEWPORT + 0, 320.0f), xff(XF_VIEWPORT + 1, -240.0f), xff(XF_VIEWPORT + 2, 16777215.0f);
  xff(XF_VIEWPORT + 3, 662.0f), xff(XF_VIEWPORT + 4, 582.0f), xff(XF_VIEWPORT + 5, 16777215.0f);
  xf(XF_NUM_COLORS, 1);
  xf(XF_NUM_TEXGENS, 0);
  fe.bp_write(BP_SCISSOR_TL, 0);
  fe.bp_write(BP_SCISSOR_BR, (639u << 12) | 479u);
  fe.bp_write(BP_SCISSOR_OFFSET, 0);

  // Set up 1 TEV stage using texture map 0 (C8 16x16 texture at 0x10000, TLUT at 0x20000).
  constexpr u32 kTexAddr = 0x10000, kTlutAddr = 0x20000, kEfbDest = 0x40000;
  for (u32 i = 0; i < 256; ++i) ram[kTexAddr + i] = static_cast<u8>(i);
  for (u32 i = 0; i < 512; ++i) ram[kTlutAddr + i] = static_cast<u8>(i ^ 0xA5);

  fe.bp_write(BP_TREF, 1u << 6);  // stage 0 uses texmap 0
  fe.bp_write(BP_LOAD_TLUT0, kTlutAddr >> 5);
  fe.bp_write(BP_LOAD_TLUT1, (16u << 10) | 0u);  // load 256 entries (16 * 16) into TMEM offset 0
  fe.bp_write(BP_TX_SETMODE0, 0);
  fe.bp_write(BP_TX_SETMODE1, 0);
  fe.bp_write(BP_TX_SETIMAGE0, 15u | (15u << 10) | (static_cast<u32>(TexFormat::C8) << 20));
  fe.bp_write(BP_TX_SETIMAGE1, 0);
  fe.bp_write(BP_TX_SETIMAGE3, kTexAddr >> 5);
  fe.bp_write(BP_TX_SETTLUT, (static_cast<u32>(TlutFormat::RGB5A3) << 10) | 0u);

  // Two DIRECT float3 triangles with opposite windings (one CCW, one CW).
  u32 cp[0x100] = {};
  cp[0x50] = 1u << 9;          // DIRECT pos
  cp[0x70] = 1u | (4u << 1);   // xyz f32
  auto push_v = [](std::vector<u8>& st, float x, float y, float z) {
    for (float f : {x, y, z}) {
      const u32 u = std::bit_cast<u32>(f);
      st.push_back(static_cast<u8>(u >> 24));
      st.push_back(static_cast<u8>(u >> 16));
      st.push_back(static_cast<u8>(u >> 8));
      st.push_back(static_cast<u8>(u));
    }
  };
  std::vector<u8> two_tris;
  push_v(two_tris, -0.5f, -0.5f, -1.0f);
  push_v(two_tris, 0.5f, -0.5f, -1.0f);
  push_v(two_tris, 0.0f, 0.5f, -1.0f);
  push_v(two_tris, -0.5f, -0.5f, -1.0f);
  push_v(two_tris, 0.0f, 0.5f, -1.0f);
  push_v(two_tris, 0.5f, -0.5f, -1.0f);

  // Toggle cull modes 0, 1, 2, 3, 0: 1 stage (bits 10..13 = 0).
  fe.bp_write(BP_GENMODE, 0u << 14);
  fe.draw(2, 0, 6, two_tris, cp);  // keeps 2 tris (6 indices)
  fe.bp_write(BP_GENMODE, 1u << 14);
  fe.draw(2, 0, 6, two_tris, cp);  // keeps 1 tri (3 indices)
  fe.bp_write(BP_GENMODE, 2u << 14);
  fe.draw(2, 0, 6, two_tris, cp);  // keeps 1 tri (3 indices)
  fe.bp_write(BP_GENMODE, 3u << 14);
  fe.draw(2, 0, 6, two_tris, cp);  // keeps 0 tris (0 indices)
  fe.bp_write(BP_GENMODE, 0u << 14);
  fe.draw(2, 0, 6, two_tris, cp);  // keeps 2 tris (6 indices)

  // Reload identical TLUT: must NOT trigger a new upload.
  fe.bp_write(BP_LOAD_TLUT0, kTlutAddr >> 5);
  fe.bp_write(BP_LOAD_TLUT1, (16u << 10) | 0u);
  fe.draw(2, 0, 6, two_tris, cp);  // keeps 2 tris (6 indices)

  // Modify TLUT and reload: MUST trigger a 2nd texture upload!
  ram[kTlutAddr + 10] ^= 0xFF;
  fe.bp_write(BP_LOAD_TLUT0, kTlutAddr >> 5);
  fe.bp_write(BP_LOAD_TLUT1, (16u << 10) | 0u);
  fe.draw(2, 0, 6, two_tris, cp);  // keeps 2 tris (6 indices)

  // EFB texture copy (RGBA8 32x32) to kEfbDest, bind it (should reuse EFB copy, 0 uploads).
  fe.bp_write(BP_EFB_TL, 0);
  fe.bp_write(BP_EFB_WH, 31u | (31u << 10));
  fe.bp_write(BP_EFB_ADDR, kEfbDest >> 5);
  fe.bp_write(BP_TRIGGER_EFB_COPY, 6u << 4);  // RGBA8 texture copy (not XFB)
  fe.bp_write(BP_TX_SETIMAGE0, 31u | (31u << 10) | (static_cast<u32>(TexFormat::RGBA8) << 20));
  fe.bp_write(BP_TX_SETIMAGE3, kEfbDest >> 5);
  fe.draw(2, 0, 6, two_tris, cp);

  // End frame 1.
  fe.bp_write(BP_EFB_WH, 639u | (479u << 10));
  fe.bp_write(BP_COPY_Y_SCALE, 256);
  fe.bp_write(BP_EFB_ADDR, 0x00080000 >> 5);
  fe.bp_write(BP_TRIGGER_EFB_COPY, 1u << 14);
  REQUIRE(out.frames.size() == 1);
  const Frame& f1 = *out.frames[0];
  CHECK(f1.indices.size() == 6 + 3 + 3 + 0 + 6 + 6 + 6 + 6);
  CHECK(f1.uploads.size() == 2);  // initial C8 + modified TLUT only (EFB copy reused handle!)
  // The first 6 draws (before TLUT modification) share the exact same DrawState and merge into 1 DrawCmd!
  CHECK(f1.draws[0].index_count == 6 + 3 + 3 + 0 + 6 + 6);

  // Frame 2: overwrite kEfbDest in guest RAM -> must invalidate the EFB copy and upload RAM texture!
  ram[kEfbDest + 128] ^= 0x5A;
  fe.bp_write(BP_TX_SETIMAGE3, kEfbDest >> 5);
  fe.draw(2, 0, 6, two_tris, cp);
  fe.bp_write(BP_EFB_ADDR, 0x00080000 >> 5);
  fe.bp_write(BP_TRIGGER_EFB_COPY, 1u << 14);
  REQUIRE(out.frames.size() == 2);
  CHECK(out.frames[1]->uploads.size() == 1);

  // Frame 3: same-frame CPU overwrite BETWEEN efb_copy() and bind_texture() (no BP_TEX_INVALIDATE!)
  // must immediately detect the RAM change and NOT return the stale EFB copy.
  fe.bp_write(BP_EFB_WH, 31u | (31u << 10));
  fe.bp_write(BP_EFB_ADDR, kEfbDest >> 5);
  fe.bp_write(BP_TRIGGER_EFB_COPY, 6u << 4);
  ram[kEfbDest + 64] ^= 0x3C;  // CPU overwrites destination RAM before bind_texture()
  fe.bp_write(BP_TX_SETIMAGE0, 31u | (31u << 10) | (static_cast<u32>(TexFormat::RGBA8) << 20));
  fe.bp_write(BP_TX_SETIMAGE3, kEfbDest >> 5);
  fe.draw(2, 0, 6, two_tris, cp);
  fe.bp_write(BP_EFB_WH, 639u | (479u << 10));
  fe.bp_write(BP_EFB_ADDR, 0x00080000 >> 5);
  fe.bp_write(BP_TRIGGER_EFB_COPY, 1u << 14);
  REQUIRE(out.frames.size() == 3);
  CHECK(out.frames[2]->uploads.size() == 1);

  // Frame 4: same-frame CPU overwrite AFTER bind_texture() + BP_TEX_INVALIDATE must invalidate
  // the cached RAM hash and upload the newly overwritten texture.
  fe.bp_write(BP_EFB_WH, 31u | (31u << 10));
  fe.bp_write(BP_EFB_ADDR, kEfbDest >> 5);
  fe.bp_write(BP_TRIGGER_EFB_COPY, 6u << 4);
  fe.bp_write(BP_TX_SETIMAGE3, kEfbDest >> 5);
  fe.draw(2, 0, 6, two_tris, cp);  // binds EFB copy (0 uploads)
  ram[kEfbDest + 32] ^= 0x77;      // CPU overwrites destination RAM mid-frame
  fe.bp_write(BP_TEX_INVALIDATE, 0);
  fe.draw(2, 0, 6, two_tris, cp);  // must detect overwrite (1 upload)
  fe.bp_write(BP_EFB_WH, 639u | (479u << 10));
  fe.bp_write(BP_EFB_ADDR, 0x00080000 >> 5);
  fe.bp_write(BP_TRIGGER_EFB_COPY, 1u << 14);
  REQUIRE(out.frames.size() == 4);
  CHECK(out.frames[3]->uploads.size() == 1);
}

TEST_CASE("randomized differential fuzzing of fused SIMD vs generic including edge floats and widescreen") {
  constexpr u32 kMem = 1 << 20;
  std::vector<u8> ram(kMem, 0);
  Rng rng{0xF00DCAFE12349876ull};
  auto put_be32 = [&](u32 addr, u32 v) {
    ram[addr] = static_cast<u8>(v >> 24);
    ram[addr + 1] = static_cast<u8>(v >> 16);
    ram[addr + 2] = static_cast<u8>(v >> 8);
    ram[addr + 3] = static_cast<u8>(v);
  };
  auto put_be16 = [&](u32 addr, u16 v) {
    ram[addr] = static_cast<u8>(v >> 8);
    ram[addr + 1] = static_cast<u8>(v);
  };

  constexpr u32 kPosBase = 0x00000, kNormF32 = 0x20000, kNormS16 = 0x40000, kNormS8 = 0x50000;
  constexpr u32 kColBase = 0x60000, kTex0Base = 0x80000, kTex1Base = 0xA0000;
  constexpr float kEdgePos[8] = {0.0f, -0.0f, 1e-38f, -1e-38f, 1e-40f, -1e-40f, 1.0f, -1.0f};
  for (u32 i = 0; i < 1024; ++i) {
    const float px = (i < 8) ? kEdgePos[i] : rng.real(-50, 50);
    const float py = (i < 8) ? kEdgePos[(i + 3) & 7] : rng.real(-50, 50);
    const float pz = (i < 8) ? -2.0f : rng.real(-80, -0.5f);
    put_be32(kPosBase + i * 12 + 0, std::bit_cast<u32>(px));
    put_be32(kPosBase + i * 12 + 4, std::bit_cast<u32>(py));
    put_be32(kPosBase + i * 12 + 8, std::bit_cast<u32>(pz));
    put_be32(kNormF32 + i * 12 + 0, std::bit_cast<u32>(i == 0 ? 0.0f : i == 1 ? 1e-30f : rng.real(-2, 2)));
    put_be32(kNormF32 + i * 12 + 4, std::bit_cast<u32>(i == 0 ? 0.0f : i == 1 ? -1e-30f : rng.real(-2, 2)));
    put_be32(kNormF32 + i * 12 + 8, std::bit_cast<u32>(i == 0 ? 0.0f : rng.real(-2, 2)));
    put_be16(kNormS16 + i * 6 + 0, static_cast<u16>(static_cast<s16>(i == 0 ? -32768 : rng.below(65536) - 32768)));
    put_be16(kNormS16 + i * 6 + 2, static_cast<u16>(static_cast<s16>(rng.below(65536) - 32768)));
    put_be16(kNormS16 + i * 6 + 4, static_cast<u16>(static_cast<s16>(rng.below(65536) - 32768)));
    ram[kNormS8 + i * 3 + 0] = static_cast<u8>(i == 0 ? 0x80 : rng.next());
    ram[kNormS8 + i * 3 + 1] = static_cast<u8>(rng.next());
    ram[kNormS8 + i * 3 + 2] = static_cast<u8>(rng.next());
    for (u32 b = 0; b < 4; ++b) ram[kColBase + i * 4 + b] = static_cast<u8>(rng.next());
    put_be32(kTex0Base + i * 8 + 0, std::bit_cast<u32>(i % 29 == 0 ? std::numeric_limits<float>::quiet_NaN() : rng.real(-8, 8)));
    put_be32(kTex0Base + i * 8 + 4, std::bit_cast<u32>(i % 31 == 0 ? -0.0f : rng.real(-8, 8)));
    put_be32(kTex1Base + i * 8 + 0, std::bit_cast<u32>(i % 37 == 0 ? std::numeric_limits<float>::quiet_NaN() : rng.real(-8, 8)));
    put_be32(kTex1Base + i * 8 + 4, std::bit_cast<u32>(rng.real(-8, 8)));
  }

  auto mem_read = [](void* ctx, u32 addr, u32 size) -> const u8* {
    auto* r = static_cast<const std::vector<u8>*>(ctx);
    addr &= 0x1FFFFFFF;
    return u64{addr} + size <= r->size() ? r->data() + addr : nullptr;
  };
  Output out_simd, out_gen;
  Frontend fe_simd(mem_read, &ram), fe_gen(mem_read, &ram);
  fe_simd.set_ram(ram.data(), kMem), fe_gen.set_ram(ram.data(), kMem);
  fe_simd.set_output(&out_simd), fe_gen.set_output(&out_gen);
  fe_simd.set_generic_vertices(false), fe_gen.set_generic_vertices(true);

  auto bp_both = [&](u8 reg, u32 val) { fe_simd.bp_write(reg, val), fe_gen.bp_write(reg, val); };
  auto xf_both = [&](u16 addr, u32 val) {
    const u8 w[4] = {static_cast<u8>(val >> 24), static_cast<u8>(val >> 16), static_cast<u8>(val >> 8), static_cast<u8>(val)};
    fe_simd.xf_write(addr, w), fe_gen.xf_write(addr, w);
  };
  auto xff_both = [&](u16 addr, float f) { xf_both(addr, std::bit_cast<u32>(f)); };

  bp_both(BP_SCISSOR_TL, 0);
  bp_both(BP_SCISSOR_BR, (639u << 12) | 527u);
  bp_both(BP_SCISSOR_OFFSET, 0);
  u32 cp[0x100] = {};
  cp[0xA0] = kPosBase, cp[0xB0] = 12;
  cp[0xA2] = kColBase, cp[0xB2] = 4;
  cp[0xA4] = kTex0Base, cp[0xB4] = 8;
  cp[0xA5] = kTex1Base, cp[0xB5] = 8;
  cp[0x80] = 1u | (4u << 1);

  for (u32 side : {0u, 107u}) {
    fe_simd.set_widescreen(side), fe_gen.set_widescreen(side);
    for (u32 d = 0; d < 250; ++d) {
      if (d % 5 == 0) {
        for (u16 i = 0; i < 16 * 4; ++i) xff_both(XF_POS_MATRICES + i, (i % 4 == 3) ? rng.real(-15, 15) : rng.real(-2, 2));
        for (u16 i = 0; i < 16 * 3; ++i) xff_both(XF_NORMAL_MATRICES + i, rng.real(-2, 2));
        for (u16 i = 0; i < 16 * 4; ++i) xff_both(XF_POST_MATRICES + i, rng.real(-2, 2));
        for (u16 l = 0; l < 4; ++l) {
          const u16 b = XF_LIGHTS + 16 * l;
          xf_both(b + 3, static_cast<u32>(rng.next()));
          for (u16 k = 4; k < 16; ++k) xff_both(b + k, rng.real(-30, 30));
        }
        xff_both(XF_PROJECTION + 0, rng.real(0.8f, 2.0f)), xff_both(XF_PROJECTION + 1, rng.real(-0.2f, 0.2f));
        xff_both(XF_PROJECTION + 2, rng.real(0.8f, 2.0f)), xff_both(XF_PROJECTION + 3, rng.real(-0.2f, 0.2f));
        xff_both(XF_PROJECTION + 4, -1.0001f), xff_both(XF_PROJECTION + 5, -0.5f), xf_both(XF_PROJECTION + 6, 0);
        xff_both(XF_VIEWPORT + 0, 320.0f), xff_both(XF_VIEWPORT + 1, rng.chance(50) ? -264.0f : 264.0f);
        xff_both(XF_VIEWPORT + 2, 16777215.0f), xff_both(XF_VIEWPORT + 3, 662.0f);
        xff_both(XF_VIEWPORT + 4, 606.0f), xff_both(XF_VIEWPORT + 5, 16777215.0f);
        xf_both(XF_AMBIENT0, static_cast<u32>(rng.next())), xf_both(XF_AMBIENT0 + 1, static_cast<u32>(rng.next()));
        xf_both(XF_MATERIAL0, static_cast<u32>(rng.next())), xf_both(XF_MATERIAL0 + 1, static_cast<u32>(rng.next()));
        xf_both(XF_MATRIX_INDEX_A, (rng.below(4) * 3) | ((rng.below(4) * 3) << 6) | ((rng.below(4) * 3) << 12));
        xf_both(XF_MATRIX_INDEX_B, 0);
        const bool lit = rng.chance(55);
        xf_both(XF_NUM_COLORS, lit ? 1u + rng.below(2) : rng.below(3));
        for (u16 c = 0; c < 2; ++c) {
          xf_both(XF_COLOR0_CTRL + c, lit ? (static_cast<u32>(rng.next()) & 0x7FFu) : (rng.below(2) | (rng.below(2) << 6)));
          xf_both(XF_ALPHA0_CTRL + c, rng.below(2));
        }
        xf_both(XF_DUAL_TEX, rng.below(2));
        const u32 ntex = rng.below(3);
        xf_both(XF_NUM_TEXGENS, ntex);
        constexpr u32 kSrcs[4] = {0, 1, 5, 6};
        for (u16 t = 0; t < ntex; ++t) {
          const u32 src = lit ? kSrcs[rng.below(4)] : kSrcs[rng.below(3) == 1 ? 0 : (rng.below(2) ? 2 : 3)];
          xf_both(XF_TEXGEN + t, (rng.below(2) << 1) | (rng.below(2) << 2) | (src << 7));
          xf_both(XF_POST_TEXGEN + t, (rng.below(4) * 3) | (rng.below(2) << 8));
        }
      }
      bp_both(BP_GENMODE, rng.below(4) << 14);
      const u32 pos_t = 2u + rng.below(2);
      const bool has_norm = rng.chance(55);
      const u32 norm_t = has_norm ? (2u + rng.below(2)) : 0u;
      const u32 nf_sel = rng.below(3);
      constexpr u32 kNF[3] = {1, 3, 4}, kNB[3] = {kNormS8, kNormS16, kNormF32}, kNS[3] = {3, 6, 12};
      cp[0xA1] = rng.chance(10) ? kMem - 16 : kNB[nf_sel];
      cp[0xB1] = kNS[nf_sel];
      cp[0xA4] = rng.chance(10) ? kMem - 16 : kTex0Base;
      const u32 col_t = rng.below(4);
      const u32 vtex = rng.below(3);
      const u32 tex0_t = vtex >= 1 ? (2u + rng.below(2)) : 0u;
      const u32 tex1_t = vtex >= 2 ? (2u + rng.below(2)) : 0u;
      cp[0x50] = (pos_t << 9) | (norm_t << 11) | (col_t << 13);
      cp[0x60] = tex0_t | (tex1_t << 2);
      cp[0x70] = (0x41377009u & ~(7u << 10)) | (kNF[nf_sel] << 10);

      const u8 prim = static_cast<u8>(rng.below(5));
      const u16 count = static_cast<u16>(1 + rng.below(45));
      std::vector<u8> st;
      auto push_i = [&](u32 t, u32 idx) {
        if (t == 3) st.push_back(static_cast<u8>(idx >> 8));
        if (t >= 2) st.push_back(static_cast<u8>(idx));
      };
      for (u32 v = 0; v < count; ++v) {
        u32 pi = rng.chance(5) ? (pos_t == 2 ? 0xFFu : 0xFFFFu) : rng.below(pos_t == 2 ? 250 : 1024);
        push_i(pos_t, pi);
        push_i(norm_t, rng.below(norm_t == 2 ? 250 : 1024));
        if (col_t == 1) {
          for (u32 b = 0; b < 4; ++b) st.push_back(static_cast<u8>(rng.next()));
        } else {
          push_i(col_t, rng.below(col_t == 2 ? 250 : 1024));
        }
        push_i(tex0_t, rng.below(tex0_t == 2 ? 250 : 1024));
        push_i(tex1_t, rng.below(tex1_t == 2 ? 250 : 1024));
      }
      fe_simd.draw(prim, 0, count, st, cp);
      fe_gen.draw(prim, 0, count, st, cp);
    }
    bp_both(BP_EFB_TL, 0);
    bp_both(BP_EFB_WH, 639u | (479u << 10));
    bp_both(BP_COPY_Y_SCALE, 256);
    bp_both(BP_EFB_ADDR, 0x000E0000 >> 5);
    bp_both(BP_TRIGGER_EFB_COPY, 1u << 14);
  }
  REQUIRE(out_simd.frames.size() == 2);
  REQUIRE(out_gen.frames.size() == 2);
  for (std::size_t fi = 0; fi < 2; ++fi) {
    const Frame& fs = *out_simd.frames[fi];
    const Frame& fg = *out_gen.frames[fi];
    REQUIRE(fs.vertices.size() == fg.vertices.size());
    REQUIRE(fs.indices.size() == fg.indices.size());
    CHECK(fs.vertices.size() > 1000);
    CHECK(std::memcmp(fs.vertices.data(), fg.vertices.data(), fs.vertices.size() * sizeof(Vertex)) == 0);
    CHECK(std::memcmp(fs.indices.data(), fg.indices.data(), fs.indices.size() * sizeof(u32)) == 0);
  }
}

// Not run by default: test_vertex_pipeline -tc=benchmark --no-skip
TEST_CASE("a frame whose video is left out leaves only its clears, to the next one") {
  Test test(2026);
  test.whole_frame(false);
  test.whole_frame(true);
  test.whole_frame(false);
  CHECK(test.frontend().frames() == 3);
  const auto& frames = test.output().frames;
  REQUIRE(frames.size() == 2);
  const Frame &first = *frames[0], &next = *frames[1];
  CHECK(first.number == 0);
  CHECK(next.number == 2);
  CHECK(!first.draws.empty());
  CHECK(!next.draws.empty());
  CHECK(first.clears.size() == 2);
  CHECK(next.clears.size() == 4);
  REQUIRE(next.commands.size() > 2);
  CHECK(next.commands[0].type == Command::Type::Clear);
  CHECK(next.commands[1].type == Command::Type::Clear);
  CHECK(next.commands[2].type != Command::Type::Clear);
  for (const Frame* f : {&first, &next}) {
    CHECK(f->copies.size() == 2);
    CHECK(f->readbacks.size() == 1);
    CHECK(f->xfb != 0);
  }
  // The same textures and frame buffer as before.
  CHECK(next.copies[0].dest == first.copies[0].dest);
  CHECK(next.xfb == first.xfb);
}

TEST_CASE("benchmark" * doctest::skip()) {
  Test t(7);
  std::printf("%.1f ns per vertex\n", t.benchmark(4000, 30));
  Test t2(7);
  std::printf("  strips of 5-7 vertices only: %.1f ns\n", t2.benchmark(4000, 30, 100));
  Test t3(7);
  std::printf("  strips of 20-59 vertices only: %.1f ns\n", t3.benchmark(4000, 30, 0));
}
