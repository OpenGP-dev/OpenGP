// SPDX-License-Identifier: GPL-3.0-or-later
//
// Gekko floating-point behaviour: bit-exact single<->double conversion, NaN
// propagation order, the 25-bit rounding of frC in single-precision
// multiplies, single-rounding FMA, and the fres/frsqrte estimate tables.
//
// Ported from the Dolphin emulator (Source/Core/Core/PowerPC/Interpreter/
// Interpreter_FPUtils.h and Source/Core/Common/FloatUtils.cpp),
// Copyright Dolphin Emulator Project, GPL-2.0-or-later. Dolphin derives this
// behaviour from hardware tests.
//
// Differences from Dolphin: FPSCR exception/status flags (FX, VX*, ZX, FI, FR,
// FPRF) are not tracked yet, so arithmetic never raises FP exceptions.
#pragma once

#include <bit>
#include <cmath>
#include <limits>

#include "ppc/context.h"

#ifndef PPC_ALWAYS_INLINE
#if defined(__GNUC__) || defined(__clang__)
#define PPC_ALWAYS_INLINE __attribute__((always_inline)) inline
#elif defined(_MSC_VER)
#define PPC_ALWAYS_INLINE __forceinline
#else
#define PPC_ALWAYS_INLINE inline
#endif
#endif

#ifndef PPC_NOINLINE
#if defined(__GNUC__) || defined(__clang__)
#define PPC_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
#define PPC_NOINLINE __declspec(noinline)
#else
#define PPC_NOINLINE
#endif
#endif

#ifndef PPC_COLD
#if defined(__GNUC__) || defined(__clang__)
#define PPC_COLD __attribute__((noinline, cold))
#else
#define PPC_COLD PPC_NOINLINE
#endif
#endif

#ifndef PPC_CONST
#if defined(__GNUC__) || defined(__clang__)
#define PPC_CONST __attribute__((const))
#else
#define PPC_CONST
#endif
#endif

#ifndef PPC_PURE
#if defined(__GNUC__) || defined(__clang__)
#define PPC_PURE __attribute__((pure))
#else
#define PPC_PURE
#endif
#endif

namespace ppc::fp {

inline constexpr u64 DOUBLE_SIGN = 0x8000000000000000ULL;
inline constexpr u64 DOUBLE_EXP = 0x7FF0000000000000ULL;
inline constexpr u64 DOUBLE_FRAC = 0x000FFFFFFFFFFFFFULL;
inline constexpr u64 DOUBLE_QBIT = 0x0008000000000000ULL;
inline constexpr u32 FLOAT_EXP = 0x7F800000;
inline constexpr u32 FLOAT_FRAC = 0x007FFFFF;

// FPSCR bits (LSB numbering).
inline constexpr u32 FPSCR_FX = 1u << 31;
inline constexpr u32 FPSCR_FEX = 1u << 30;
inline constexpr u32 FPSCR_VX = 1u << 29;
inline constexpr u32 FPSCR_OX = 1u << 28;
inline constexpr u32 FPSCR_UX = 1u << 27;
inline constexpr u32 FPSCR_ZX = 1u << 26;
inline constexpr u32 FPSCR_XX = 1u << 25;
inline constexpr u32 FPSCR_VX_ANY = (0x3Fu << 19) | (0x7u << 8);  // VXSNAN..VXVC, VXSOFT..VXCVI
inline constexpr u32 FPSCR_ANY_X = FPSCR_OX | FPSCR_UX | FPSCR_ZX | FPSCR_XX | FPSCR_VX_ANY;
inline constexpr u32 FPSCR_ANY_E = 0xF8;  // VE OE UE ZE XE
inline constexpr u32 FPSCR_NI = 1u << 2;
inline constexpr u32 FPSCR_RN = 3u;
inline constexpr u32 FPSCR_FPCC = 0xFu << 12;

inline constexpr double PPC_NAN = std::numeric_limits<double>::quiet_NaN();

inline bool is_snan(double d) {
  const u64 i = std::bit_cast<u64>(d);
  return (i & DOUBLE_EXP) == DOUBLE_EXP && (i & DOUBLE_FRAC) != 0 && (i & DOUBLE_QBIT) == 0;
}

PPC_ALWAYS_INLINE double make_quiet(double d) { return std::bit_cast<double>(std::bit_cast<u64>(d) | DOUBLE_QBIT); }

PPC_ALWAYS_INLINE double flush_to_zero(double d) {
  const u64 i = std::bit_cast<u64>(d);
  if (((i & ~DOUBLE_SIGN) - 1ULL) < DOUBLE_FRAC) [[unlikely]]
    return std::bit_cast<double>(i & DOUBLE_SIGN);
  return d;
}

PPC_ALWAYS_INLINE float flush_to_zero(float f) {
  const u32 i = std::bit_cast<u32>(f);
  if ((i & FLOAT_EXP) == 0) return std::bit_cast<float>(i & 0x80000000u);
  return f;
}

// Recomputes the FEX and VX summary bits after a direct FPSCR write.
inline u32 update_summary(u32 fpscr) {
  fpscr &= ~(FPSCR_FEX | FPSCR_VX);
  if (fpscr & FPSCR_VX_ANY) fpscr |= FPSCR_VX;
  if ((fpscr >> 22) & (fpscr & FPSCR_ANY_E)) fpscr |= FPSCR_FEX;
  return fpscr;
}

// A float the compiler must treat as an unknown float, so that a rounding to
// single precision is never folded away when the result is widened back to
// double: GCC 12 at -O3 dropped the double -> float -> double round trip of
// paired-single results in recompiled code (unrounded results, no overflow to
// infinity, NaN payloads not truncated).
PPC_ALWAYS_INLINE float keep_single(float x) {
#if (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
  __asm__("" : "+x"(x));
#elif (defined(__GNUC__) || defined(__clang__)) && defined(__aarch64__)
  __asm__("" : "+w"(x));
#endif
  return x;
}

// Cold helpers for rare FP paths (fp.cpp), kept out-of-line so hot paired-single
// and scalar FP ops stay compact and inline cleanly without code bloat. Marked
// `const` + `noexcept` so the compiler knows they never touch guest Context or
// memory, allowing guest registers and FPSCR to stay in host registers across
// arithmetic instructions.
PPC_COLD PPC_CONST double force_25bit_subnormal(u64 integral) noexcept;
PPC_COLD PPC_CONST double ni_nan2(double a, double b) noexcept;
PPC_COLD PPC_CONST double ni_nan3(double a, double b, double c) noexcept;
PPC_COLD PPC_CONST double ni_madd_tiebreak(double a, double c_round, double b_sign, double result) noexcept;

// Rounds to single precision as the Gekko does, honouring FPSCR[NI], when the
// bit representation of `value` is already in a GPR.
PPC_ALWAYS_INLINE float force_single_bits(u32 fpscr, double value, u64 bits) {
  if (fpscr & FPSCR_NI) {
    // If the value before rounding is a subnormal single it is flushed to zero,
    // even if rounding would have made it normal. Double zeros and double
    // subnormals already convert to signed zero in single precision; values
    // with exp >= 897 (|value| >= 2^-126) always round to a normal/inf/NaN
    // single and can never produce a single subnormal.
    const u32 exp = static_cast<u32>((bits >> 52) & 0x7ffu);
    if (exp - 1u < 896u) [[unlikely]]
      return std::bit_cast<float>(static_cast<u32>((bits >> 32) & 0x80000000u));
  }
  return keep_single(static_cast<float>(value));
}

// Rounds to single precision as the Gekko does, honouring FPSCR[NI].
PPC_ALWAYS_INLINE float force_single(u32 fpscr, double value) {
  if (fpscr & FPSCR_NI) {
    const u64 bits = std::bit_cast<u64>(value);
    const u32 exp = static_cast<u32>((bits >> 52) & 0x7ffu);
    if (exp - 1u < 896u) [[unlikely]]
      return std::bit_cast<float>(static_cast<u32>((bits >> 32) & 0x80000000u));
  }
  return keep_single(static_cast<float>(value));
}

PPC_ALWAYS_INLINE double force_double(u32 fpscr, double d) {
  if (fpscr & FPSCR_NI) d = flush_to_zero(d);
  return d;
}

// Single-precision multiplies round frC to a 25-bit mantissa first.
PPC_ALWAYS_INLINE double force_25bit(double d) {
  const u64 integral = std::bit_cast<u64>(d);
  // Single-precision values (bits 27..0 == 0 and non-zero exponent, or +/-0)
  // are already exact to 25 bits: return `d` directly from its FP register so
  // the multiply/FMA does not wait on an integer-to-FP round-trip.
  if ((integral & 0x0FFFFFFFULL) == 0) [[likely]] {
    if ((integral & DOUBLE_EXP) != 0) [[likely]] return d;
    if ((integral & ~DOUBLE_SIGN) == 0) [[likely]] return d;
    return force_25bit_subnormal(integral);
  }
  if (((integral & ~DOUBLE_SIGN) - 1ULL) < DOUBLE_FRAC) [[unlikely]]
    return force_25bit_subnormal(integral);
  return std::bit_cast<double>((integral + 0x8000000ULL) & 0xFFFFFFFFF0000000ULL);
}

// Arithmetic with PowerPC NaN semantics: operands are checked for NaN in the
// order frA, frB, frC; an invalid operation produces the default QNaN.
PPC_ALWAYS_INLINE double ni_add(double a, double b) {
  const double r = a + b;
  if (std::isnan(r)) [[unlikely]] return ni_nan2(a, b);
  return r;
}

PPC_ALWAYS_INLINE double ni_sub(double a, double b) {
  const double r = a - b;
  if (std::isnan(r)) [[unlikely]] return ni_nan2(a, b);
  return r;
}

PPC_ALWAYS_INLINE double ni_mul(double a, double b) {
  const double r = a * b;
  if (std::isnan(r)) [[unlikely]] return ni_nan2(a, b);
  return r;
}

PPC_ALWAYS_INLINE double ni_div(double a, double b) {
  const double r = a / b;
  if (std::isnan(r)) [[unlikely]] return ni_nan2(a, b);
  return r;
}

// Whether this build's std::fma is always one instruction. x86-64 builds
// without -mfma (the installer builds the games that way, for any x86-64 CPU)
// call the C library's fma instead: one instruction when the CPU has FMA3,
// but a software routine of 12-27 ns when it doesn't. Intel CPUs before
// Haswell, Pentiums and Celerons before Alder Lake, and older AMD CPUs (before
// Piledriver, and the Jaguar-based ones) have no FMA3.
#if defined(__FMA__) || defined(__aarch64__) || defined(_M_ARM64)
#define PPC_HARDWARE_FMA 1
#else
#define PPC_HARDWARE_FMA 0
// Whether the CPU has FMA3 and the OS saves the AVX registers, so the C
// library's fma uses the instruction (fp.cpp, set before main). Tests clear
// it to run soft_fused_madd.
extern bool g_cpu_fma3;
#endif

// Whether a * c is exact in double precision: the two significands fit in 53
// bits together and the product can neither overflow nor be subnormal, or one
// factor is zero and the other finite. Then a * c + b rounds once, exactly as
// std::fma(a, c, b) does.
inline bool exact_product(double a, double c) {
  const u64 ab = std::bit_cast<u64>(a);
  const u64 cb = std::bit_cast<u64>(c);
  const u32 ea = static_cast<u32>(ab >> 52) & 0x7FF;
  const u32 ec = static_cast<u32>(cb >> 52) & 0x7FF;
  // Both exponents from -511 to 511: the product is from 2^-1022 up to below
  // 2^1024, so it is normal and finite.
  if (ea - 512u < 1023u && ec - 512u < 1023u) {
    constexpr u64 IMPLICIT = 1ULL << 52;
    return std::countr_zero(ab | IMPLICIT) + std::countr_zero(cb | IMPLICIT) >= 53;
  }
  return ((ab << 1) == 0 && ec != 0x7FF) || ((cb << 1) == 0 && ea != 0x7FF);
}

// (a * c) + b, rounded once, without an FMA instruction: a product that is
// exact needs only a multiply and an add. That is the common case for the
// games' single-precision values (24-bit significands, frC rounded to 25
// bits), which then cost about 3 ns instead of the C library's 12-27. Not
// inline (fp.cpp), so that the multiply-adds stay small enough to inline.
double soft_fused_madd(double a, double c, double b);

// (a * c) + b, rounded once.
PPC_ALWAYS_INLINE double fused_madd(double a, double c, double b) {
#if !PPC_HARDWARE_FMA
  if (!g_cpu_fma3) return soft_fused_madd(a, c, b);
#endif
  return std::fma(a, c, b);
}

// Single-precision (a * c_round) +/- b when force_25bit(c) has already been
// computed (e.g. shared across both lanes of ps_madds0 / ps_madds1). `c_orig`
// is kept intact so NaN propagation preserves the original payload.
template <bool sub>
PPC_ALWAYS_INLINE double ni_madd_msub_single_pre(double a, double c_orig, double c_round, double b) {
  const double b_sign = sub ? -b : b;
  double result = fused_madd(a, c_round, b_sign);

  const u64 result_bits = std::bit_cast<u64>(result);
  constexpr u64 D_MASK = 0x000000001fffffffULL;
  constexpr u64 EVEN_TIE = 0x0000000010000000ULL;
  if (((result_bits ^ EVEN_TIE) & D_MASK) == 0) [[unlikely]]
    result = ni_madd_tiebreak(a, c_round, b_sign, result);

  if (std::isnan(result)) [[unlikely]] return ni_nan3(a, b, c_orig);
  return result;
}

// Single-precision FMA + force_single fused so result_bits is moved from FP to
// GPR once for both the even-tie check and the FPSCR[NI] subnormal flush check.
template <bool sub>
PPC_ALWAYS_INLINE float ni_madd_msub_single_rounded(u32 fpscr, double a, double c_orig, double c_round, double b) {
  const double b_sign = sub ? -b : b;
  double result = fused_madd(a, c_round, b_sign);

  u64 result_bits = std::bit_cast<u64>(result);
  constexpr u64 D_MASK = 0x000000001fffffffULL;
  constexpr u64 EVEN_TIE = 0x0000000010000000ULL;
  if (((result_bits ^ EVEN_TIE) & D_MASK) == 0) [[unlikely]] {
    result = ni_madd_tiebreak(a, c_round, b_sign, result);
    result_bits = std::bit_cast<u64>(result);
  }

  if (std::isnan(result)) [[unlikely]] {
    result = ni_nan3(a, b, c_orig);
    result_bits = std::bit_cast<u64>(result);
  }
  return force_single_bits(fpscr, result, result_bits);
}

// (a * c) +/- b. For single precision, frC is rounded to 25 bits and the
// result is corrected so that it rounds to single only once (see Dolphin's
// NI_madd_msub for the full derivation).
template <bool sub, bool single>
PPC_ALWAYS_INLINE double ni_madd_msub(double a, double c, double b) {
  if constexpr (!single) {
    const double result = fused_madd(a, c, sub ? -b : b);
    if (std::isnan(result)) [[unlikely]] return ni_nan3(a, b, c);
    return result;
  } else {
    return ni_madd_msub_single_pre<sub>(a, c, force_25bit(c), b);
  }
}

// Load/store conversions (PowerPC Programming Environments Manual; bit-exact).
PPC_ALWAYS_INLINE u32 convert_to_single(u64 x) {
  const u32 exp = static_cast<u32>((x >> 52) & 0x7ffu);
  if (exp - 874u <= 22u) [[unlikely]] {
    u32 t = static_cast<u32>(0x80000000u | ((x & DOUBLE_FRAC) >> 21));
    t >>= (905u - exp);
    return t | static_cast<u32>((x >> 32) & 0x80000000u);
  }
  return static_cast<u32>(((x >> 32) & 0xc0000000u) | ((x >> 29) & 0x3fffffffu));
}

// Used by psq_st: denormal singles flush to zero.
PPC_ALWAYS_INLINE u32 convert_to_single_ftz(u64 x) {
  const u32 normal = static_cast<u32>(((x >> 32) & 0xc0000000u) | ((x >> 29) & 0x3fffffffu));
  const u32 zero = static_cast<u32>((x >> 32) & 0x80000000u);
  return ((x >> 52) & 0x7ffu) > 896u ? normal : zero;
}

// Widens IEEE-754 binary32 to binary64 with Gekko semantics (bit-exact across
// all 2^32 inputs). Finite values (normals, subnormals, +/-0) widen exactly
// via hardware conversion; infinities and NaNs use bit manipulation so SNaNs
// are never quietened and payloads/signs stay identical across architectures.
PPC_ALWAYS_INLINE u64 convert_to_double(u32 value) {
  if ((~value & FLOAT_EXP) != 0) [[likely]]
    return std::bit_cast<u64>(static_cast<double>(std::bit_cast<float>(value)));
  const u64 x = value;
  return ((x & 0x80000000ULL) << 32) | DOUBLE_EXP | ((x & FLOAT_FRAC) << 29);
}

// Hardware-exact estimates used by fres/ps_res and frsqrte/ps_rsqrte (fp.cpp).
double approximate_reciprocal(double val);
double approximate_reciprocal_square_root(double val);

// Quantization scale tables for psq_l / psq_st (fp.cpp).
extern const float dequantize_table[64];
extern const float quantize_table[64];

}  // namespace ppc::fp
