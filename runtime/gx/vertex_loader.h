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
#include <vector>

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
  bool extra_tex_dirty;       // true if tex[1..7] were written and may need zeroing
};

class VertexLoader {
 public:
  // Reads guest memory: returns a pointer to `size` bytes at physical
  // address `addr`, or nullptr.
  using MemoryReader = const u8* (*)(void* context, u32 addr, u32 size);

  // Configures the loader for vertex attribute table `vat` from the CP
  // registers (indexed by CP register address). Indexed attributes are read
  // from `ram` (guest MEM1, `ram_size` bytes). Cheap when nothing changed;
  // passing a non-zero `cp_generation` from gx::Decoder skips the key compare.
  void setup(const u32* cp, u8 vat, const u8* ram, u32 ram_size, u32 cp_generation = 0);

  // Bytes per vertex in the command stream.
  u32 size() const { return size_; }

  // Starts a draw: `matrix_index_a/b` are the XF matrix index registers,
  // used when the vertices have no matrix indices. `v` is the vertex the
  // draw's load() calls fill.
  void begin(u32 matrix_index_a, u32 matrix_index_b, InputVertex& v, u32 num_texgens = 8) const;

  // Decodes one vertex from `src` (after begin()). Attributes the vertex
  // lacks keep their previous values in `v` (normals), or get defaults
  // (colours: white; texture coordinates: 0).
  GX_INLINE void load(const u8* src, InputVertex& v) const;

  bool has_normal() const { return normal_.type != 0; }
  bool is_fast() const { return fast_; }
  bool is_fast_idx16() const { return fast_idx16_; }
  bool is_lit_idx16() const { return lit_idx16_; }
  bool can_skip() const { return pos_.type == INDEX8 || pos_.type == INDEX16; }
  bool has_matrix_indices() const { return matrix_flags_ != 0; }
  bool has_color0() const { return color_[0].type != NOT_PRESENT; }
  bool has_tex0() const { return num_tex_slots_ == 1 && tex_slots_[0] == 0; }
  u32 num_tex_slots() const { return num_tex_slots_; }
  u32 max_tex_slot() const { return num_tex_slots_ ? tex_slots_[num_tex_slots_ - 1] + 1 : 0; }

  // Fast single-vertex loader for GP 2's dominant layout (INDEX16 f32x3 pos,
  // RGBA8 color0, f32x2 tex0), used by the bit-exact CPU path.
  GX_INLINE void load_fast_idx16(const u8* src, float* pos, u32& color0, float* tex0, bool& skip) const {
    const u32 pi = be16(src);
    const u32 ci = be16(src + 2);
    const u32 ti = be16(src + 4);
    const u32 pa = (array_base_[ARRAY_POSITION] + pi * array_stride_[ARRAY_POSITION]) & 0x1FFFFFFFu;
    if (pi == 0xFFFFu || u64{pa} + 12 > ram_size_) {
      skip = true;
    } else {
      skip = false;
      const u8* p = ram_ + pa;
      pos[0] = std::bit_cast<float>(be32(p));
      pos[1] = std::bit_cast<float>(be32(p + 4));
      pos[2] = std::bit_cast<float>(be32(p + 8));
    }
    const u32 ca = (array_base_[ARRAY_COLOR0] + ci * array_stride_[ARRAY_COLOR0]) & 0x1FFFFFFFu;
    if (u64{ca} + 4 <= ram_size_) {
      std::memcpy(&color0, ram_ + ca, 4);
    } else {
      color0 = 0xFFFFFFFFu;
    }
    const u32 ta = (array_base_[ARRAY_TEX0] + ti * array_stride_[ARRAY_TEX0]) & 0x1FFFFFFFu;
    if (u64{ta} + 8 <= ram_size_) {
      const u8* p = ram_ + ta;
      tex0[0] = std::bit_cast<float>(be32(p));
      tex0[1] = std::bit_cast<float>(be32(p + 4));
    } else {
      tex0[0] = tex0[1] = 0.0f;
    }
  }

  // Batch loader for GP 2's dominant layout into FastGpuVertex: hoists array
  // pointers/strides and RAM bounds out of the loop and only touches `skip`
  // if a vertex actually triggers the skip index or out-of-range fallback.
  template <typename OutVertex>
  GX_INLINE void load_fast_idx16_batch(const u8* src, u32 count, OutVertex* dst, std::vector<u8>& skip,
                                       bool& any_skip) const {
    any_skip = false;
    if (ram_size_ < 12) [[unlikely]] {
      skip.assign(count, 1);
      any_skip = true;
      std::memset(dst, 0, std::size_t{count} * sizeof(OutVertex));
      return;
    }
    const u8* const ram = ram_;
    const u32 lim12 = ram_size_ - 12;
    const u32 lim8 = ram_size_ - 8;
    const u32 lim4 = ram_size_ - 4;
    const u32 pbase = array_base_[ARRAY_POSITION], pstride = array_stride_[ARRAY_POSITION];
    const u32 cbase = array_base_[ARRAY_COLOR0], cstride = array_stride_[ARRAY_COLOR0];
    const u32 tbase = array_base_[ARRAY_TEX0], tstride = array_stride_[ARRAY_TEX0];

    for (u32 i = 0; i < count; ++i, src += 6) {
      const u32 pi = be16(src);
      const u32 ci = be16(src + 2);
      const u32 ti = be16(src + 4);
      const u32 pa = (pbase + pi * pstride) & 0x1FFFFFFFu;
      OutVertex& v = dst[i];
      if (pi == 0xFFFFu || pa > lim12) [[unlikely]] {
        if (!any_skip) {
          skip.assign(count, 0);
          any_skip = true;
        }
        skip[i] = 1;
        v.pos[0] = v.pos[1] = v.pos[2] = 0.0f;
      } else {
        const u8* p = ram + pa;
        const u64 xy = be64(p);
        v.pos[0] = std::bit_cast<float>(static_cast<u32>(xy >> 32));
        v.pos[1] = std::bit_cast<float>(static_cast<u32>(xy));
        v.pos[2] = std::bit_cast<float>(be32(p + 8));
      }
      const u32 ca = (cbase + ci * cstride) & 0x1FFFFFFFu;
      if (ca <= lim4) [[likely]] {
        std::memcpy(&v.color0, ram + ca, 4);
      } else {
        v.color0 = 0xFFFFFFFFu;
      }
      const u32 ta = (tbase + ti * tstride) & 0x1FFFFFFFu;
      if (ta <= lim8) [[likely]] {
        const u64 st = be64(ram + ta);
        v.tex0[0] = std::bit_cast<float>(static_cast<u32>(st >> 32));
        v.tex0[1] = std::bit_cast<float>(static_cast<u32>(st));
      } else {
        v.tex0[0] = v.tex0[1] = 0.0f;
      }
    }
  }

  // Batch loader for lit/skinned 3D vertices into FullGpuVertex: hoists array
  // pointers, formats and strides out of the loop and writes directly into the
  // output buffer without bouncing through InputVertex.
  template <typename OutVertex>
  void load_lit_idx16_batch(const u8* src, u32 count, u32 mia, OutVertex* dst, std::vector<u8>& skip,
                            bool& any_skip, float* last_nrm) const {
    any_skip = false;
    if (ram_size_ < 12) [[unlikely]] {
      skip.assign(count, 1);
      any_skip = true;
      std::memset(dst, 0, std::size_t{count} * sizeof(OutVertex));
      return;
    }
    const u8* const ram = ram_;
    const u32 lim12 = ram_size_ - 12;
    const u32 lim8 = ram_size_ - 8;
    const u32 lim6 = ram_size_ - 6;
    const u32 lim4 = ram_size_ - 4;
    const bool has_pmtx = (matrix_flags_ & 1u) != 0;
    const bool nrm_f32 = normal_.format >= 4;
    const float nscale = normal_.scale;
    const bool has_col0 = color_[0].type != NOT_PRESENT;
    const bool has_tex0 = num_tex_slots_ >= 1;
    const bool has_tex1 = num_tex_slots_ >= 2;
    const u32 stride = size_;
    const u32 pos_off = has_pmtx ? 1u : 0u;
    const u32 nrm_off = pos_off + 2u;
    const u32 col_off = nrm_off + 2u;
    const u32 tex0_off = col_off + (has_col0 ? 2u : 0u);
    const u32 tex1_off = tex0_off + (has_tex0 ? 2u : 0u);
    const u32 pbase = array_base_[ARRAY_POSITION], pstride = array_stride_[ARRAY_POSITION];
    const u32 nbase = array_base_[ARRAY_NORMAL], nstride = array_stride_[ARRAY_NORMAL];
    const u32 cbase = array_base_[ARRAY_COLOR0], cstride = array_stride_[ARRAY_COLOR0];
    const u32 t0base = array_base_[ARRAY_TEX0], t0stride = array_stride_[ARRAY_TEX0];
    const u32 t1base = array_base_[ARRAY_TEX0 + 1], t1stride = array_stride_[ARRAY_TEX0 + 1];
    const u8 def_pmtx = static_cast<u8>(bits(mia, 0, 6));
    const u8 tmtx0 = static_cast<u8>(bits(mia, 6, 6));
    const u8 tmtx1 = static_cast<u8>(bits(mia, 12, 6));
    const u8 tmtx2 = static_cast<u8>(bits(mia, 18, 6));
    const u8 tmtx3 = static_cast<u8>(bits(mia, 24, 6));
    float nx = last_nrm[0], ny = last_nrm[1], nz = last_nrm[2];

    for (u32 i = 0; i < count; ++i, src += stride) {
      OutVertex& v = dst[i];
      v.mtx[0] = has_pmtx ? static_cast<u8>(src[0] & 0x3Fu) : def_pmtx;
      v.mtx[1] = tmtx0;
      v.mtx[2] = tmtx1;
      v.mtx[3] = tmtx2;
      v.mtx2[0] = tmtx3;
      v.mtx2[1] = v.mtx2[2] = v.mtx2[3] = 0;

      const u32 pi = be16(src + pos_off);
      const u32 pa = (pbase + pi * pstride) & 0x1FFFFFFFu;
      if (pi == 0xFFFFu || pa > lim12) [[unlikely]] {
        if (!any_skip) {
          skip.assign(count, 0);
          any_skip = true;
        }
        skip[i] = 1;
        v.pos[0] = v.pos[1] = v.pos[2] = 0.0f;
      } else {
        const u8* p = ram + pa;
        const u64 xy = be64(p);
        v.pos[0] = std::bit_cast<float>(static_cast<u32>(xy >> 32));
        v.pos[1] = std::bit_cast<float>(static_cast<u32>(xy));
        v.pos[2] = std::bit_cast<float>(be32(p + 8));
      }

      const u32 ni = be16(src + nrm_off);
      const u32 na = (nbase + ni * nstride) & 0x1FFFFFFFu;
      if (nrm_f32) {
        if (na <= lim12) [[likely]] {
          const u8* p = ram + na;
          const u64 xy = be64(p);
          nx = std::bit_cast<float>(static_cast<u32>(xy >> 32));
          ny = std::bit_cast<float>(static_cast<u32>(xy));
          nz = std::bit_cast<float>(be32(p + 8));
        }
      } else if (na <= lim6) [[likely]] {
        const u8* p = ram + na;
        nx = static_cast<s16>(be16(p)) * nscale;
        ny = static_cast<s16>(be16(p + 2)) * nscale;
        nz = static_cast<s16>(be16(p + 4)) * nscale;
      }
      v.normal[0] = nx, v.normal[1] = ny, v.normal[2] = nz;

      if (has_col0) {
        const u32 ca = (cbase + u32{be16(src + col_off)} * cstride) & 0x1FFFFFFFu;
        if (ca <= lim4) [[likely]] std::memcpy(&v.color[0], ram + ca, 4);
        else v.color[0] = 0xFFFFFFFFu;
      } else {
        v.color[0] = 0xFFFFFFFFu;
      }
      v.color[1] = 0xFFFFFFFFu;

      if (has_tex0) {
        const u32 ta = (t0base + u32{be16(src + tex0_off)} * t0stride) & 0x1FFFFFFFu;
        if (ta <= lim8) [[likely]] {
          const u64 st = be64(ram + ta);
          v.tex[0][0] = std::bit_cast<float>(static_cast<u32>(st >> 32));
          v.tex[0][1] = std::bit_cast<float>(static_cast<u32>(st));
        } else {
          v.tex[0][0] = v.tex[0][1] = 0.0f;
        }
      } else {
        v.tex[0][0] = v.tex[0][1] = 0.0f;
      }
      if (has_tex1) {
        const u32 ta = (t1base + u32{be16(src + tex1_off)} * t1stride) & 0x1FFFFFFFu;
        if (ta <= lim8) [[likely]] {
          const u64 st = be64(ram + ta);
          v.tex[1][0] = std::bit_cast<float>(static_cast<u32>(st >> 32));
          v.tex[1][1] = std::bit_cast<float>(static_cast<u32>(st));
        } else {
          v.tex[1][0] = v.tex[1][1] = 0.0f;
        }
      } else {
        v.tex[1][0] = v.tex[1][1] = 0.0f;
      }
      v.tex[2][0] = v.tex[2][1] = 0.0f;
      v.tex[3][0] = v.tex[3][1] = 0.0f;
    }
    last_nrm[0] = nx, last_nrm[1] = ny, last_nrm[2] = nz;
  }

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

  GX_INLINE static u16 be16(const u8* p) {
    u16 v;
    std::memcpy(&v, p, 2);
#if defined(_MSC_VER) && !defined(__clang__)
    return _byteswap_ushort(v);
#else
    return __builtin_bswap16(v);
#endif
  }
  GX_INLINE static u32 be32(const u8* p) {
    u32 v;
    std::memcpy(&v, p, 4);
#if defined(_MSC_VER) && !defined(__clang__)
    return _byteswap_ulong(v);
#else
    return __builtin_bswap32(v);
#endif
  }
  GX_INLINE static u64 be64(const u8* p) {
    u64 v;
    std::memcpy(&v, p, 8);
#if defined(_MSC_VER) && !defined(__clang__)
    return _byteswap_uint64(v);
#else
    return __builtin_bswap64(v);
#endif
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
  void load_normals(const u8*& src, InputVertex& v) const;
  GX_INLINE void load_fast(const u8* src, InputVertex& v) const;
  GX_INLINE void load_colors(const u8*& src, InputVertex& v) const;

  // The CP words and memory the setup came from: setup() is skipped while
  // they stay the same (most draws).
  u32 key_[5 + 32] = {};
  const u8* key_ram_ = nullptr;
  u32 key_ram_size_ = 0;
  u32 key_gen_ = 0;
  u8 key_vat_ = 0xFF;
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
  bool fast_idx16_ = false;  // fast_ with INDEX16 pos, color0, tex0
  bool lit_idx16_ = false;   // INDEX16 float pos + float/s16 normal + optional col0 + 0-2 float texcoords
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
    v.tex[0][0] = v.tex[0][1] = 0.0f;
    if (const u8* p = fetch(tex_[0], ARRAY_TEX0, src, 8)) {
      v.tex[0][0] = std::bit_cast<float>(be32(p));
      v.tex[0][1] = std::bit_cast<float>(be32(p + 4));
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

  if (normal_.type != NOT_PRESENT) {
    if (normal_.count == 3 && normal_.format >= 4) {
      if (const u8* p = fetch(normal_, ARRAY_NORMAL, src, 12)) {
        v.normal[0][0] = std::bit_cast<float>(be32(p));
        v.normal[0][1] = std::bit_cast<float>(be32(p + 4));
        v.normal[0][2] = std::bit_cast<float>(be32(p + 8));
      }
    } else if (normal_.count == 3 && normal_.format == 3) {
      if (const u8* p = fetch(normal_, ARRAY_NORMAL, src, 6)) {
        const float s = normal_.scale;
        v.normal[0][0] = static_cast<s16>(be16(p)) * s;
        v.normal[0][1] = static_cast<s16>(be16(p + 2)) * s;
        v.normal[0][2] = static_cast<s16>(be16(p + 4)) * s;
      }
    } else {
      load_normals(src, v);
    }
  }
  if (colors_present_) load_colors(src, v);

  // Texture coordinates (begin() zeroed the ones the vertices lack).
  for (u32 s = 0; s < num_tex_slots_; ++s) {
    const u32 i = tex_slots_[s];
    if (i != 0) v.extra_tex_dirty = true;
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
