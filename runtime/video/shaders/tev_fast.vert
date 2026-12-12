// SPDX-License-Identifier: GPL-3.0-or-later
//
// Fast GPU vertex shader for unlit single-matrix 3D perspective draws with
// 0 or 1 regular texture coordinate generator (the dominant workload in GP 2).
#version 450

layout(location = 0) in vec3 in_pos;
layout(location = 1) in vec4 in_color0;
layout(location = 2) in vec2 in_tex0;

layout(location = 0) out vec4 v_color0;
layout(location = 1) out vec4 v_color1;
layout(location = 2) out vec3 v_tex[8];

// Must match gx::FastVertUniforms (runtime/gx/frame.h).
layout(std140, set = 1, binding = 0) uniform FastVertBlock {
  vec4 mvp[4];       // combined model-view -> perspective projection -> host NDC
  vec4 tex_mtx[3];   // texgen matrix (pre-multiplied with post_mtx unless post_normalize)
  vec4 post_mtx[3];  // dual-tex post matrix (used when dual_norm != 0)
  vec4 mat_color;    // material 0 RGBA in 0..1
  vec4 color_mask;   // 1.0 where vertex colour supplies channel, 0.0 for material
  uvec4 flags;       // x: has_texgen, y: src_pos (bit0) | abc1 (bit1) | dual_norm (bit2), z: has_col0, w: 0
};

void main() {
  vec4 pos = vec4(in_pos, 1.0);
  gl_Position = vec4(dot(mvp[0], pos), dot(mvp[1], pos), dot(mvp[2], pos), dot(mvp[3], pos));

  v_color0 = flags.z != 0u ? mix(mat_color, in_color0, color_mask) : vec4(0.0);
  v_color1 = vec4(0.0);

  vec3 tc0 = vec3(0.0, 0.0, 1.0);
  if (flags.x != 0u) {
    vec3 src;
    if ((flags.y & 1u) != 0u) {
      src = vec3(in_pos.x, in_pos.y, (flags.y & 2u) != 0u ? in_pos.z : 1.0);
    } else {
      src = vec3(in_tex0.x, in_tex0.y, 1.0);
    }
    if (isnan(src.x)) src.x = 1.0;
    if (isnan(src.y)) src.y = 1.0;
    if (isnan(src.z)) src.z = 1.0;
    vec4 s4 = vec4(src, 1.0);
    vec3 t = vec3(dot(tex_mtx[0], s4), dot(tex_mtx[1], s4), dot(tex_mtx[2], s4));
    if ((flags.y & 4u) != 0u) {
      float len = length(t);
      if (len != 0.0) t /= len;
      vec4 t4 = vec4(t, 1.0);
      t = vec3(dot(post_mtx[0], t4), dot(post_mtx[1], t4), dot(post_mtx[2], t4));
    }
    if (t.z == 0.0) {
      t.xy = clamp(t.xy * 0.5, vec2(-1.0), vec2(1.0));
    }
    tc0 = t;
  }

  v_tex[0] = tc0;
  v_tex[1] = vec3(0.0, 0.0, 1.0);
  v_tex[2] = vec3(0.0, 0.0, 1.0);
  v_tex[3] = vec3(0.0, 0.0, 1.0);
  v_tex[4] = vec3(0.0, 0.0, 1.0);
  v_tex[5] = vec3(0.0, 0.0, 1.0);
  v_tex[6] = vec3(0.0, 0.0, 1.0);
  v_tex[7] = vec3(0.0, 0.0, 1.0);
}
