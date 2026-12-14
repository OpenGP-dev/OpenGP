// SPDX-License-Identifier: GPL-3.0-or-later
//
// Packs the EFB depth buffer (0..1) into 24-bit little-endian RGB8 bytes so
// the CPU can memcpy the readback straight into u32 pixels without converting
// 337,920 floats per frame on the CPU.
#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 2, binding = 0) uniform sampler2D source;

void main() {
  float d = texture(source, v_uv).r;
  uint z = uint(clamp(d * 16777216.0, 0.0, 16777215.0));
  out_color = vec4(float(z & 0xFFu), float((z >> 8u) & 0xFFu), float((z >> 16u) & 0xFFu), 0.0) * (1.0 / 255.0);
}
