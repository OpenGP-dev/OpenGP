// SPDX-License-Identifier: GPL-3.0-or-later
//
// Bit-exact unrolled fast TEV fragment shader for 1, 2 or 3 stages (STAGES=1..3)
// with no indirect texturing, no compare mode, identity swap tables, bias=0,
// op=0, scale=0, dest=PREV, and no logic ops. All constant operands (C0..C2,
// konst, 0/128/255, and initial PREV in stage 0) are pre-resolved on the CPU so
// every stage runs purely in registers with no thread-local array spills.
#version 450

#ifndef STAGES
#define STAGES 1
#endif

#ifdef EARLY_Z
layout(early_fragment_tests) in;
#endif

layout(location = 0) in vec4 v_color0;
#if STAGES == 1
layout(location = 1) in vec3 v_tex0;
#else
layout(location = 1) in vec4 v_color1;
layout(location = 2) in vec3 v_tex0;
layout(location = 3) in vec3 v_tex1;
#endif

layout(location = 0) out vec4 out_color;

layout(set = 2, binding = 0) uniform sampler2D tex0;
#if STAGES > 1
layout(set = 2, binding = 1) uniform sampler2D tex1;
#endif

layout(std140, set = 3, binding = 0) uniform FastBlock {
  ivec4 init_prev;
  ivec4 tex_info[2];       // [i].xy = tcscale[i], [i].zw = texsize[i]
  ivec4 st_k[STAGES * 4];  // per stage: kA, kB, kC, kD (.rgb = color const, .a = alpha const)
  uvec4 st_cfg[STAGES];    // x: combiner sels/modes/clamp, y: tex_en/map/tc/ras_sel
  uvec4 misc_fast;         // x: flags, y: alpha_test, z: fog_param3, w: fog_range_base
  ivec4 alpha_ref;         // x: ref0, y: ref1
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

ivec3 pick_rgb_masked(uint sel, ivec3 k, ivec4 prev, ivec4 tex, ivec4 ras) {
  switch (sel) {
    case 0u: return k;
    case 1u: return prev.rgb & ivec3(255);
    case 2u: return tex.rgb;
    case 3u: return ras.rgb;
    case 4u: return prev.aaa & ivec3(255);
    case 5u: return tex.aaa;
    default: return ras.aaa;
  }
}

ivec3 pick_rgb_full(uint sel, ivec3 k, ivec4 prev, ivec4 tex, ivec4 ras) {
  switch (sel) {
    case 0u: return k;
    case 1u: return prev.rgb;
    case 2u: return tex.rgb;
    case 3u: return ras.rgb;
    case 4u: return prev.aaa;
    case 5u: return tex.aaa;
    default: return ras.aaa;
  }
}

int pick_a_masked(uint sel, int k, ivec4 prev, ivec4 tex, ivec4 ras) {
  switch (sel) {
    case 0u: return k;
    case 1u: return prev.a & 255;
    case 2u: return tex.a;
    default: return ras.a;
  }
}

int pick_a_full(uint sel, int k, ivec4 prev, ivec4 tex, ivec4 ras) {
  switch (sel) {
    case 0u: return k;
    case 1u: return prev.a;
    case 2u: return tex.a;
    default: return ras.a;
  }
}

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

void eval_stage(ivec4 kA, ivec4 kB, ivec4 kC, ivec4 kD, uvec4 cfg, ivec2 uv0,
#if STAGES > 1
                ivec2 uv1,
#endif
                ivec4 ras0,
#if STAGES > 1
                ivec4 ras1,
#endif
                inout ivec4 prev) {
  ivec4 tex = ivec4(0);
  if ((cfg.y & 1u) != 0u) {
#if STAGES == 1
    vec2 coords = vec2(uv0) / (vec2(tex_info[0].zw) * 128.0);
    tex = ivec4(round(texture(tex0, coords) * 255.0));
#else
    ivec2 uv = (cfg.y & 4u) != 0u ? uv1 : uv0;
    if ((cfg.y & 2u) == 0u) {
      vec2 coords = vec2(uv) / (vec2(tex_info[0].zw) * 128.0);
      tex = ivec4(round(texture(tex0, coords) * 255.0));
    } else {
      vec2 coords = vec2(uv) / (vec2(tex_info[1].zw) * 128.0);
      tex = ivec4(round(texture(tex1, coords) * 255.0));
    }
#endif
  }

#if STAGES == 1
  ivec4 ras = ras0;
#else
  ivec4 ras = (cfg.y & 16u) != 0u ? ras1 : ras0;
#endif

  uint cx = cfg.x;
  uint c_fast = bitfieldExtract(cx, 26, 2);
  ivec3 col;
  if (c_fast == 1u) {
    col = pick_rgb_full(bitfieldExtract(cx, 9, 3), kD.rgb, prev, tex, ras);
  } else {
    ivec3 cA = pick_rgb_masked(bitfieldExtract(cx, 0, 3), kA.rgb, prev, tex, ras);
    ivec3 cB = pick_rgb_masked(bitfieldExtract(cx, 3, 3), kB.rgb, prev, tex, ras);
    ivec3 cC = pick_rgb_masked(bitfieldExtract(cx, 6, 3), kC.rgb, prev, tex, ras);
    ivec3 cD = pick_rgb_full(bitfieldExtract(cx, 9, 3), kD.rgb, prev, tex, ras);
    col = cD + (((cA << 8) + (cB - cA) * (cC + (cC >> 7)) + 128) >> 8);
  }
  col = (cx & (1u << 12)) != 0u ? clamp(col, 0, 255) : clamp(col, -1024, 1023);

  uint a_fast = bitfieldExtract(cx, 28, 2);
  int alp;
  if (a_fast == 1u) {
    alp = pick_a_full(bitfieldExtract(cx, 22, 3), kD.a, prev, tex, ras);
  } else {
    int aA = pick_a_masked(bitfieldExtract(cx, 13, 3), kA.a, prev, tex, ras);
    int aB = pick_a_masked(bitfieldExtract(cx, 16, 3), kB.a, prev, tex, ras);
    int aC = pick_a_masked(bitfieldExtract(cx, 19, 3), kC.a, prev, tex, ras);
    int aD = pick_a_full(bitfieldExtract(cx, 22, 3), kD.a, prev, tex, ras);
    alp = aD + (((aA << 8) + (aB - aA) * (aC + (aC >> 7)) + 128) >> 8);
  }
  alp = (cx & (1u << 25)) != 0u ? clamp(alp, 0, 255) : clamp(alp, -1024, 1023);

  prev = ivec4(col, alp);
}

void main() {
  uint fl = misc_fast.x;
  ivec2 uv0 = ivec2(0);
  if ((fl & 1u) != 0u) {
    vec2 st0 = v_tex0.z == 0.0 ? v_tex0.xy : v_tex0.xy / v_tex0.z;
    uv0 = ivec2(st0 * vec2(tex_info[0].xy) * 128.0);
  }
#if STAGES > 1
  ivec2 uv1 = ivec2(0);
  if ((fl & 2u) != 0u) {
    vec2 st1 = v_tex1.z == 0.0 ? v_tex1.xy : v_tex1.xy / v_tex1.z;
    uv1 = ivec2(st1 * vec2(tex_info[1].xy) * 128.0);
  }
#endif

  ivec4 ras0 = (fl & 4u) != 0u ? ivec4(round(v_color0 * 255.0)) : ivec4(0);
#if STAGES > 1
  ivec4 ras1 = (fl & 8u) != 0u ? ivec4(round(v_color1 * 255.0)) : ivec4(0);
#endif

  ivec4 prev = init_prev;
#if STAGES == 1
  eval_stage(st_k[0], st_k[1], st_k[2], st_k[3], st_cfg[0], uv0, ras0, prev);
#else
  eval_stage(st_k[0], st_k[1], st_k[2], st_k[3], st_cfg[0], uv0, uv1, ras0, ras1, prev);
  eval_stage(st_k[4], st_k[5], st_k[6], st_k[7], st_cfg[1], uv0, uv1, ras0, ras1, prev);
#if STAGES >= 3
  eval_stage(st_k[8], st_k[9], st_k[10], st_k[11], st_cfg[2], uv0, uv1, ras0, ras1, prev);
#endif
#endif

  ivec4 result = prev & ivec4(255);

#ifdef ALPHA_TEST
  uint at = misc_fast.y;
  bool c0 = alpha_compare(result.a, alpha_ref.x, bitfieldExtract(at, 16, 3));
  bool c1 = alpha_compare(result.a, alpha_ref.y, bitfieldExtract(at, 19, 3));
  bool pass;
  switch (bitfieldExtract(at, 22, 2)) {
    case 0u: pass = c0 && c1; break;
    case 1u: pass = c0 || c1; break;
    case 2u: pass = c0 != c1; break;
    default: pass = c0 == c1; break;
  }
  if (!pass) discard;
#endif

  if (result.a == 1) result.a = 0;

#ifdef HAS_FOG
  uint fog_param3 = misc_fast.z;
  uint fog_fn = bitfieldExtract(fog_param3, 21, 3);
  int zcoord = clamp(int(gl_FragCoord.z * 16777216.0), 0, 0xFFFFFF);
  float ze;
  if (bitfieldExtract(fog_param3, 20, 1) == 0u) {
    ze = (fog_f.x * 16777216.0) / float(fog_i.y - (zcoord >> fog_i.w));
  } else {
    ze = fog_f.x * float(zcoord) / 16777216.0;
  }
  if (bitfieldExtract(misc_fast.w, 10, 1) != 0u) {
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
  result.rgb = (result.rgb * (256 - ifog) + fog_color.rgb * ifog) >> 8;
#endif

  out_color.rgb = vec3(result.rgb) / 255.0;
  uint dst_alpha = fl >> 8u;
  out_color.a = dst_alpha != 0u ? float(dst_alpha & 255u) / 255.0 : float(result.a) / 255.0;
}
