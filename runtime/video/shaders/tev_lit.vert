// SPDX-License-Identifier: GPL-3.0-or-later
//
// Full GPU vertex shader for lit, normal-mapped, skinned, and multi-texture
// 3D perspective draws (up to 4 texture coordinate generators, 8 GX lights).
// Mirrors runtime/gx/transform.cpp (based on Dolphin's TransformUnit.cpp).
#version 450

layout(location = 0) in vec3 in_pos;
layout(location = 1) in vec3 in_normal;
layout(location = 2) in vec4 in_color0;
layout(location = 3) in vec4 in_color1;
layout(location = 4) in vec4 in_tex01;
layout(location = 5) in vec4 in_tex23;
layout(location = 6) in uvec4 in_mtx0;  // posmtx, texmtx0, texmtx1, texmtx2
layout(location = 7) in uvec4 in_mtx1;  // texmtx3, 0, 0, 0

layout(location = 0) out vec4 v_color0;
layout(location = 1) out vec4 v_color1;
layout(location = 2) out vec3 v_tex[8];

struct GpuLight {
  vec4 color;    // RGBA in 0..255
  vec4 cosatt;   // xyz
  vec4 distatt;  // xyz
  vec4 pos;      // xyz
  vec4 dir;      // xyz
};

// Must match gx::LitVertUniforms (runtime/gx/frame.h).
layout(std140, set = 1, binding = 0) uniform LitVertBlock {
  vec4 proj0;            // p[0..3]
  vec4 proj1;            // p[4], p[5], 1.0 - 1e-7, 0.0
  vec4 vp0;              // wd*(2/ew), x0*(2/ew)-1, -ht*(2/528), 1-y0*(2/528)
  vec4 vp1;              // zrange/16777216, farz/16777216, 0, 0
  uvec4 counts;          // x: num_colors, y: num_texgens (0..4), z: dual_tex, w: active_colors
  uvec4 chan_ctrl;       // x: col0, y: col1, z: alpha0, w: alpha1
  vec4 material[2];      // RGBA in 0..255
  vec4 ambient[2];       // RGBA in 0..255
  uvec4 texgen[4];       // x: XF_TEXGEN, y: XF_POST_TEXGEN
  GpuLight lights[8];
};

// Must match gx::MatrixPalette (runtime/gx/frame.h).
layout(std140, set = 1, binding = 1) uniform MatrixBlock {
  vec4 pos_mtx[68];
  vec4 norm_mtx[36];
  vec4 post_mtx[68];
};

float safe_div(float n, float d) {
  return d == 0.0 ? (n > 0.0 ? 1.0 : 0.0) : (n / d);
}

vec3 safe_norm(vec3 v) {
  float len = length(v);
  return len != 0.0 ? (v / len) : v;
}

float light_scale(uint idx, vec3 view, vec3 nrm, uint ctrl) {
  uint diffuse = bitfieldExtract(ctrl, 7, 2);
  uint atten = bitfieldExtract(ctrl, 9, 2);
  vec3 ldir = lights[idx].pos.xyz - view;
  float attn = 1.0;
  if (atten == 0u || atten == 2u) {
    ldir = safe_norm(ldir);
    if (ldir.x == 0.0 && ldir.y == 0.0 && ldir.z == 0.0) ldir = nrm;
  } else if (atten == 1u) {
    ldir = safe_norm(ldir);
    attn = dot(ldir, nrm) >= 0.0 ? max(0.0, dot(lights[idx].dir.xyz, nrm)) : 0.0;
    vec3 att = vec3(1.0, attn, attn * attn);
    vec3 dist = lights[idx].distatt.xyz;
    if (diffuse != 0u) dist = safe_norm(dist);
    attn = safe_div(max(0.0, dot(att, lights[idx].cosatt.xyz)), dot(att, dist));
  } else {
    float dist2 = dot(ldir, ldir);
    float dist = sqrt(dist2);
    ldir = ldir / dist;
    attn = max(0.0, dot(ldir, lights[idx].dir.xyz));
    float cos_att = dot(vec3(1.0, attn, attn * attn), lights[idx].cosatt.xyz);
    float dist_att = dot(vec3(1.0, dist, dist2), lights[idx].distatt.xyz);
    attn = safe_div(max(0.0, cos_att), dist_att);
  }
  float dif = dot(ldir, nrm);
  if (diffuse == 0u) return attn;
  if (diffuse == 1u) return attn * dif;
  return attn * max(0.0, dif);
}

vec3 modulate3(vec3 mat, vec3 lit) {
  ivec3 m = ivec3(round(mat));
  ivec3 l = clamp(ivec3(lit), ivec3(0), ivec3(255));
  return vec3((m * (l + (l >> 7))) >> 8);
}

float modulate1(float mat, float lit) {
  int m = int(round(mat));
  int l = clamp(int(lit), 0, 255);
  return float((m * (l + (l >> 7))) >> 8);
}

void main() {
  uint pm = in_mtx0.x & 63u;
  vec4 p4 = vec4(in_pos, 1.0);
  vec3 view = vec3(dot(pos_mtx[pm], p4), dot(pos_mtx[pm + 1u], p4), dot(pos_mtx[pm + 2u], p4));

  float cx = proj0.x * view.x + proj0.y * view.z;
  float cy = proj0.z * view.y + proj0.w * view.z;
  float cz = (proj1.x * view.z + proj1.y) * proj1.z;
  float cw = -view.z;
  gl_Position = vec4(cx * vp0.x + cw * vp0.y, cy * vp0.z + cw * vp0.w, cz * vp1.x + cw * vp1.y, cw);

  uint nm = in_mtx0.x & 31u;
  vec3 nrm = safe_norm(vec3(dot(norm_mtx[nm].xyz, in_normal), dot(norm_mtx[nm + 1u].xyz, in_normal),
                            dot(norm_mtx[nm + 2u].xyz, in_normal)));

  vec4 vcol[2];
  vcol[0] = round(in_color0 * 255.0);
  vcol[1] = round(in_color1 * 255.0);

  vec4 out_col[2];
  out_col[0] = vec4(0.0);
  out_col[1] = vec4(0.0);

  uint c_ctrls[2] = uint[2](chan_ctrl.x, chan_ctrl.y);
  uint a_ctrls[2] = uint[2](chan_ctrl.z, chan_ctrl.w);

  for (uint c = 0u; c < counts.w; ++c) {
    uint cc = c_ctrls[c];
    vec3 mat_rgb = bitfieldExtract(cc, 0, 1) != 0u ? vcol[c].rgb : material[c].rgb;
    if (bitfieldExtract(cc, 1, 1) != 0u) {
      vec3 lit = bitfieldExtract(cc, 6, 1) != 0u ? vcol[c].rgb : ambient[c].rgb;
      uint mask = bitfieldExtract(cc, 2, 4) | (bitfieldExtract(cc, 11, 4) << 4);
      while (mask != 0u) {
        uint li = uint(findLSB(mask));
        mask &= mask - 1u;
        lit += lights[li].color.rgb * light_scale(li, view, nrm, cc);
      }
      out_col[c].rgb = modulate3(mat_rgb, lit);
    } else {
      out_col[c].rgb = mat_rgb;
    }

    uint ac = a_ctrls[c];
    float mat_a = bitfieldExtract(ac, 0, 1) != 0u ? vcol[c].a : material[c].a;
    if (bitfieldExtract(ac, 1, 1) != 0u) {
      float lit = bitfieldExtract(ac, 6, 1) != 0u ? vcol[c].a : ambient[c].a;
      uint mask = bitfieldExtract(ac, 2, 4) | (bitfieldExtract(ac, 11, 4) << 4);
      while (mask != 0u) {
        uint li = uint(findLSB(mask));
        mask &= mask - 1u;
        lit += lights[li].color.a * light_scale(li, view, nrm, ac);
      }
      out_col[c].a = modulate1(mat_a, lit);
    } else {
      out_col[c].a = mat_a;
    }
  }

  vec2 vtex[4] = vec2[4](in_tex01.xy, in_tex01.zw, in_tex23.xy, in_tex23.zw);
  uint tm_idx[4] = uint[4](in_mtx0.y & 63u, in_mtx0.z & 63u, in_mtx0.w & 63u, in_mtx1.x & 63u);

  for (uint i = 0u; i < 4u; ++i) {
    if (i >= counts.y) {
      v_tex[i] = vec3(0.0, 0.0, 1.0);
      continue;
    }
    uint tg = texgen[i].x;
    uint type = bitfieldExtract(tg, 4, 3);
    if (type == 0u) {
      uint source = bitfieldExtract(tg, 7, 5);
      vec3 s = vec3(0.0);
      if (source == 0u) {
        s = in_pos;
      } else if (source == 1u) {
        s = in_normal;
      } else if (source >= 5u) {
        uint ti = min(source - 5u, 3u);
        s = vec3(vtex[ti], 1.0);
      }
      if (isnan(s.x)) s.x = 1.0;
      if (isnan(s.y)) s.y = 1.0;
      if (isnan(s.z)) s.z = 1.0;
      if (bitfieldExtract(tg, 2, 1) == 0u) s.z = 1.0;

      vec4 s4 = vec4(s, 1.0);
      uint row = tm_idx[i];
      bool stq = bitfieldExtract(tg, 1, 1) != 0u;
      vec3 d = vec3(dot(pos_mtx[row], s4), dot(pos_mtx[row + 1u], s4), stq ? dot(pos_mtx[row + 2u], s4) : 1.0);
      if (counts.z != 0u) {
        uint post = texgen[i].y;
        if (bitfieldExtract(post, 8, 1) != 0u) d = safe_norm(d);
        uint prow = bitfieldExtract(post, 0, 6);
        vec4 d4 = vec4(d, 1.0);
        d = vec3(dot(post_mtx[prow], d4), dot(post_mtx[prow + 1u], d4), dot(post_mtx[prow + 2u], d4));
      }
      if (d.z == 0.0) d.xy = clamp(d.xy * 0.5, vec2(-1.0), vec2(1.0));
      v_tex[i] = d;
    } else {
      vec4 col = out_col[type & 1u];
      v_tex[i] = vec3(col.r / 255.0, col.g / 255.0, 1.0);
    }
  }
  v_tex[4] = vec3(0.0, 0.0, 1.0);
  v_tex[5] = vec3(0.0, 0.0, 1.0);
  v_tex[6] = vec3(0.0, 0.0, 1.0);
  v_tex[7] = vec3(0.0, 0.0, 1.0);

  v_color0 = counts.x >= 1u ? (out_col[0] / 255.0) : vec4(0.0);
  v_color1 = counts.x >= 2u ? (out_col[1] / 255.0) : vec4(0.0);
}
