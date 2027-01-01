// SPDX-License-Identifier: GPL-3.0-or-later
//
// Bit-exact fast fragment shader for 1-stage TEV modulation (tex0 * ras0 or
// ras0 * tex0, identity swap, no indirect texturing, no logic op). Pairs with
// tev_compact.vert -DTEX1_ONLY (7 interpolated floats, 1 texture sampler).
#version 450

#ifdef EARLY_Z
layout(early_fragment_tests) in;
#endif

layout(location = 0) in vec4 v_color0;
layout(location = 1) in vec3 v_tex0;

layout(location = 0) out vec4 out_color;

layout(set = 2, binding = 0) uniform sampler2D tex0;

layout(std140, set = 3, binding = 0) uniform Mod1Block {
  ivec4 tex_info;  // xy: tcscale[0], zw: texsize[0]
  uvec4 params;    // x: flags, y: alpha const (s32), z: alpha test, w: alpha ref0 | (ref1 << 8)
#ifdef HAS_FOG
  ivec4 fog_color;
  ivec4 fog_i;
  vec4 fog_f;
  vec4 fog_range[3];
  uvec4 fog_misc;  // x: fog_param3 (misc.z), y: fog_range_base (misc.w)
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

void main() {
  vec2 st = v_tex0.z == 0.0 ? v_tex0.xy : v_tex0.xy / v_tex0.z;
  ivec2 uv = ivec2(st * vec2(tex_info.xy) * 128.0);
  vec2 coords = vec2(uv) / (vec2(tex_info.zw) * 128.0);
  ivec4 tex = ivec4(round(texture(tex0, coords) * 255.0));
  ivec4 ras = ivec4(round(v_color0 * 255.0));

  uint fl = params.x;
  ivec3 cB = (fl & 1u) != 0u ? tex.rgb : ras.rgb;
  ivec3 cC = (fl & 1u) != 0u ? ras.rgb : tex.rgb;
  ivec3 rgb = (cB * (cC + (cC >> 7)) + 128) >> 8;

  int a;
  uint amode = bitfieldExtract(fl, 1, 3);
  int ak = int(params.y);
  if (amode == 0u) {
    a = ak;
  } else if (amode == 1u) {
    a = ras.a;
  } else if (amode == 2u) {
    a = tex.a;
  } else if (amode == 3u) {
    a = (ak * (tex.a + (tex.a >> 7)) + 128) >> 8;
  } else if (amode == 4u) {
    a = (ras.a * (tex.a + (tex.a >> 7)) + 128) >> 8;
  } else {
    a = (tex.a * (ras.a + (ras.a >> 7)) + 128) >> 8;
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
  uint dst_alpha = fl >> 8u;
  out_color.a = dst_alpha != 0u ? float(dst_alpha & 255u) / 255.0 : float(a) / 255.0;
}
