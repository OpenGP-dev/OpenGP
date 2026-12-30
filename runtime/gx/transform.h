// SPDX-License-Identifier: GPL-3.0-or-later
//
// The transform unit (XF): its memory (matrices, lights, registers) and
// the per-vertex work it does. Vertices are transformed on the CPU, so the
// host GPU only rasterises: position and normal transform, projection,
// lighting of the two colour channels, and texture coordinate generation.
//
// The register state is decoded once per draw (prepare()), so the
// per-vertex path only does arithmetic.
//
// Based on the Dolphin software renderer's TransformUnit.cpp (Copyright
// Dolphin Emulator Project, GPL-2.0-or-later).
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>

#include "gx/regs.h"
#include "gx/vertex_loader.h"

namespace gx {

struct TransformedVertex {
  float clip[4];     // projected position (GX clip space)
  u32 color[2];      // RGBA8 (red in the lowest byte), as the TEV sees them
  float tex[8][3];   // s, t, q
};

class XfUnit {
 public:
  XfUnit();

  u32 reg(u16 addr) const { return addr < XF_END ? mem_[addr] : 0; }
  float f(u16 addr) const { return addr < XF_END ? fmem_[addr] : 0.0f; }
  void write(u16 addr, u32 value) {
    if (addr >= XF_END) return;
    if (mem_[addr] == value) return;
    mem_[addr] = value;
    fmem_[addr] = std::bit_cast<float>(value);
    if (addr < XF_LIGHTS) return;  // matrices are read directly from fmem_
    if (addr < XF_LIGHTS + 128) {
      dirty_lights_ |= static_cast<u8>(1u << ((addr - XF_LIGHTS) >> 4));
      dirty_ = true;
    } else if (addr >= XF_NUM_COLORS && addr <= XF_ALPHA0_CTRL + 1) {
      dirty_channels_ = true;
      dirty_ = true;
    } else if (addr == XF_DUAL_TEX || (addr >= XF_NUM_TEXGENS && addr < XF_END)) {
      dirty_texgens_ = true;
      dirty_ = true;
    } else if (addr >= XF_PROJECTION && addr <= XF_PROJECTION + 6) {
      dirty_proj_ = true;
      dirty_ = true;
    }
  }

  // Viewport: half width/height (height is negative for the usual y-down
  // EFB), depth range and origin (x/y include the 342 pixel offset).
  float viewport_wd() const { return fmem_[XF_VIEWPORT + 0]; }
  float viewport_ht() const { return fmem_[XF_VIEWPORT + 1]; }
  float viewport_zrange() const { return fmem_[XF_VIEWPORT + 2]; }
  float viewport_x() const { return fmem_[XF_VIEWPORT + 3]; }
  float viewport_y() const { return fmem_[XF_VIEWPORT + 4]; }
  float viewport_farz() const { return fmem_[XF_VIEWPORT + 5]; }
  u32 num_texgens() const { return mem_[XF_NUM_TEXGENS] & 0xF; }
  bool perspective() const { return mem_[XF_PROJECTION + 6] == 0; }

  // Decodes the registers for the next draws (cheap if nothing changed).
  GX_INLINE void prepare() {
    if (dirty_) [[unlikely]] prepare_slow();
  }
  // Starts a draw (after prepare()): `out` is the vertex the draw's
  // transform() calls fill. Sets the texture coordinates no generator
  // writes.
  void begin(TransformedVertex& out) const {
    for (u32 i = num_texgens_; i < 8; ++i) out.tex[i][0] = out.tex[i][1] = 0.0f, out.tex[i][2] = 1.0f;
  }
  // Transforms one vertex (after begin()). Defined below, for the draw loop
  // to inline: it runs for every vertex.
  GX_INLINE void transform(const InputVertex& in, TransformedVertex& out) const;

  // Fast path for the common layout: unlit, perspective, one regular
  // position/texcoord texgen without abc1/stq (the first texture coordinate
  // only). Cached by prepare().
  bool fast_unlit_tex1() const { return fast_unlit_tex1_; }
  // Broader unlit fast path: unlit, perspective, 0..2 regular texgens from
  // position, texcoord 0 or texcoord 1 (including abc1/stq). Cached by prepare().
  bool fast_unlit_ok() const { return fast_unlit_ok_; }
  u32 fast_num_colors() const { return num_colors_; }
  bool fast_color_from_vertex(u32 c) const { return color_[c].material_from_vertex; }
  bool fast_alpha_from_vertex(u32 c) const { return alpha_[c].material_from_vertex; }
  u32 fast_material_packed(u32 c) const {
    return u32{material_[c][0]} | (u32{material_[c][1]} << 8) | (u32{material_[c][2]} << 16) |
           (u32{material_[c][3]} << 24);
  }
  bool fast_src_pos() const { return texgens_[0].source == 0; }
  bool fast_dual_tex() const { return dual_tex_; }
  bool fast_post_normalize() const { return texgens_[0].post_normalize; }
  const float* fast_proj() const { return proj_; }
  const float* fast_matrix_row(u32 row) const { return &fmem_[XF_POS_MATRICES + row * 4]; }
  const float* fast_post_row() const { return &fmem_[XF_POST_MATRICES + texgens_[0].post_row * 4]; }

  // Fused-transform preconditions for the common lit layouts: perspective,
  // normals, at most two regular texgens (from position, normal, texcoord 0
  // or texcoord 1) and unlit alpha channels. Cached by prepare().
  bool fast_lit_ok() const { return fast_lit_ok_; }
  u32 fast_lit_ncolors() const { return num_colors_; }
  u32 fast_lit_ntexgens() const { return num_texgens_; }
  u32 fast_tg_source(u32 i) const { return texgens_[i].source; }
  bool fast_tg_abc1(u32 i) const { return texgens_[i].abc1; }
  bool fast_tg_stq(u32 i) const { return texgens_[i].stq; }
  bool fast_tg_post_norm(u32 i) const { return texgens_[i].post_normalize; }
  const float* fast_tg_post_row(u32 i) const { return &fmem_[XF_POST_MATRICES + texgens_[i].post_row * 4]; }
  bool fast_color_lighting(u32 c) const { return color_[c].lighting; }
  bool fast_color_amb_from_vertex(u32 c) const { return color_[c].ambient_from_vertex; }
  u32 fast_color_diffuse(u32 c) const { return color_[c].diffuse; }
  u32 fast_color_attenuation(u32 c) const { return color_[c].attenuation; }
  u32 fast_color_mask(u32 c) const { return color_[c].light_mask; }
  u32 fast_ambient_packed(u32 c) const {
    return u32{ambient_[c][0]} | (u32{ambient_[c][1]} << 8) | (u32{ambient_[c][2]} << 16) |
           (u32{ambient_[c][3]} << 24);
  }
  const float* fast_light_color(u32 i) const { return lights_[i].color; }
  const float* fast_light_cosatt(u32 i) const { return lights_[i].cosatt; }
  const float* fast_light_distatt(u32 i) const { return lights_[i].distatt; }
  const float* fast_light_distatt_norm(u32 i) const { return lights_[i].distatt_norm; }
  const float* fast_light_pos(u32 i) const { return lights_[i].pos; }
  const float* fast_light_dir(u32 i) const { return lights_[i].dir; }
  const float* fast_normal_matrix(u32 row) const { return &fmem_[XF_NORMAL_MATRICES + (row & 31) * 3]; }
  GX_INLINE void transform_unlit_tex1(const InputVertex& in, float clip[4], u32 color[2], float tex[3]) const;

 private:
  struct Channel {
    bool material_from_vertex, lighting, ambient_from_vertex;
    u32 diffuse;      // 0 none, 1 sign, 2 clamp
    u32 attenuation;  // 0 none, 1 specular, 2 directional, 3 spot
    u32 light_mask;
  };
  struct Light {
    float color[4];  // RGBA
    float cosatt[3], distatt[3], distatt_norm[3], pos[3], dir[3];
  };
  struct TexGen {
    bool stq, abc1;
    u32 type;    // 0 regular, 1 emboss, 2 colour 0, 3 colour 1
    u32 source;  // 0 position, 1 normal, 2 colours, 3 tangent, 4 binormal, 5+ texture coordinate n
    u32 emboss_source, emboss_light;
    u32 post_row;  // dual texture transform
    bool post_normalize;
  };

  // A vertex with lighting or normals (the general case, out of line).
  void prepare_slow();
  void transform_lit(const InputVertex& in, TransformedVertex& out) const;
  // Texture coordinate generator `i` of the types that need no normals or
  // lights (regular, colour).
  GX_INLINE void texgen(u32 i, const InputVertex& in, const u8 (*colors)[4], TransformedVertex& out) const;

  // XF memory as raw words and as floats (padded: texture matrix rows can
  // reach past the position matrices).
  std::array<u32, XF_END> mem_{};
  std::array<float, XF_END + 16> fmem_{};

  // Decoded by prepare().
  bool dirty_ = true;
  bool dirty_proj_ = true, dirty_channels_ = true, dirty_texgens_ = true;
  u8 dirty_lights_ = 0xFF;
  bool perspective_ = true;
  float proj_[6] = {};
  Channel color_[2] = {}, alpha_[2] = {};
  u8 material_[2][4] = {}, ambient_[2][4] = {};
  Light lights_[8] = {};
  bool lighting_ = false, texgen_normals_ = false, normals_ = false, dual_tex_ = false;
  bool fast_unlit_tex1_ = false, fast_unlit_ok_ = false, fast_lit_ok_ = false;
  u32 num_colors_ = 1, num_texgens_ = 0;
  TexGen texgens_[8] = {};
};

GX_INLINE void XfUnit::texgen(u32 i, const InputVertex& in, const u8 (*colors)[4], TransformedVertex& out) const {
  const TexGen& tg = texgens_[i];
  float dx, dy, dz;
  if (tg.type == 0) {  // regular: matrix times a source row
    float sx = 0, sy = 0, sz = 0;
    switch (tg.source) {
      case 0: sx = in.pos[0], sy = in.pos[1], sz = in.pos[2]; break;
      case 1: sx = in.normal[0][0], sy = in.normal[0][1], sz = in.normal[0][2]; break;
      case 3: sx = in.normal[1][0], sy = in.normal[1][1], sz = in.normal[1][2]; break;
      case 4: sx = in.normal[2][0], sy = in.normal[2][1], sz = in.normal[2][2]; break;
      case 2: break;  // colours: only valid for the colour texgen types
      default: {
        const u32 t = tg.source - 5 < 7 ? tg.source - 5 : 7;
        sx = in.tex[t][0], sy = in.tex[t][1], sz = 1.0f;
        break;
      }
    }
    if (std::isnan(sx)) sx = 1.0f;
    if (std::isnan(sy)) sy = 1.0f;
    if (std::isnan(sz)) sz = 1.0f;
    if (!tg.abc1) sz = 1.0f;
    const float* m = &fmem_[XF_POS_MATRICES + in.texmtx[i] * 4];
    dx = m[0] * sx + m[1] * sy + m[2] * sz + m[3];
    dy = m[4] * sx + m[5] * sy + m[6] * sz + m[7];
    dz = tg.stq ? m[8] * sx + m[9] * sy + m[10] * sz + m[11] : 1.0f;
    if (dual_tex_) {
      if (tg.post_normalize) {
        const float len = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (len != 0.0f) dx = dx / len, dy = dy / len, dz = dz / len;
      }
      const float* p = &fmem_[XF_POST_MATRICES + tg.post_row * 4];
      const float px = p[0] * dx + p[1] * dy + p[2] * dz + p[3];
      const float py = p[4] * dx + p[5] * dy + p[6] * dz + p[7];
      const float pz = p[8] * dx + p[9] * dy + p[10] * dz + p[11];
      dx = px, dy = py, dz = pz;
    }
    // q = 0 is a special case on hardware.
    if (dz == 0.0f) {
      dx = std::clamp(dx / 2.0f, -1.0f, 1.0f);
      dy = std::clamp(dy / 2.0f, -1.0f, 1.0f);
    }
  } else {  // colour 0 / colour 1: red and green become s and t
    const u8* c = colors[tg.type & 1];  // types 4-7 are not valid: keep them in bounds
    dx = c[0] / 255.0f, dy = c[1] / 255.0f, dz = 1.0f;
  }
  out.tex[i][0] = dx, out.tex[i][1] = dy, out.tex[i][2] = dz;
}

GX_INLINE void XfUnit::transform_unlit_tex1(const InputVertex& in, float clip[4], u32 color[2], float tex[3]) const {
  const float* m = &fmem_[XF_POS_MATRICES + in.posmtx * 4];
  const float x = in.pos[0], y = in.pos[1], z = in.pos[2];
  const float vx = m[0] * x + m[1] * y + m[2] * z + m[3];
  const float vy = m[4] * x + m[5] * y + m[6] * z + m[7];
  const float vz = m[8] * x + m[9] * y + m[10] * z + m[11];
  const float* p = proj_;
  clip[0] = p[0] * vx + p[1] * vz;
  clip[1] = p[2] * vy + p[3] * vz;
  clip[2] = (p[4] * vz + p[5]) * (1.0f - 1e-7f);
  clip[3] = -vz;

  if (num_colors_ >= 1) {
    const u8* mat0 = color_[0].material_from_vertex ? in.color[0].data() : material_[0];
    const u8 a0 = alpha_[0].material_from_vertex ? in.color[0][3] : material_[0][3];
    color[0] = u32{mat0[0]} | (u32{mat0[1]} << 8) | (u32{mat0[2]} << 16) | (u32{a0} << 24);
  } else {
    color[0] = 0;
  }
  if (num_colors_ >= 2) {
    const u8* mat1 = color_[1].material_from_vertex ? in.color[1].data() : material_[1];
    const u8 a1 = alpha_[1].material_from_vertex ? in.color[1][3] : material_[1][3];
    color[1] = u32{mat1[0]} | (u32{mat1[1]} << 8) | (u32{mat1[2]} << 16) | (u32{a1} << 24);
  } else {
    color[1] = 0;
  }

  const bool src_pos = texgens_[0].source == 0;
  float sx = src_pos ? x : in.tex[0][0];
  float sy = src_pos ? y : in.tex[0][1];
  if (std::isnan(sx)) sx = 1.0f;
  if (std::isnan(sy)) sy = 1.0f;
  const float* tm = &fmem_[XF_POS_MATRICES + in.texmtx[0] * 4];
  float dx = tm[0] * sx + tm[1] * sy + tm[2] + tm[3];
  float dy = tm[4] * sx + tm[5] * sy + tm[6] + tm[7];
  float dz = 1.0f;
  if (dual_tex_) {
    const TexGen& tg = texgens_[0];
    if (tg.post_normalize) {
      const float len = std::sqrt(dx * dx + dy * dy + dz * dz);
      if (len != 0.0f) dx = dx / len, dy = dy / len, dz = dz / len;
    }
    const float* pm = &fmem_[XF_POST_MATRICES + tg.post_row * 4];
    const float px = pm[0] * dx + pm[1] * dy + pm[2] * dz + pm[3];
    const float py = pm[4] * dx + pm[5] * dy + pm[6] * dz + pm[7];
    const float pz = pm[8] * dx + pm[9] * dy + pm[10] * dz + pm[11];
    dx = px, dy = py, dz = pz;
  }
  if (dz == 0.0f) {
    dx = std::clamp(dx / 2.0f, -1.0f, 1.0f);
    dy = std::clamp(dy / 2.0f, -1.0f, 1.0f);
  }
  tex[0] = dx, tex[1] = dy, tex[2] = dz;
}

GX_INLINE void XfUnit::transform(const InputVertex& in, TransformedVertex& out) const {
  if (lighting_ || normals_) {
    transform_lit(in, out);
    return;
  }
  // Position: model-view matrix (3x4), then projection.
  const float* m = &fmem_[XF_POS_MATRICES + in.posmtx * 4];
  const float x = in.pos[0], y = in.pos[1], z = in.pos[2];
  const float vx = m[0] * x + m[1] * y + m[2] * z + m[3];
  const float vy = m[4] * x + m[5] * y + m[6] * z + m[7];
  const float vz = m[8] * x + m[9] * y + m[10] * z + m[11];
  const float* p = proj_;
  if (perspective_) {
    out.clip[0] = p[0] * vx + p[1] * vz;
    out.clip[1] = p[2] * vy + p[3] * vz;
    out.clip[2] = (p[4] * vz + p[5]) * (1.0f - 1e-7f);
    out.clip[3] = -vz;
  } else {
    out.clip[0] = p[0] * vx + p[1];
    out.clip[1] = p[2] * vy + p[3];
    out.clip[2] = p[4] * vz + p[5];
    out.clip[3] = 1.0f;
  }

  // Colours, unlit: from the vertex or the material register.
  u8 colors[2][4];
  for (u32 c = 0; c < 2; ++c) {
    const u8* mat = color_[c].material_from_vertex ? in.color[c].data() : material_[c];
    colors[c][0] = mat[0], colors[c][1] = mat[1], colors[c][2] = mat[2];
    colors[c][3] = alpha_[c].material_from_vertex ? in.color[c][3] : material_[c][3];
  }
  for (u32 i = 0; i < num_texgens_; ++i) texgen(i, in, colors, out);

  auto pack = [](const u8* c) { return c[0] | (u32{c[1]} << 8) | (u32{c[2]} << 16) | (u32{c[3]} << 24); };
  out.color[0] = num_colors_ >= 1 ? pack(colors[0]) : 0;
  out.color[1] = num_colors_ >= 2 ? pack(colors[1]) : 0;
}

}  // namespace gx
