// SPDX-License-Identifier: GPL-3.0-or-later
//
// Reads EFB depth (float 0..1) and packs the 24-bit integer depth directly into
// RGBA8 bytes (little-endian u32), avoiding a CPU float-to-u32 conversion pass.
#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 2, binding = 0) uniform sampler2D source;

void main() {
  uint z = uint(clamp(texture(source, v_uv).r * 16777216.0, 0.0, 16777215.0));
  out_color = vec4(float(z & 255u), float((z >> 8u) & 255u), float((z >> 16u) & 255u), 0.0) / 255.0;
}
