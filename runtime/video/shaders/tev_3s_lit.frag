// SPDX-License-Identifier: GPL-3.0-or-later
//
// Bit-exact fast fragment shader for 3-stage lit materials:
//   stage 0: lerp(kA0, tex0, kC0)
//   mode 0 (diffuse + env add):    rgb = clamp(tex1 + rgb0 * ras0, 0, 255), a = lerp(lerp(kA1, 0, ras0.a), tex1.a, tex1.a)
//   mode 1 (diffuse + specular):   rgb = clamp(rgb0 * ras0 + kSpec * ras1, 0, 255), a = lerp(kA1, 0, ras0.a)
//   mode 2 (diffuse * lightmap):   rgb = (rgb0 * ras0) * tex1, a = lerp(kA1, 0, ras0.a)
// Pairs with tev_compact.vert (14 interpolated floats, 2 texture samplers).
#version 450

#ifdef EARLY_Z
layout(early_fragment_tests) in;
#endif

layout(location = 0) in vec4 v_color0;
layout(location = 1) in vec4 v_color1;
layout(location = 2) in vec3 v_tex0;
layout(location = 3) in vec3 v_tex1;

layout(location = 0) out vec4 out_color;

layout(set = 2, binding = 0) uniform sampler2D tex0;
layout(set = 2, binding = 1) uniform sampler2D tex1;

layout(std140, set = 3, binding = 0) uniform Lit3Block {
  ivec4 tex_info[2];  // [i].xy = tcscale[i], [i].zw = texsize[i]
  ivec4 k0_a;         // rgb: kA0 (&255), a: kA1 (&255)
  ivec4 k0_c;         // rgb: kC0_adj = (kC0&255) + ((kC0&255)>>7)
  ivec4 k_spec;       // rgb: kSpec (&255)
  uvec4 params;       // x: mode[1:0] | tc0[2] | tc2[3] | use_uv1[4] | dst_alpha[16:8], y: fog_param3, z: fog_range_base
#ifdef HAS_FOG
  ivec4 fog_color;
  ivec4 fog_i;
  vec4 fog_f;
  vec4 fog_range[3];
#endif
};

#ifdef HAS_FOG
layout(std140, set = 3, binding = 1) uniform HostBlock {
  vec4 host;
};
#endif

void main() {
  uint fl = params.x;
  vec2 st0 = v_tex0.z == 0.0 ? v_tex0.xy : v_tex0.xy / v_tex0.z;
  ivec2 uv0 = ivec2(st0 * vec2(tex_info[0].xy) * 128.0);
  ivec2 uv1 = uv0;
  if ((fl & 16u) != 0u) {
    vec2 st1 = v_tex1.z == 0.0 ? v_tex1.xy : v_tex1.xy / v_tex1.z;
    uv1 = ivec2(st1 * vec2(tex_info[1].xy) * 128.0);
  }

  ivec2 uvt0 = (fl & 4u) != 0u ? uv1 : uv0;
  vec2 coords0 = vec2(uvt0) / (vec2(tex_info[0].zw) * 128.0);
  ivec4 t0 = ivec4(round(texture(tex0, coords0) * 255.0));
  ivec4 ras0 = ivec4(round(v_color0 * 255.0));

  // Stage 0: lerp(kA0, tex0, kC0)
  ivec3 rgb0 = clamp(((k0_a.rgb << 8) + (t0.rgb - k0_a.rgb) * k0_c.rgb + 128) >> 8, 0, 255);
  int a1 = clamp(((k0_a.a << 8) - k0_a.a * (ras0.a + (ras0.a >> 7)) + 128) >> 8, 0, 255);

  ivec3 lit = (rgb0 * (ras0.rgb + (ras0.rgb >> 7)) + 128) >> 8;
  uint mode = fl & 3u;
  ivec3 rgb;
  int a;
  if (mode == 1u) {
    ivec4 ras1 = ivec4(round(v_color1 * 255.0));
    ivec3 spec = (k_spec.rgb * (ras1.rgb + (ras1.rgb >> 7)) + 128) >> 8;
    rgb = clamp(lit + spec, 0, 255);
    a = a1;
  } else {
    ivec2 uvt1 = (fl & 8u) != 0u ? uv1 : uv0;
    vec2 coords1 = vec2(uvt1) / (vec2(tex_info[1].zw) * 128.0);
    ivec4 t1 = ivec4(round(texture(tex1, coords1) * 255.0));
    if (mode == 0u) {
      rgb = clamp(t1.rgb + lit, 0, 255);
      a = clamp(((a1 << 8) + (t1.a - a1) * (t1.a + (t1.a >> 7)) + 128) >> 8, 0, 255);
    } else {
      rgb = (lit * (t1.rgb + (t1.rgb >> 7)) + 128) >> 8;
      a = a1;
    }
  }
  a &= 255;
  if (a == 1) a = 0;

#ifdef HAS_FOG
  uint fog_param3 = params.y;
  uint fog_fn = bitfieldExtract(fog_param3, 21, 3);
  int zcoord = clamp(int(gl_FragCoord.z * 16777216.0), 0, 0xFFFFFF);
  float ze;
  if (bitfieldExtract(fog_param3, 20, 1) == 0u) {
    ze = (fog_f.x * 16777216.0) / float(fog_i.y - (zcoord >> fog_i.w));
  } else {
    ze = fog_f.x * float(zcoord) / 16777216.0;
  }
  if (bitfieldExtract(params.z, 10, 1) != 0u) {
    float offset = (2.0 * ((gl_FragCoord.x / host.x - host.y) / fog_f.w)) - 1.0 - fog_f.z;
    float findex = clamp(9.0 - abs(offset) * 9.0, 0.0, 9.0);
    uint lo = uint(findex), hi = lo + 1u;
    float k = mix(fog_range[lo >> 2u][lo & 3u], fog_range[hi >> 2u][hi & 3u], fract(findex));
    ze *= sqrt(offset * offset + k * k) / k;
  }
  float fog = clamp(ze - fog_f.y, 0.0, 1.0);
  switch (fog_fn) {
    case 4u: fog = 1.0 - exp2(-8.0 * fog); break;
    case 5u: fog = 1.0 - exp2(-8.0 * fog * fog); break;
    case 6u: fog = exp2(-8.0 * (1.0 - fog)); break;
    case 7u: fog = 1.0 - fog; fog = exp2(-8.0 * fog * fog); break;
    default: break;
  }
  int ifog = int(round(fog * 256.0));
  rgb = (rgb * (256 - ifog) + fog_color.rgb * ifog) >> 8;
#endif

  out_color.rgb = vec3(rgb) / 255.0;
  uint dst_alpha = bitfieldExtract(fl, 8, 9);
  out_color.a = dst_alpha != 0u ? float(dst_alpha & 255u) / 255.0 : float(a) / 255.0;
}
