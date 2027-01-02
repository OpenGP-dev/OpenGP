// SPDX-License-Identifier: GPL-3.0-or-later
//
// Copies a texture (presenting and capturing the XFB), with optional picture
// adjustments (brightness, contrast, color vibrance).
#version 450

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_color;

layout(set = 2, binding = 0) uniform sampler2D source;

layout(std140, set = 3, binding = 0) uniform PictureUniforms {
  vec4 adjust;  // x: brightness, y: contrast, z: vibrance, w: 0 if neutral else 1
};

void main() {
  vec3 c = texture(source, v_uv).rgb;
  if (adjust.w != 0.0) {
    c *= adjust.x;
    c = (c - 0.5) * adjust.y + 0.5;
    float luma = dot(c, vec3(0.2126, 0.7152, 0.0722));
    if (adjust.z <= 1.0) {
      c = mix(vec3(luma), c, adjust.z);
    } else {
      float max_c = max(c.r, max(c.g, c.b));
      float min_c = min(c.r, min(c.g, c.b));
      float sat = clamp(max_c - min_c, 0.0, 1.0);
      float boost = (adjust.z - 1.0) * (1.0 - sat);
      c = mix(vec3(luma), c, 1.0 + boost);
    }
    c = clamp(c, 0.0, 1.0);
  }
  out_color = vec4(c, 1.0);
}
