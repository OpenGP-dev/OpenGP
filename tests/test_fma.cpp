// SPDX-License-Identifier: GPL-3.0-or-later
//
// The multiply-add in runtime/ppc/fp.h against std::fma. On a CPU without
// FMA3, fp::fused_madd takes fp::soft_fused_madd, a plain multiply and add when
// the product is exact, which must still round exactly as std::fma does. The
// PowerPC multiply-adds built on it (fp::ni_madd_msub) are compared bit for
// bit, NaN payloads included, with the std::fma version over random and
// constructed operands, on the software path whatever this CPU has.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <random>
#include <string>
#include <vector>

#include "ppc/fp.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

using namespace ppc;

namespace {

// fp::ni_madd_msub as it was before the fast path: std::fma for every product.
template <bool sub, bool single>
double reference(double a, double c, double b) {
  double result;
  if constexpr (!single) {
    result = std::fma(a, c, sub ? -b : b);
  } else {
    const double c_round = fp::force_25bit(c);
    const double b_sign = sub ? -b : b;
    result = std::fma(a, c_round, b_sign);
    const u64 result_bits = std::bit_cast<u64>(result);
    if ((result_bits & 0x1fffffff) == 0x10000000) {
      const double a_prime = b_sign - result;
      const double b_prime = result + a_prime;
      const double delta_a = std::fma(a, c_round, a_prime);
      const double delta_b = b_sign - b_prime;
      const double error = delta_a + delta_b;
      if (error != 0.0) {
        if ((error > 0.0) == (result > 0.0))
          result = std::bit_cast<double>(result_bits + 1);
        else
          result = std::bit_cast<double>(result_bits - 1);
      }
    }
  }
  if (std::isnan(result)) {
    if (std::isnan(a)) return fp::make_quiet(a);
    if (std::isnan(b)) return fp::make_quiet(b);
    if (std::isnan(c)) return fp::make_quiet(c);
    return fp::PPC_NAN;
  }
  return result;
}

u64 bits(double d) { return std::bit_cast<u64>(d); }
double from_bits(u64 u) { return std::bit_cast<double>(u); }

std::string hex(double d) {
  char s[24];
  std::snprintf(s, sizeof(s), "%016llX", static_cast<unsigned long long>(bits(d)));
  return s;
}

std::string describe(double a, double c, double b, double got, double want) {
  return "a " + hex(a) + " c " + hex(c) + " b " + hex(b) + ": " + hex(got) + ", expected " + hex(want);
}

volatile double g_sink;  // keeps the benchmark's results alive

// Operands of several kinds: what the games mostly use (single-precision
// values), full doubles, and the edges of the fast path's exponent range.
struct Operands {
  std::mt19937_64 rng;
  explicit Operands(u64 seed) : rng(seed) {}

  u64 next() { return rng(); }
  u32 below(u32 n) { return static_cast<u32>(rng() % n); }

  double single_any() {  // any float bit pattern but NaNs (a float NaN widens with its payload changed)
    for (;;) {
      const float f = std::bit_cast<float>(static_cast<u32>(next()));
      if (!std::isnan(f)) return f;
    }
  }
  double game_value() {
    switch (below(6)) {
      case 0: return 0.0;
      case 1: return below(2) ? -0.0 : 1.0;
      case 2: return static_cast<double>(static_cast<s32>(below(512)) - 256);
      case 3: return std::ldexp(1.0, static_cast<int>(below(40)) - 20);
      default: {
        const double x = std::ldexp(static_cast<double>(next() >> 11), -53);  // [0, 1)
        return static_cast<float>((x * 2.0 - 1.0) * std::ldexp(1.0, static_cast<int>(below(24)) - 8));
      }
    }
  }
  double double_any() { return from_bits(next()); }
  double edge_exponent() {
    static constexpr u32 exponents[] = {0, 1, 2, 509, 510, 511, 512, 513, 514, 1023,
                                        1532, 1533, 1534, 1535, 1536, 2045, 2046, 2047};
    const u64 e = exponents[below(sizeof(exponents) / sizeof(exponents[0]))];
    u64 frac = next() & fp::DOUBLE_FRAC;
    if (below(2)) frac &= ~((1ULL << below(53)) - 1);  // a short significand
    return from_bits((next() & fp::DOUBLE_SIGN) | (e << 52) | frac);
  }
  double short_significand() {  // 1 to 30 significant bits, any exponent
    const u64 frac = (next() & fp::DOUBLE_FRAC) & ~((1ULL << (23 + below(30))) - 1);
    const u64 e = 1 + below(2046);
    return from_bits((next() & fp::DOUBLE_SIGN) | (e << 52) | frac);
  }
  double special() {
    static constexpr u64 values[] = {
        0x0000000000000000, 0x8000000000000000,  // zeros
        0x7FF0000000000000, 0xFFF0000000000000,  // infinities
        0x7FF8000000000000, 0xFFF8000000000ABC,  // quiet NaNs
        0x7FF0000000000B0B, 0xFFF4000000000001,  // signalling NaNs
        0x7FEFFFFFFFFFFFFF, 0xFFEFFFFFFFFFFFFF,  // largest
        0x0010000000000000, 0x8010000000000000,  // smallest normal
        0x0000000000000001, 0x800FFFFFFFFFFFFF,  // subnormals
        0x3FF0000000000000, 0xBFF0000000000000,  // +-1
    };
    return from_bits(values[below(sizeof(values) / sizeof(values[0]))]);
  }

  double any() {
    switch (below(6)) {
      case 0: return single_any();
      case 1: return game_value();
      case 2: return double_any();
      case 3: return edge_exponent();
      case 4: return short_significand();
      default: return special();
    }
  }
};

// Runs its scope with fp::fused_madd on the software path, as on a CPU
// without FMA3, whatever this CPU has.
// (Where std::fma is always an instruction, there is only the one path.)
struct SoftPath {
  SoftPath() {
#if !PPC_HARDWARE_FMA
    fp::g_cpu_fma3 = false;
#endif
  }
  ~SoftPath() {
#if !PPC_HARDWARE_FMA
    fp::g_cpu_fma3 = saved_;
#endif
  }
#if !PPC_HARDWARE_FMA
  bool saved_ = fp::g_cpu_fma3;
#endif
};

template <bool sub, bool single>
void compare_random(u64 seed, u32 count) {
  Operands r(seed);
  u32 mismatches = 0;
  for (u32 i = 0; i < count; ++i) {
    const double a = r.any(), c = r.any(), b = r.any();
    const double got = fp::ni_madd_msub<sub, single>(a, c, b);
    const double want = reference<sub, single>(a, c, b);
    if (bits(got) != bits(want) && ++mismatches <= 5) MESSAGE(describe(a, c, b, got, want));
  }
  CHECK(mismatches == 0);
}

void compare_random_all(u64 seed) {
  compare_random<false, false>(seed, 1'000'000);
  compare_random<true, false>(seed + 1, 1'000'000);
  compare_random<false, true>(seed + 2, 1'000'000);
  compare_random<true, true>(seed + 3, 1'000'000);
}

// a * c lands exactly halfway between two singles, and b is zero or the
// smallest step either side: the correction after the double rounding must
// pick the same single as the std::fma version.
void compare_halfway(u64 seed) {
  Operands r(seed);
  u32 ties = 0, mismatches = 0;
  for (u32 i = 0; i < 1'000'000; ++i) {
    const double a = r.below(4) ? r.game_value() : r.single_any();
    const double c = r.below(4) ? r.game_value() : r.single_any();
    const double c_round = fp::force_25bit(c);
    if (!fp::exact_product(a, c_round) || !std::isfinite(a * c_round) || a * c_round == 0.0) continue;
    const double p = a * c_round;
    const double m = from_bits((bits(p) & ~0x1fffffffULL) | 0x10000000);  // the halfway point near p
    double b = m - p;                                                    // exact: same binade
    switch (r.below(3)) {
      case 0: b = std::nextafter(b, INFINITY); break;
      case 1: b = std::nextafter(b, -INFINITY); break;
      default: break;
    }
    const bool sub = r.below(2);
    const double got = sub ? fp::ni_madd_msub<true, true>(a, c, -b) : fp::ni_madd_msub<false, true>(a, c, b);
    const double want = sub ? reference<true, true>(a, c, -b) : reference<false, true>(a, c, b);
    ties += (bits(std::fma(a, c_round, b)) & 0x1fffffff) == 0x10000000;
    if (bits(got) != bits(want) && ++mismatches <= 5) MESSAGE(describe(a, c, b, got, want));
  }
  CHECK(mismatches == 0);
  CHECK(ties > 100'000);  // the correction itself was exercised
}

}  // namespace

TEST_CASE("soft_fused_madd rounds as std::fma") {
  Operands r(1);
  u32 mismatches = 0, fast = 0;
  constexpr u32 count = 2'000'000;
  for (u32 i = 0; i < count; ++i) {
    const double a = r.any(), c = r.any(), b = r.any();
    const double got = fp::soft_fused_madd(a, c, b), want = std::fma(a, c, b);
    fast += fp::exact_product(a, c);
    // A NaN's payload may differ from the FMA's; the PowerPC operations take
    // the payload from the operands instead (checked below).
    const bool same = std::isnan(got) ? std::isnan(want) : bits(got) == bits(want);
    if (!same && ++mismatches <= 5) MESSAGE(describe(a, c, b, got, want));
  }
  CHECK(mismatches == 0);
  MESSAGE(fast << " of " << count << " products exact");
}

TEST_CASE("PowerPC multiply-adds match the std::fma version") {
  SUBCASE("software path") {
    SoftPath soft;
    compare_random_all(2);
  }
  SUBCASE("this CPU's path") { compare_random_all(6); }
}

TEST_CASE("single-precision results exactly halfway between two singles") {
  SUBCASE("software path") {
    SoftPath soft;
    compare_halfway(10);
  }
  SUBCASE("this CPU's path") { compare_halfway(11); }
}

TEST_CASE("single-precision operands always take the fast path") {
  // Every finite single times a 25-bit frC is exact in double precision.
  Operands r(12);
  u32 slow = 0;
  for (u32 i = 0; i < 1'000'000; ++i) {
    const double a = r.single_any(), c = r.single_any();
    if (!std::isfinite(a) || !std::isfinite(c)) continue;
    slow += !fp::exact_product(a, fp::force_25bit(c));
  }
  CHECK(slow == 0);
}

// Not run by default: test_fma -tc=benchmark --no-skip
TEST_CASE("benchmark" * doctest::skip()) {
  Operands r(13);
  constexpr u32 n = 4096, rounds = 2000;
  std::vector<double> a(n), c(n), b(n);
  for (u32 i = 0; i < n; ++i) {
    a[i] = r.game_value();
    c[i] = r.game_value();
    b[i] = r.game_value();
  }
  auto time = [&](auto f) {
    double sum = 0;
    const auto t0 = std::chrono::steady_clock::now();
    for (u32 k = 0; k < rounds; ++k)
      for (u32 i = 0; i < n; ++i) sum += f(a[i], c[i], b[i]);
    const auto t1 = std::chrono::steady_clock::now();
    g_sink = sum;
    return std::chrono::duration<double, std::nano>(t1 - t0).count() / (static_cast<double>(n) * rounds);
  };
  auto report = [&](const char* when) {
    std::printf("%-24s fmadds %5.2f ns (std::fma only %5.2f ns), fmadd %5.2f ns (std::fma only %5.2f ns)\n", when,
                time([](double x, double y, double z) { return fp::ni_madd_msub<false, true>(x, y, z); }),
                time([](double x, double y, double z) { return reference<false, true>(x, y, z); }),
                time([](double x, double y, double z) { return fp::ni_madd_msub<false, false>(x, y, z); }),
                time([](double x, double y, double z) { return reference<false, false>(x, y, z); }));
  };
  report("this CPU:");
  {
    SoftPath soft;
    report("software path:");
  }
#ifdef _WIN32
  // The Universal CRT's fma without its FMA3 path, as on a CPU without FMA3.
  using SetFma3 = int(__cdecl*)(int);
  if (HMODULE crt = GetModuleHandleA("ucrtbase.dll")) {
    if (auto set = reinterpret_cast<SetFma3>(reinterpret_cast<void*>(GetProcAddress(crt, "_set_FMA3_enable")))) {
      set(0);
      SoftPath soft;
      report("without FMA3:");
      set(1);
    }
  }
#endif
}
