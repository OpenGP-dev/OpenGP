// SPDX-License-Identifier: GPL-3.0-or-later
//
// Bit-exact fast fragment shader for 2-stage dual-texture modulation:
//   stage 0: texA * ras0 (with configurable alpha)
//   stage 1: prev * texB (pass-through or modulated alpha)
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

layout(std140, set = 3, binding = 0) uniform Mod2Block {
  ivec4 tex_info[2];  // [i].xy = tcscale[i], [i].zw = texsize[i]
  uvec4 params;       // x: flags, y: alpha const (s32), z: alpha test, w: ref0 | (ref1 << 8)
#ifdef HAS_FOG
  ivec4 fog_color;
  ivec4 fog_i;
  vec4 fog_f;
  vec4 fog_range[3];
  uvec4 fog_misc;     // x: fog_param3, y: fog_range_base
#endif
};

#ifdef HAS_FOG
layout(std140, set = 3, binding = 1) uniform HostBlock {
  vec4 host;
};
#endif

#ifdef ALPHA_TEST
bool alpha_compare(int a, int b, uint mode) {
  switch (mode) {
    case 0u: return false;
    case 1u: return a < b;
    case 2u: return a == b;
    case 3u: return a <= b;
    case 4u: return a > b;
    case 5u: return a != b;
    case 6u: return a >= b;
    default: return true;
  }
}
#endif

ivec4 sample_map(uint map, ivec2 uv) {
  if (map == 0u) {
    vec2 coords = vec2(uv) / (vec2(tex_info[0].zw) * 128.0);
    return ivec4(round(texture(tex0, coords) * 255.0));
  }
  vec2 coords = vec2(uv) / (vec2(tex_info[1].zw) * 128.0);
  return ivec4(round(texture(tex1, coords) * 255.0));
}

void main() {
  uint fl = params.x;
  vec2 st0 = v_tex0.z == 0.0 ? v_tex0.xy : v_tex0.xy / v_tex0.z;
  ivec2 uv0 = ivec2(st0 * vec2(tex_info[0].xy) * 128.0);
  ivec2 uv1 = uv0;
  if ((fl & (1u << 24)) != 0u) {
    vec2 st1 = v_tex1.z == 0.0 ? v_tex1.xy : v_tex1.xy / v_tex1.z;
    uv1 = ivec2(st1 * vec2(tex_info[1].xy) * 128.0);
  }

  ivec4 tA = sample_map(bitfieldExtract(fl, 17, 1), (fl & (1u << 18)) != 0u ? uv1 : uv0);
  ivec4 tB = sample_map(bitfieldExtract(fl, 19, 1), (fl & (1u << 20)) != 0u ? uv1 : uv0);
  ivec4 ras = ivec4(round(v_color0 * 255.0));

  // Stage 0 RGB
  ivec3 cB0 = (fl & 1u) != 0u ? tA.rgb : ras.rgb;
  ivec3 cC0 = (fl & 1u) != 0u ? ras.rgb : tA.rgb;
  ivec3 rgb = (cB0 * (cC0 + (cC0 >> 7)) + 128) >> 8;

  // Stage 0 Alpha
  int a;
  uint amode = bitfieldExtract(fl, 1, 3);
  int ak = int(params.y);
  if (amode == 0u) a = ak;
  else if (amode == 1u) a = ras.a;
  else if (amode == 2u) a = tA.a;
  else if (amode == 3u) a = (ak * (tA.a + (tA.a >> 7)) + 128) >> 8;
  else if (amode == 4u) a = (ras.a * (tA.a + (tA.a >> 7)) + 128) >> 8;
  else a = (tA.a * (ras.a + (ras.a >> 7)) + 128) >> 8;

  // Stage 1 RGB
  ivec3 cB1 = (fl & (1u << 4)) != 0u ? tB.rgb : rgb;
  ivec3 cC1 = (fl & (1u << 4)) != 0u ? rgb : tB.rgb;
  rgb = (cB1 * (cC1 + (cC1 >> 7)) + 128) >> 8;

  // Stage 1 Alpha
  uint a1mode = bitfieldExtract(fl, 5, 2);
  if (a1mode == 1u) {
    a = ((a & 255) * (tB.a + (tB.a >> 7)) + 128) >> 8;
  } else if (a1mode == 2u) {
    int pa = a & 255;
    a = (tB.a * (pa + (pa >> 7)) + 128) >> 8;
  }
  a &= 255;

#ifdef ALPHA_TEST
  uint at = params.z;
  int ref0 = int(params.w & 255u);
  int ref1 = int((params.w >> 8u) & 255u);
  bool c0 = alpha_compare(a, ref0, bitfieldExtract(at, 16, 3));
  bool c1 = alpha_compare(a, ref1, bitfieldExtract(at, 19, 3));
  bool pass;
  switch (bitfieldExtract(at, 22, 2)) {
    case 0u: pass = c0 && c1; break;
    case 1u: pass = c0 || c1; break;
    case 2u: pass = c0 != c1; break;
    default: pass = c0 == c1; break;
  }
  if (!pass) discard;
#endif

  if (a == 1) a = 0;

#ifdef HAS_FOG
  uint fog_param3 = fog_misc.x;
  uint fog_fn = bitfieldExtract(fog_param3, 21, 3);
  int zcoord = clamp(int(gl_FragCoord.z * 16777216.0), 0, 0xFFFFFF);
  float ze;
  if (bitfieldExtract(fog_param3, 20, 1) == 0u) {
    ze = (fog_f.x * 16777216.0) / float(fog_i.y - (zcoord >> fog_i.w));
  } else {
    ze = fog_f.x * float(zcoord) / 16777216.0;
  }
  if (bitfieldExtract(fog_misc.y, 10, 1) != 0u) {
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
