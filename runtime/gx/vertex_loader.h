// SPDX-License-Identifier: GPL-3.0-or-later
//
// Vertex loader: turns the vertices of a GX primitive (in the format the
// CP vertex descriptor and attribute table describe) into InputVertex,
// resolving indexed attributes through the CP arrays in guest memory.
//
// load() runs for every vertex the game draws (over 80,000 a frame on the
// busiest courses), so it is defined here, for the draw loop to inline, and
// everything that is the same for a whole draw is worked out once, by
// setup() and begin().
//
// Based on Dolphin's VertexLoader*.cpp and the software renderer's
// SWVertexLoader.cpp (Copyright Dolphin Emulator Project,
// GPL-2.0-or-later).
#pragma once

#include <array>
#include <bit>
#include <cstring>

#include "gx/regs.h"

// For the per-vertex functions: compilers judge them too big to inline into
// the draw loop on their own.
#if defined(_MSC_VER) && !defined(__clang__)
#define GX_INLINE __forceinline
#else
#define GX_INLINE inline __attribute__((always_inline))
#endif

namespace gx {

struct InputVertex {
  u8 posmtx;                  // position/normal matrix row (position matrices are 4 floats per row)
  u8 texmtx[8];               // texture matrix rows
  float pos[3];
  float normal[3][3];         // normal, tangent, binormal
  std::array<u8, 4> color[2];  // lighting channel inputs, RGBA
  float tex[8][2];
  bool skip;                  // indexed position with the "skip" index (all ones)
};

class VertexLoader {
 public:
  // Reads guest memory: returns a pointer to `size` bytes at physical
  // address `addr`, or nullptr.
  using MemoryReader = const u8* (*)(void* context, u32 addr, u32 size);

  // Configures the loader for vertex attribute table `vat` from the CP
  // registers (indexed by CP register address). Indexed attributes are read
  // from `ram` (guest MEM1, `ram_size` bytes). Cheap when nothing changed.
  GX_INLINE void setup(const u32* cp, u8 vat, const u8* ram, u32 ram_size) {
    if (keyed_ && ram == key_ram_ && ram_size == key_ram_size_ && cp[0x50] == key_[0] && cp[0x60] == key_[1] &&
        cp[0x70 + vat] == key_[2] && cp[0x80 + vat] == key_[3] && cp[0x90 + vat] == key_[4]) [[likely]] {
      bool same = true;
      for (u32 m = used_arrays_mask_; m; m &= m - 1) {
        const u32 a = static_cast<u32>(std::countr_zero(m));
        if (cp[0xA0 + a] != key_[5 + a] || cp[0xB0 + a] != key_[21 + a]) {
          same = false;
          break;
        }
      }
      if (same) [[likely]] return;
    }
    setup_slow(cp, vat, ram, ram_size);
  }

  // Bytes per vertex in the command stream.
  u32 size() const { return size_; }

  // Starts a draw: `matrix_index_a/b` are the XF matrix index registers,
  // used when the vertices have no matrix indices. `v` is the vertex the
  // draw's load() calls fill.
  void begin(u32 matrix_index_a, u32 matrix_index_b, InputVertex& v) const;

  // Decodes one vertex from `src` (after begin()). Attributes the vertex
  // lacks keep their previous values in `v` (normals), or get defaults
  // (colours: white; texture coordinates: 0).
  GX_INLINE void load(const u8* src, InputVertex& v) const;

  bool has_normal() const { return normal_.type != 0; }

  // The common fast layout for a fused draw loop: INDEX16 float3 positions,
  // INDEX16 float2 texture coordinate 0 (or none), no normals or colour 1,
  // and colour 0 absent (1), DIRECT RGBA8 (2) or INDEX16 RGBA8 (3). Bit 2
  // set when texture coordinate 0 is present. 0: use the generic loader.
  u32 fast_common_layout() const {
    if (!fast_ || pos_.type != INDEX16 || pos_.count != 3 || pos_.format < 4) return 0;
    if (normal_.type != NOT_PRESENT || color_[1].type != NOT_PRESENT) return 0;
    u32 cm = color_[0].type == NOT_PRESENT ? 1u
           : color_[0].type == DIRECT       ? 2u
           : color_[0].type == INDEX16      ? 3u
                                            : 0u;
    if (!cm) return 0;
    bool tex = false;
    if (num_tex_slots_ > 1) return 0;
    if (num_tex_slots_ == 1) {
      if (tex_slots_[0] != 0 || tex_[0].type != INDEX16 || tex_[0].count != 2 || tex_[0].format < 4) return 0;
      tex = true;
    }
    return cm | (tex ? 4u : 0u);
  }
  const u8* fast_ram_ptr() const { return ram_; }
  u32 fast_ram_size_v() const { return ram_size_; }
  u32 fast_pos_base() const { return array_base_[ARRAY_POSITION]; }
  u32 fast_pos_stride() const { return array_stride_[ARRAY_POSITION]; }
  u32 fast_color_base() const { return array_base_[ARRAY_COLOR0]; }
  u32 fast_color_stride() const { return array_stride_[ARRAY_COLOR0]; }
  u32 fast_tex_base() const { return array_base_[ARRAY_TEX0]; }
  u32 fast_tex_stride() const { return array_stride_[ARRAY_TEX0]; }
  u32 fast_tex1_base() const { return array_base_[ARRAY_TEX0 + 1]; }
  u32 fast_tex1_stride() const { return array_stride_[ARRAY_TEX0 + 1]; }
  u8 fast_default_posmtx() const { return default_posmtx_; }
  u8 fast_default_texmtx(u32 i) const { return default_texmtx_[i]; }
  // Broader indexed unlit layout for the general 4-wide SIMD unlit loop:
  // INDEX8/INDEX16 float3 positions, no normals or colour 1, absent/DIRECT/
  // INDEX8/INDEX16 RGBA8 colour 0, and 0..2 INDEX8/INDEX16 float2 texcoords.
  bool fast_unlit_indexed_layout() const {
    if (matrix_flags_ != 0 || !(pos_.type == INDEX8 || pos_.type == INDEX16) || pos_.count != 3 || pos_.format < 4)
      return false;
    if (normal_.type != NOT_PRESENT || color_[1].type != NOT_PRESENT) return false;
    if (color_[0].type != NOT_PRESENT && color_[0].format < 5) return false;
    if (num_tex_slots_ > 2) return false;
    for (u32 s = 0; s < num_tex_slots_; ++s) {
      if (tex_slots_[s] != s) return false;
      if (!(tex_[s].type == INDEX8 || tex_[s].type == INDEX16) || tex_[s].format < 4 || tex_[s].count != 2)
        return false;
    }
    return true;
  }
  bool fast_lit_layout() const {
    if (matrix_flags_ != 0 || !(pos_.type == INDEX8 || pos_.type == INDEX16) || pos_.format < 4 || pos_.count != 3)
      return false;
    if (normal_index3_ || !(normal_.type == INDEX16 || normal_.type == INDEX8) || normal_.count != 3) return false;
    if (normal_.format != 1 && normal_.format != 3 && normal_.format < 4) return false;  // s8, s16, or f32
    if (color_[1].type != NOT_PRESENT) return false;
    if (color_[0].type != NOT_PRESENT) {
      if (color_[0].type != DIRECT && color_[0].type != INDEX8 && color_[0].type != INDEX16) return false;
      if (color_[0].format < 5) return false;
    }
    if (num_tex_slots_ > 2) return false;
    for (u32 s = 0; s < num_tex_slots_; ++s) {
      if (tex_slots_[s] != s) return false;
      if (!(tex_[s].type == INDEX8 || tex_[s].type == INDEX16) || tex_[s].format < 4 || tex_[s].count != 2)
        return false;
    }
    return true;
  }
  u32 fast_pos_type() const { return pos_.type; }
  u32 fast_norm_type() const { return normal_.type; }
  u32 fast_norm_format() const { return normal_.format; }
  u32 fast_norm_base() const { return array_base_[ARRAY_NORMAL]; }
  u32 fast_norm_stride() const { return array_stride_[ARRAY_NORMAL]; }
  u32 fast_color_type() const { return color_[0].type; }
  u32 fast_tex_type(u32 s) const { return tex_[s].type; }
  u32 fast_num_tex() const { return num_tex_slots_; }
  bool fast_has_tex() const { return num_tex_slots_ >= 1; }

 private:
  enum : u32 { NOT_PRESENT = 0, DIRECT = 1, INDEX8 = 2, INDEX16 = 3 };
  // Array numbers (CP_ARRAY_BASE + n).
  enum : u32 { ARRAY_POSITION = 0, ARRAY_NORMAL = 1, ARRAY_COLOR0 = 2, ARRAY_TEX0 = 4 };
  static constexpr u32 kComponentSize[8] = {1, 1, 2, 2, 4, 4, 4, 4};  // u8, s8, u16, s16, f32 (5-7 act as f32)
  static constexpr u32 kColorSize[8] = {2, 3, 4, 2, 3, 4, 4, 4};      // 565, 888, 888x, 4444, 6666, 8888

  struct Attr {
    u32 type = 0;     // 0 not present, 1 direct, 2 index8, 3 index16
    u32 format = 0;   // component or colour format
    u32 count = 0;    // components
    float scale = 1;  // dequantisation for integer formats
  };

  static u16 be16(const u8* p) {
    u16 v;
    std::memcpy(&v, p, 2);
    return __builtin_bswap16(v);
  }
  static u32 be32(const u8* p) {
    u32 v;
    std::memcpy(&v, p, 4);
    return __builtin_bswap32(v);
  }
  GX_INLINE static float component(const u8* p, u32 format, float scale) {
    switch (format) {
      case 0: return p[0] * scale;
      case 1: return static_cast<s8>(p[0]) * scale;
      case 2: return be16(p) * scale;
      case 3: return static_cast<s16>(be16(p)) * scale;
      default: return std::bit_cast<float>(be32(p));
    }
  }
  static u32 index_size(u32 type) { return type == INDEX8 ? 1 : type == INDEX16 ? 2 : 0; }
  GX_INLINE static std::array<u8, 4> read_color(const u8* p, u32 format);

  // Returns the attribute's data: in the stream (direct) or in the array
  // (indexed). Advances `src` past what the stream holds.
  GX_INLINE const u8* fetch(const Attr& a, u32 array, const u8*& src, u32 bytes) const {
    if (a.type == DIRECT) {
      const u8* p = src;
      src += bytes;
      return p;
    }
    if (a.type == NOT_PRESENT) return nullptr;  // (a format without a position)
    const u32 index = a.type == INDEX8 ? *src : be16(src);
    src += index_size(a.type);
    const u32 addr = (array_base_[array] + index * array_stride_[array]) & 0x1FFFFFFF;
    return u64{addr} + bytes <= ram_size_ ? ram_ + addr : nullptr;
  }
  void setup_slow(const u32* cp, u8 vat, const u8* ram, u32 ram_size);
  void load_normals(const u8*& src, InputVertex& v) const;
  GX_INLINE void load_fast(const u8* src, InputVertex& v) const;
  GX_INLINE void load_colors(const u8*& src, InputVertex& v) const;

  // The CP words and memory the setup came from: setup() is skipped while
  // they stay the same (most draws).
  u32 key_[5 + 32] = {};
  const u8* key_ram_ = nullptr;
  u32 key_ram_size_ = 0;
  u32 used_arrays_mask_ = 0;
  bool keyed_ = false;

  u32 size_ = 0;
  u32 matrix_flags_ = 0;  // VCD bits 0-8: position and texture matrix indices present
  bool normal_index3_ = false;
  Attr pos_, normal_, color_[2], tex_[8];
  u32 pos_bytes_ = 0;
  u32 tex_slots_[8] = {};  // the texture coordinates present, in order
  u32 num_tex_slots_ = 0;
  bool colors_present_ = false;
  // GP 2's usual layout (81% of the vertices in its busiest courses), which
  // load_fast() decodes with no format switches: no matrix indices or
  // normals, a float xyz position, an RGBA8 colour 0 or none, and a float st
  // texture coordinate 0 or none.
  bool fast_ = false;
  u32 array_base_[16] = {}, array_stride_[16] = {};
  const u8* ram_ = nullptr;
  u32 ram_size_ = 0;
  // From begin(): the matrix rows for vertices without matrix indices.
  mutable u8 default_posmtx_ = 0;
  mutable u8 default_texmtx_[8] = {};
};

GX_INLINE void VertexLoader::load_fast(const u8* src, InputVertex& v) const {
  constexpr std::array<u8, 4> kWhite{0xFF, 0xFF, 0xFF, 0xFF};
  v.skip = false;
  if (pos_.type == INDEX8 && *src == 0xFF) v.skip = true;
  if (pos_.type == INDEX16 && be16(src) == 0xFFFF) v.skip = true;
  if (const u8* p = fetch(pos_, ARRAY_POSITION, src, 12)) {
    v.pos[0] = std::bit_cast<float>(be32(p));
    v.pos[1] = std::bit_cast<float>(be32(p + 4));
    v.pos[2] = std::bit_cast<float>(be32(p + 8));
  } else {
    v.skip = true;
  }
  if (color_[0].type != NOT_PRESENT) {
    const u8* p = fetch(color_[0], ARRAY_COLOR0, src, 4);
    v.color[0] = p ? std::array<u8, 4>{p[0], p[1], p[2], p[3]} : kWhite;
    v.color[1] = kWhite;
  }
  if (num_tex_slots_) {
    if (const u8* p = fetch(tex_[0], ARRAY_TEX0, src, 8)) {
      v.tex[0][0] = std::bit_cast<float>(be32(p));
      v.tex[0][1] = std::bit_cast<float>(be32(p + 4));
    } else {
      v.tex[0][0] = v.tex[0][1] = 0.0f;
    }
  }
}

GX_INLINE void VertexLoader::load(const u8* src, InputVertex& v) const {
  if (fast_) {
    load_fast(src, v);
    return;
  }
  // Matrix indices: from the vertex if present, else the XF registers (set
  // by begin()).
  if (matrix_flags_) {
    v.posmtx = static_cast<u8>((matrix_flags_ & 1) ? (*src++ & 0x3F) : default_posmtx_);
    for (u32 i = 0; i < 8; ++i)
      v.texmtx[i] = static_cast<u8>((matrix_flags_ & (2u << i)) ? (*src++ & 0x3F) : default_texmtx_[i]);
  }

  // Position. An index of all ones means "skip this vertex".
  v.skip = false;
  if (pos_.type == INDEX8 && *src == 0xFF) v.skip = true;
  if (pos_.type == INDEX16 && be16(src) == 0xFFFF) v.skip = true;
  if (const u8* p = fetch(pos_, ARRAY_POSITION, src, pos_bytes_)) {
    const u32 step = kComponentSize[pos_.format];
    v.pos[0] = component(p, pos_.format, pos_.scale);
    v.pos[1] = component(p + step, pos_.format, pos_.scale);
    v.pos[2] = pos_.count == 3 ? component(p + 2 * step, pos_.format, pos_.scale) : 0.0f;
  } else {
    v.skip = true;
  }

  if (normal_.type != NOT_PRESENT) load_normals(src, v);
  if (colors_present_) load_colors(src, v);

  // Texture coordinates (begin() zeroed the ones the vertices lack).
  for (u32 s = 0; s < num_tex_slots_; ++s) {
    const u32 i = tex_slots_[s];
    const Attr& t = tex_[i];
    const u32 step = kComponentSize[t.format];
    v.tex[i][0] = v.tex[i][1] = 0.0f;
    if (const u8* p = fetch(t, ARRAY_TEX0 + i, src, t.count * step)) {
      v.tex[i][0] = component(p, t.format, t.scale);
      if (t.count == 2) v.tex[i][1] = component(p + step, t.format, t.scale);
    }
  }
}

GX_INLINE std::array<u8, 4> VertexLoader::read_color(const u8* p, u32 format) {
  auto expand4 = [](u32 v) { return static_cast<u8>(v * 17); };
  auto expand5 = [](u32 v) { return static_cast<u8>((v << 3) | (v >> 2)); };
  auto expand6 = [](u32 v) { return static_cast<u8>((v << 2) | (v >> 4)); };
  switch (format) {
    case 0: {  // RGB565
      const u32 v = be16(p);
      return {expand5(v >> 11), expand6((v >> 5) & 0x3F), expand5(v & 0x1F), 0xFF};
    }
    case 1:  // RGB888
    case 2:  // RGB888x
      return {p[0], p[1], p[2], 0xFF};
    case 3:  // RGBA4444
      return {expand4(p[0] >> 4), expand4(p[0] & 0xF), expand4(p[1] >> 4), expand4(p[1] & 0xF)};
    case 4: {  // RGBA6666
      const u32 v = (u32{p[0]} << 16) | (u32{p[1]} << 8) | p[2];
      return {expand6(v >> 18), expand6((v >> 12) & 0x3F), expand6((v >> 6) & 0x3F), expand6(v & 0x3F)};
    }
    default:  // RGBA8888
      return {p[0], p[1], p[2], p[3]};
  }
}

GX_INLINE void VertexLoader::load_colors(const u8*& src, InputVertex& v) const {
  // Colour 0 feeds channel 0 and colour 1 channel 1 when both are present; a
  // lone colour 1 feeds channel 0. Missing colours are white.
  constexpr std::array<u8, 4> kWhite{0xFF, 0xFF, 0xFF, 0xFF};
  std::array<u8, 4> colors[2] = {kWhite, kWhite};
  bool present[2] = {false, false};
  for (u32 i = 0; i < 2; ++i) {
    if (color_[i].type == NOT_PRESENT) continue;
    if (const u8* p = fetch(color_[i], ARRAY_COLOR0 + i, src, kColorSize[color_[i].format])) {
      colors[i] = read_color(p, color_[i].format);
      present[i] = true;
    }
  }
  if (present[0]) {
    v.color[0] = colors[0];
    v.color[1] = present[1] ? colors[1] : kWhite;
  } else {
    v.color[0] = present[1] ? colors[1] : kWhite;
    v.color[1] = kWhite;
  }
}

}  // namespace gx
