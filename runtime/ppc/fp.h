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
#include "ppc/memory.h"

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

inline double make_quiet(double d) { return std::bit_cast<double>(std::bit_cast<u64>(d) | DOUBLE_QBIT); }

inline double flush_to_zero(double d) {
  const u64 i = std::bit_cast<u64>(d);
  if ((i & DOUBLE_EXP) == 0) return std::bit_cast<double>(i & DOUBLE_SIGN);
  return d;
}

inline float flush_to_zero(float f) {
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
inline float keep_single(float x) {
#if (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
  __asm__("" : "+x"(x));
#elif (defined(__GNUC__) || defined(__clang__)) && defined(__aarch64__)
  __asm__("" : "+w"(x));
#endif
  return x;
}

// Rounds to single precision as the Gekko does, honouring FPSCR[NI].
// Note: when FPSCR[NI] is set and |value| >= smallest_normal_single (2^-126),
// rounding to float can never produce a subnormal single, so a single pre-check
// suffices without a second flush_to_zero() after conversion.
PPC_INLINE float force_single(u32 fpscr, double value) {
  if (fpscr & FPSCR_NI) {
    constexpr u64 smallest_normal_single = 0x3810000000000000ULL;
    const u64 bits = std::bit_cast<u64>(value);
    if ((bits & (DOUBLE_EXP | DOUBLE_FRAC)) < smallest_normal_single) [[unlikely]] {
      return std::bit_cast<float>(static_cast<u32>((bits & DOUBLE_SIGN) >> 32));
    }
  }
  return keep_single(static_cast<float>(value));
}

PPC_INLINE double force_double(u32 fpscr, double d) {
  if (fpscr & FPSCR_NI) [[unlikely]] d = flush_to_zero(d);
  return d;
}

// Cold out-of-line slow paths (fp.cpp) to keep inlined instruction helpers tiny.
PPC_COLD double force_25bit_subnormal(u64 integral);
PPC_COLD double ni_nan2(double a, double b);
PPC_COLD double ni_madd_msub_slow(double a, double c, double b, bool sub, bool single);
PPC_COLD u32 convert_to_single_subnormal(u64 x);
PPC_COLD u64 convert_to_double_special(u32 value);

// Single-precision multiplies round frC to a 25-bit mantissa first.
PPC_INLINE double force_25bit(double d) {
  u64 integral = std::bit_cast<u64>(d);
  // True iff exp == 0 && frac != 0 (double subnormal).
  if (((integral & ~DOUBLE_SIGN) - 1ULL) < DOUBLE_FRAC) [[unlikely]]
    return force_25bit_subnormal(integral);
  integral = (integral & 0xFFFFFFFFF8000000ULL) + (integral & 0x8000000ULL);
  return std::bit_cast<double>(integral);
}

// Arithmetic with PowerPC NaN semantics: operands are checked for NaN in the
// order frA, frB, frC; an invalid operation produces the default QNaN.
PPC_INLINE double ni_add(double a, double b) {
  const double r = a + b;
  if (std::isnan(r)) [[unlikely]] return ni_nan2(a, b);
  return r;
}

PPC_INLINE double ni_sub(double a, double b) {
  const double r = a - b;
  if (std::isnan(r)) [[unlikely]] return ni_nan2(a, b);
  return r;
}

PPC_INLINE double ni_mul(double a, double b) {
  const double r = a * b;
  if (std::isnan(r)) [[unlikely]] return ni_nan2(a, b);
  return r;
}

PPC_INLINE double ni_div(double a, double b) {
  const double r = a / b;
  if (std::isnan(r)) [[unlikely]] return ni_nan2(a, b);
  return r;
}

// (a * c) +/- b. For single precision, frC is rounded to 25 bits and the
// result is corrected so that it rounds to single only once (see Dolphin's
// NI_madd_msub for the full derivation).
//
// Fast path: when a and c_round have at most 28 and 25 significant mantissa
// bits respectively (always true for single-precision inputs!) and finite
// exponents well away from double overflow/underflow, the IEEE double product
// a * c_round has at most 53 bits and is 100% exact (zero rounding error).
// Therefore (a * c_round) + b_sign is bit-for-bit identical to std::fma() on
// every CPU without needing hardware FMA or calling libm fma().
template <bool sub>
PPC_INLINE double ni_madd_msub_single_c25(double a, double c_round, double b, double orig_c) {
  const double b_sign = sub ? -b : b;
  const u64 ba = std::bit_cast<u64>(a);
  const u64 bc = std::bit_cast<u64>(c_round);
  const u64 ua = ba & ~DOUBLE_SIGN;
  const u64 uc = bc & ~DOUBLE_SIGN;
  // Power-of-2 exponent window [768, 1279] covers all single floats [874, 1150]
  // with margin; product exponent stays in [-510, +512], and 28 + 25 = 53 bits
  // guarantees a * c_round is exact. Combined into one branch with +/-0.0.
  constexpr u64 kLo = 768ULL << 52;
  constexpr u64 kTopMask = ~((512ULL << 52) - 1ULL);
  const u64 a_bad = ua ? (((ua - kLo) & kTopMask) | (ba & 0x01FFFFFFULL)) : 0ULL;
  const u64 c_bad = uc ? ((uc - kLo) & kTopMask) : 0ULL;
  if ((a_bad | c_bad) == 0ULL) [[likely]] {
    const double result = (a * c_round) + b_sign;
    const u64 rbits = std::bit_cast<u64>(result);
    if ((rbits & 0x1FFFFFFFULL) == 0x10000000ULL || (rbits & ~DOUBLE_SIGN) > DOUBLE_EXP) [[unlikely]]
      return ni_madd_msub_slow(a, orig_c, b, sub, true);
    return result;
  }
  return ni_madd_msub_slow(a, orig_c, b, sub, true);
}

template <bool sub, bool single>
PPC_INLINE double ni_madd_msub(double a, double c, double b) {
  if constexpr (single) {
    return ni_madd_msub_single_c25<sub>(a, force_25bit(c), b, c);
  } else {
    const double b_sign = sub ? -b : b;
    const u64 ba = std::bit_cast<u64>(a);
    const u64 bc = std::bit_cast<u64>(c);
    const u64 ua = ba & ~DOUBLE_SIGN;
    const u64 uc = bc & ~DOUBLE_SIGN;
    // 26 + 27 = 53 bits: exact double product when both inputs have <= 26/27 mantissa bits.
    constexpr u64 kLo = 768ULL << 52;
    constexpr u64 kTopMask = ~((512ULL << 52) - 1ULL);
    const u64 a_bad = ua ? (((ua - kLo) & kTopMask) | (ba & 0x03FFFFFFULL)) : 0ULL;
    const u64 c_bad = uc ? (((uc - kLo) & kTopMask) | (bc & 0x07FFFFFFULL)) : 0ULL;
    if ((a_bad | c_bad) == 0ULL) [[likely]] {
      const double result = (a * c) + b_sign;
      if ((std::bit_cast<u64>(result) & ~DOUBLE_SIGN) > DOUBLE_EXP) [[unlikely]]
        return ni_madd_msub_slow(a, c, b, sub, false);
      return result;
    }
    return ni_madd_msub_slow(a, c, b, sub, false);
  }
}

// Load/store conversions (PowerPC Programming Environments Manual; bit-exact).
PPC_INLINE u32 convert_to_single(u64 x) {
  const u32 exp = static_cast<u32>((x >> 52) & 0x7ff);
  if (exp - 874u <= 22u) [[unlikely]] return convert_to_single_subnormal(x);
  return static_cast<u32>(((x >> 32) & 0xc0000000) | ((x >> 29) & 0x3fffffff));
}

// Used by psq_st: denormal singles flush to zero.
PPC_INLINE u32 convert_to_single_ftz(u64 x) {
  const u32 exp = static_cast<u32>((x >> 52) & 0x7ff);
  if (exp > 896 || (x & ~DOUBLE_SIGN) == 0) [[likely]]
    return static_cast<u32>(((x >> 32) & 0xc0000000) | ((x >> 29) & 0x3fffffff));
  return static_cast<u32>((x >> 32) & 0x80000000);
}

// Bit-exact single -> double conversion. For all non-NaN/Inf values (normal,
// zero and subnormal floats), IEEE cvtss2sd produces identical bits; only
// exp == 255 (which preserves SNaN quiet bit on Gekko) takes the cold path.
PPC_INLINE u64 convert_to_double(u32 value) {
  if ((value & FLOAT_EXP) == FLOAT_EXP) [[unlikely]] return convert_to_double_special(value);
  return std::bit_cast<u64>(static_cast<double>(std::bit_cast<float>(value)));
}

// Hardware-exact estimates used by fres/ps_res and frsqrte/ps_rsqrte (fp.cpp).
double approximate_reciprocal(double val);
double approximate_reciprocal_square_root(double val);

// Quantization scale tables for psq_l / psq_st (fp.cpp).
extern const float dequantize_table[64];
extern const float quantize_table[64];

}  // namespace ppc::fp
