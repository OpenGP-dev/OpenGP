// SPDX-License-Identifier: GPL-3.0-or-later
//
// Compact pass-through vertex shader for TEV fast paths: passes only the
// attributes the fast fragment shader reads (color0 + tex0 with TEX1_ONLY, or
// color0 + color1 + tex0 + tex1 otherwise). Reads the exact prefix shared by
// both gx::Vertex (120 B) and the compact vertex upload buffer (48 B).
#version 450

layout(location = 0) in vec4 in_pos;
layout(location = 1) in vec4 in_color0;
#ifdef TEX1_ONLY
layout(location = 2) in vec3 in_tex0;

layout(location = 0) out vec4 v_color0;
layout(location = 1) out vec3 v_tex0;

void main() {
  gl_Position = in_pos;
  v_color0 = in_color0;
  v_tex0 = in_tex0;
}
#else
layout(location = 2) in vec4 in_color1;
layout(location = 3) in vec3 in_tex0;
layout(location = 4) in vec3 in_tex1;

layout(location = 0) out vec4 v_color0;
layout(location = 1) out vec4 v_color1;
layout(location = 2) out vec3 v_tex0;
layout(location = 3) out vec3 v_tex1;

void main() {
  gl_Position = in_pos;
  v_color0 = in_color0;
  v_color1 = in_color1;
  v_tex0 = in_tex0;
  v_tex1 = in_tex1;
}
#endif
