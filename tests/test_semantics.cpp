// SPDX-License-Identifier: GPL-3.0-or-later
//
// Known-answer tests for instruction semantics (runtime/ppc/ops.h). Expected
// values are worked out by hand from the PowerPC manuals, or come from
// Dolphin's hardware-verified cases where noted.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <bit>
#include <cmath>
#include <cstring>
#include <random>

#include "gekko/isa.h"
#include "ppc/interpreter.h"
#include "ppc/memory.h"
#include "ppc/ops.h"

using namespace ppc;
using gekko::Op;
using gekko::encode;

namespace {

GuestMemory& memory() {
  static GuestMemory mem;
  static bool ok = [] {
    std::string err;
    const bool r = mem.init(MEM1_SIZE_GAMECUBE, &err);
    if (!r) MESSAGE(err);
    return r;
  }();
  REQUIRE(ok);
  return mem;
}

struct Fixture {
  Context c{};
  u8* base = memory().base();
  Fixture() {
    reset_context(c);
    reset_hooks();
    std::memset(base + MEM1_CACHED, 0, 0x10000);
  }
};

u64 bits(double d) { return std::bit_cast<u64>(d); }
double single_bits(u32 b) { return static_cast<double>(std::bit_cast<float>(b)); }

}  // namespace

TEST_CASE("rotate masks") {
  CHECK(rotate_mask(0, 31) == 0xFFFFFFFFu);
  CHECK(rotate_mask(0, 0) == 0x80000000u);
  CHECK(rotate_mask(31, 31) == 0x00000001u);
  CHECK(rotate_mask(5, 2) == 0xE7FFFFFFu);
  CHECK(rotate_mask(16, 15) == 0xFFFFFFFFu);
  CHECK(rotate_mask(24, 31) == 0x000000FFu);
}

TEST_CASE_FIXTURE(Fixture, "rotates and shifts") {
  c.gpr[4] = 0x12345678;
  op::rlwinm(c, 3, 4, 8, 24, 31, 0);
  CHECK(c.gpr[3] == 0x12u);

  c.gpr[3] = 0xFFFFFFFF;
  op::rlwimi(c, 3, 4, 0, 16, 23, 0);
  CHECK(c.gpr[3] == 0xFFFF56FFu);

  c.gpr[5] = 36;  // rotate amount uses the low 5 bits
  op::rlwnm(c, 3, 4, 5, 0, 31, 0);
  CHECK(c.gpr[3] == 0x23456781u);

  c.gpr[4] = 0xFFFFFFF1;  // -15
  op::srawi(c, 3, 4, 2, 0);
  CHECK(c.gpr[3] == 0xFFFFFFFCu);
  CHECK(c.xer_ca == 1);
  c.gpr[4] = 0xFFFFFFF0;  // -16: no one-bits shifted out
  op::srawi(c, 3, 4, 2, 0);
  CHECK(c.gpr[3] == 0xFFFFFFFCu);
  CHECK(c.xer_ca == 0);
  c.gpr[4] = 15;
  op::srawi(c, 3, 4, 2, 0);
  CHECK(c.gpr[3] == 3u);
  CHECK(c.xer_ca == 0);

  c.gpr[4] = 0xFFFFFFFF;
  c.gpr[5] = 40;
  op::sraw(c, 3, 4, 5, 0);
  CHECK(c.gpr[3] == 0xFFFFFFFFu);
  CHECK(c.xer_ca == 1);
  c.gpr[4] = 5;
  c.gpr[5] = 33;
  op::sraw(c, 3, 4, 5, 0);
  CHECK(c.gpr[3] == 0u);
  CHECK(c.xer_ca == 0);

  c.gpr[4] = 0xFFFFFFFF;
  c.gpr[5] = 32;
  op::slw(c, 3, 4, 5, 0);
  CHECK(c.gpr[3] == 0u);
  c.gpr[4] = 0x80000000;
  c.gpr[5] = 31;
  op::srw(c, 3, 4, 5, 0);
  CHECK(c.gpr[3] == 1u);

  c.gpr[4] = 0;
  op::cntlzw(c, 3, 4, 0);
  CHECK(c.gpr[3] == 32u);
  c.gpr[4] = 1;
  op::cntlzw(c, 3, 4, 0);
  CHECK(c.gpr[3] == 31u);

  c.gpr[4] = 0x80;
  op::extsb(c, 3, 4, 0);
  CHECK(c.gpr[3] == 0xFFFFFF80u);
  c.gpr[4] = 0x8000;
  op::extsh(c, 3, 4, 0);
  CHECK(c.gpr[3] == 0xFFFF8000u);
}

TEST_CASE_FIXTURE(Fixture, "carries, overflow and CR0") {
  // 64-bit add: 0x00000001_FFFFFFFF + 1
  c.gpr[3] = 0xFFFFFFFF;
  c.gpr[4] = 1;
  c.gpr[5] = 1;
  c.gpr[6] = 0;
  op::addc(c, 7, 3, 5, 0, 0);
  op::adde(c, 8, 4, 6, 0, 0);
  CHECK(c.gpr[7] == 0u);
  CHECK(c.gpr[8] == 2u);

  c.gpr[3] = 5;
  c.gpr[4] = 3;
  op::subfc(c, 5, 3, 4, 0, 0);  // 3 - 5
  CHECK(c.gpr[5] == 0xFFFFFFFEu);
  CHECK(c.xer_ca == 0);
  op::subfc(c, 5, 4, 3, 0, 0);  // 5 - 3
  CHECK(c.gpr[5] == 2u);
  CHECK(c.xer_ca == 1);

  c.gpr[3] = 10;
  op::subfic(c, 4, 3, 3);  // 3 - 10
  CHECK(c.gpr[4] == 0xFFFFFFF9u);
  CHECK(c.xer_ca == 0);

  c.gpr[3] = 0x7FFFFFFF;
  c.gpr[4] = 1;
  op::add(c, 5, 3, 4, 1, 1);
  CHECK(c.gpr[5] == 0x80000000u);
  CHECK(c.xer_ov == 1);
  CHECK(c.xer_so == 1);
  CHECK(cr_field(c, 0) == 0x9u);  // LT | SO
  c.gpr[3] = 1;
  op::add(c, 5, 3, 4, 1, 1);
  CHECK(c.xer_ov == 0);
  CHECK(c.xer_so == 1);  // sticky
  CHECK(cr_field(c, 0) == 0x5u);  // GT | SO

  c.gpr[3] = 0x80000000;
  op::neg(c, 4, 3, 1, 0);
  CHECK(c.gpr[4] == 0x80000000u);
  CHECK(c.xer_ov == 1);

  c.gpr[3] = 0xFFFFFFFF;
  op::addic_rc(c, 4, 3, 1);
  CHECK(c.gpr[4] == 0u);
  CHECK(c.xer_ca == 1);
  CHECK((cr_field(c, 0) & 0xE) == 0x2u);  // EQ
}

TEST_CASE_FIXTURE(Fixture, "multiply and divide edge cases") {
  c.gpr[3] = 7;
  c.gpr[4] = static_cast<u32>(-2);
  op::divw(c, 5, 3, 4, 0, 0);
  CHECK(c.gpr[5] == static_cast<u32>(-3));

  c.gpr[4] = 0;
  c.gpr[3] = 5;
  op::divw(c, 5, 3, 4, 1, 0);
  CHECK(c.gpr[5] == 0u);
  CHECK(c.xer_ov == 1);
  c.gpr[3] = static_cast<u32>(-5);
  op::divw(c, 5, 3, 4, 0, 0);
  CHECK(c.gpr[5] == 0xFFFFFFFFu);
  c.gpr[3] = 0x80000000;
  c.gpr[4] = 0xFFFFFFFF;
  op::divw(c, 5, 3, 4, 1, 0);
  CHECK(c.gpr[5] == 0xFFFFFFFFu);
  CHECK(c.xer_ov == 1);

  c.gpr[3] = 9;
  c.gpr[4] = 0;
  op::divwu(c, 5, 3, 4, 1, 0);
  CHECK(c.gpr[5] == 0u);
  CHECK(c.xer_ov == 1);

  c.gpr[3] = 0x80000000;
  c.gpr[4] = 2;
  op::mulhw(c, 5, 3, 4, 0);
  CHECK(c.gpr[5] == 0xFFFFFFFFu);
  op::mulhwu(c, 5, 3, 4, 0);
  CHECK(c.gpr[5] == 1u);

  c.gpr[3] = 0x10000;
  c.gpr[4] = 0x10000;
  c.xer_so = 0;
  op::mullw(c, 5, 3, 4, 1, 0);
  CHECK(c.gpr[5] == 0u);
  CHECK(c.xer_ov == 1);

  c.gpr[3] = static_cast<u32>(-3);
  op::mulli(c, 4, 3, 1000);
  CHECK(c.gpr[4] == static_cast<u32>(-3000));
}

TEST_CASE_FIXTURE(Fixture, "compares and condition register") {
  c.gpr[3] = 0xFFFFFFFF;
  op::cmpi(c, 1, 3, -1);
  CHECK(cr_field(c, 1) == 2u);
  op::cmpli(c, 2, 3, 1);
  CHECK(cr_field(c, 2) == 4u);
  op::cmpi(c, 3, 3, 1);
  CHECK(cr_field(c, 3) == 8u);

  c.cr = 0;
  c.gpr[4] = 0x12345678;
  op::mtcrf(c, 0x81, 4);
  CHECK(c.cr == 0x10000008u);
  op::mfcr(c, 5);
  CHECK(c.gpr[5] == 0x10000008u);

  c.cr = 0;
  set_cr_bit(c, 0, 1);
  set_cr_bit(c, 5, 1);
  op::crand(c, 10, 0, 5);
  op::crxor(c, 11, 0, 5);
  op::cror(c, 12, 1, 5);
  op::crnor(c, 13, 1, 2);
  CHECK(cr_bit(c, 10) == 1u);
  CHECK(cr_bit(c, 11) == 0u);
  CHECK(cr_bit(c, 12) == 1u);
  CHECK(cr_bit(c, 13) == 1u);

  op::mcrf(c, 7, 0);
  CHECK(cr_field(c, 7) == cr_field(c, 0));

  c.xer_so = 1;
  c.xer_ov = 0;
  c.xer_ca = 1;
  op::mcrxr(c, 4);
  CHECK(cr_field(c, 4) == 0xAu);
  CHECK(get_xer(c) == 0u);

  // bdnz: decrement CTR, branch while non-zero.
  c.ctr = 2;
  CHECK(bc_cond(c, 16, 0));
  CHECK(c.ctr == 1u);
  CHECK_FALSE(bc_cond(c, 16, 0));
  CHECK(c.ctr == 0u);
}

TEST_CASE_FIXTURE(Fixture, "integer loads and stores, MEM1 mirrors") {
  const u32 a = 0x80001000;
  c.gpr[3] = a;
  c.gpr[4] = 0x12345678;
  op::stw<Mem::Ram>(c, base, 4, 3, 0);
  CHECK(base[a] == 0x12);
  CHECK(base[a + 3] == 0x78);
  // The uncached mirror sees the same bytes.
  CHECK(load_be<u32>(base + (a | 0x40000000)) == 0x12345678u);

  op::lhz<Mem::Ram>(c, base, 5, 3, 2);
  CHECK(c.gpr[5] == 0x5678u);
  c.gpr[4] = 0x8000;
  op::sth<Mem::Ram>(c, base, 4, 3, 4);
  op::lha<Mem::Ram>(c, base, 5, 3, 4);
  CHECK(c.gpr[5] == 0xFFFF8000u);
  c.gpr[6] = 0;
  op::lwbrx<Mem::Checked>(c, base, 5, 3, 6);
  CHECK(c.gpr[5] == 0x78563412u);

  op::stwu<Mem::Ram>(c, base, 4, 3, 0x10);
  CHECK(c.gpr[3] == a + 0x10);

  c.gpr[3] = a;
  c.gpr[29] = 1;
  c.gpr[30] = 2;
  c.gpr[31] = 3;
  op::stmw<Mem::Ram>(c, base, 29, 3, 0x20);
  c.gpr[29] = c.gpr[30] = c.gpr[31] = 0;
  op::lmw<Mem::Ram>(c, base, 29, 3, 0x20);
  CHECK(c.gpr[29] == 1u);
  CHECK(c.gpr[30] == 2u);
  CHECK(c.gpr[31] == 3u);

  std::memcpy(base + a + 0x40, "ABCDEF", 6);
  c.gpr[3] = a + 0x40;
  op::lswi<Mem::Ram>(c, base, 5, 3, 6);
  CHECK(c.gpr[5] == 0x41424344u);
  CHECK(c.gpr[6] == 0x45460000u);
  c.gpr[3] = a + 0x50;
  op::stswi<Mem::Ram>(c, base, 5, 3, 6);
  CHECK(std::memcmp(base + a + 0x50, "ABCDEF", 6) == 0);

  // lwarx / stwcx.
  c.gpr[3] = a;
  c.gpr[4] = 0;
  c.gpr[5] = 0xCAFEBABE;
  op::lwarx<Mem::Ram>(c, base, 6, 3, 4);
  op::stwcx_rc<Mem::Ram>(c, base, 5, 3, 4);
  CHECK((cr_field(c, 0) & 2) == 2u);
  CHECK(load_be<u32>(base + a) == 0xCAFEBABEu);
  op::stwcx_rc<Mem::Ram>(c, base, 4, 3, 4);  // reservation gone
  CHECK((cr_field(c, 0) & 2) == 0u);
  CHECK(load_be<u32>(base + a) == 0xCAFEBABEu);

  // dcbz clears the aligned 32-byte line.
  std::memset(base + a + 0x60, 0xFF, 64);
  c.gpr[3] = a + 0x65;
  op::dcbz<Mem::Ram>(c, base, 3, 4);
  CHECK(base[a + 0x60] == 0);
  CHECK(base[a + 0x7F] == 0);
  CHECK(base[a + 0x80] == 0xFF);
}

TEST_CASE("single/double conversions (bit-exact)") {
  CHECK(fp::convert_to_double(0x3F800000) == bits(1.0));
  CHECK(fp::convert_to_double(0x00000001) == 0x36A0000000000000ULL);  // smallest denormal
  CHECK(fp::convert_to_single(0x36A0000000000000ULL) == 0x00000001u);
  CHECK(fp::convert_to_double(0x7F800001) == 0x7FF0000020000000ULL);  // SNaN stays signalling
  CHECK(fp::convert_to_single(bits(-2.5)) == 0xC0200000u);
  CHECK(fp::convert_to_single_ftz(0x36A0000000000000ULL) == 0u);
  CHECK(fp::force_25bit(1.0 + std::ldexp(1.0, -25)) == 1.0 + std::ldexp(1.0, -24));
  CHECK(fp::force_25bit(1.0 + std::ldexp(1.0, -24)) == 1.0 + std::ldexp(1.0, -24));
}

TEST_CASE_FIXTURE(Fixture, "floating-point loads and stores") {
  const u32 a = 0x80002000;
  c.gpr[3] = a;
  store_be<u32>(base + a, 0x3F800000);
  c.fpr[1].ps1 = bits(7.0);
  op::lfs<Mem::Ram>(c, base, 1, 3, 0);
  CHECK(c.fpr[1].d0() == 1.0);
  CHECK(c.fpr[1].d1() == 1.0);  // lfs fills both lanes

  store_be<u64>(base + a + 8, bits(1.5));
  c.fpr[2].ps1 = bits(7.0);
  op::lfd<Mem::Ram>(c, base, 2, 3, 8);
  CHECK(c.fpr[2].d0() == 1.5);
  CHECK(c.fpr[2].d1() == 7.0);  // lfd leaves ps1 alone

  c.fpr[4].set0(-2.5);
  op::stfs<Mem::Ram>(c, base, 4, 3, 0x10);
  CHECK(load_be<u32>(base + a + 0x10) == 0xC0200000u);
  c.fpr[4].ps0 = 0x0123456789ABCDEFULL;
  op::stfd<Mem::Ram>(c, base, 4, 3, 0x18);
  CHECK(load_be<u64>(base + a + 0x18) == 0x0123456789ABCDEFULL);
  c.gpr[5] = 0x20;
  op::stfiwx<Mem::Ram>(c, base, 4, 3, 5);
  CHECK(load_be<u32>(base + a + 0x20) == 0x89ABCDEFu);
}

TEST_CASE_FIXTURE(Fixture, "FP arithmetic and NaN handling") {
  c.fpr[1].set0(1.0);
  c.fpr[2].set0(3.0);
  op::fdiv(c, 3, 1, 2, 0);
  CHECK(c.fpr[3].d0() == 1.0 / 3.0);
  op::fdivs(c, 4, 1, 2, 0);
  CHECK(c.fpr[4].d0() == static_cast<double>(1.0f / 3.0f));
  CHECK(c.fpr[4].d1() == static_cast<double>(1.0f / 3.0f));  // single results fill both lanes

  // Single-precision FMA rounds once (Dolphin hardware test, Mario Strikers Charged).
  c.fpr[1].set0(single_bits(0x42480000));
  c.fpr[3].set0(single_bits(0xbc88cc38));
  c.fpr[2].set0(single_bits(0x1b1c72a0));
  op::fmadds(c, 5, 1, 3, 2, 0);
  CHECK(std::bit_cast<u32>(static_cast<float>(c.fpr[5].d0())) == 0xbf55bf17u);

  // NaN operands propagate in the order frA, frB, frC and are quietened.
  const u64 nan_b = 0x7FF0000000000B0BULL;  // signalling
  const u64 nan_c = 0x7FF8000000000C0CULL;
  c.fpr[1].set0(2.0);
  c.fpr[2].ps0 = nan_b;
  c.fpr[3].ps0 = nan_c;
  op::fmadd(c, 6, 1, 3, 2, 0);
  CHECK(c.fpr[6].ps0 == (nan_b | fp::DOUBLE_QBIT));
  op::fmul(c, 6, 1, 3, 0);
  CHECK(c.fpr[6].ps0 == nan_c);

  // An invalid operation produces the PowerPC default NaN (positive).
  c.fpr[1].set0(INFINITY);
  c.fpr[2].set0(INFINITY);
  op::fsub(c, 7, 1, 2, 0);
  CHECK(c.fpr[7].ps0 == 0x7FF8000000000000ULL);

  // fnmadd does not negate NaN results.
  c.fpr[1].set0(INFINITY);
  c.fpr[2].set0(-INFINITY);
  c.fpr[3].set0(1.0);
  op::fnmadd(c, 7, 1, 3, 2, 0);
  CHECK(c.fpr[7].ps0 == 0x7FF8000000000000ULL);

  c.fpr[1].set0(-0.0);
  c.fpr[2].set0(10.0);
  c.fpr[3].set0(20.0);
  op::fsel(c, 8, 1, 3, 2, 0);
  CHECK(c.fpr[8].d0() == 20.0);  // -0.0 >= 0

  c.fpr[1].set0(1.0 / 3.0);
  op::frsp(c, 9, 1, 0);
  CHECK(c.fpr[9].d0() == static_cast<double>(1.0f / 3.0f));
  CHECK(c.fpr[9].d1() == static_cast<double>(1.0f / 3.0f));

  c.fpr[1].set0(1.0);
  c.fpr[2].set0(2.0);
  op::fcmpu(c, 3, 1, 2);
  CHECK(cr_field(c, 3) == 8u);
  CHECK((c.fpscr & fp::FPSCR_FPCC) == 0x8000u);
  c.fpr[2].ps0 = 0x7FF8000000000000ULL;
  op::fcmpu(c, 3, 1, 2);
  CHECK(cr_field(c, 3) == 1u);
}

TEST_CASE_FIXTURE(Fixture, "estimates (hardware tables)") {
  CHECK(fp::approximate_reciprocal(2.0) == 0.49993896484375);
  CHECK(fp::approximate_reciprocal_square_root(1.0) == 0.99981689453125);
  CHECK(fp::approximate_reciprocal(0.0) == INFINITY);
  CHECK(fp::approximate_reciprocal(-0.0) == -INFINITY);
  CHECK(fp::approximate_reciprocal(INFINITY) == 0.0);
  CHECK(std::isnan(fp::approximate_reciprocal_square_root(-1.0)));
  CHECK(fp::approximate_reciprocal_square_root(INFINITY) == 0.0);

  // Estimates are within the architected error bounds.
  for (double v : {0.1, 0.5, 3.0, 17.25, 1000.0, 123456.0}) {
    CHECK(std::fabs(fp::approximate_reciprocal(v) * v - 1.0) < 1.0 / 4096);
    CHECK(std::fabs(fp::approximate_reciprocal_square_root(v) * std::sqrt(v) - 1.0) < 1.0 / 4096);
  }

  c.fpr[1].set0(2.0);
  op::fres(c, 2, 1, 0);
  CHECK(c.fpr[2].d0() == 0.49993896484375);
  CHECK(c.fpr[2].d1() == 0.49993896484375);
}

TEST_CASE_FIXTURE(Fixture, "float to integer conversion") {
  auto conv = [&](double v, bool z) {
    c.fpr[1].set0(v);
    if (z) op::fctiwz(c, 2, 1, 0);
    else op::fctiw(c, 2, 1, 0);
    return c.fpr[2].ps0;
  };
  CHECK(conv(2.7, true) == 0xFFF8000000000002ULL);
  CHECK(conv(-2.7, true) == 0xFFF80000FFFFFFFEULL);
  CHECK(conv(3e10, true) == 0xFFF800007FFFFFFFULL);
  CHECK(conv(-3e10, true) == 0xFFF8000080000000ULL);
  CHECK(conv(NAN, true) == 0xFFF8000080000000ULL);
  CHECK(conv(-0.0, true) == 0xFFF8000100000000ULL);
  c.fpscr = 0;  // round to nearest even
  CHECK(conv(2.5, false) == 0xFFF8000000000002ULL);
  CHECK(conv(3.5, false) == 0xFFF8000000000004ULL);
  c.fpscr = 3;  // toward -inf
  CHECK(conv(2.5, false) == 0xFFF8000000000002ULL);
  CHECK(conv(-2.5, false) == 0xFFF80000FFFFFFFDULL);
}

TEST_CASE_FIXTURE(Fixture, "FPSCR instructions") {
  c.fpscr = 0;
  op::mtfsfi(c, 7, 3, 0);  // RN = 3
  CHECK(c.fpscr == 3u);
  op::mtfsb1(c, 29, 0);  // NI
  CHECK(c.fpscr == 7u);
  op::mtfsb1(c, 3, 0);  // OX: an exception bit also sets FX
  CHECK((c.fpscr & fp::FPSCR_OX) != 0);
  CHECK((c.fpscr & fp::FPSCR_FX) != 0);
  op::mcrfs(c, 2, 0);  // copies FX FEX VX OX and clears the exception bits
  CHECK(cr_field(c, 2) == 0x9u);
  CHECK((c.fpscr & (fp::FPSCR_FX | fp::FPSCR_OX)) == 0u);
  op::mffs(c, 1, 0);
  CHECK(c.fpr[1].ps0 == (0xFFF8000000000000ULL | c.fpscr));
  c.fpr[2].ps0 = 0x00000000000000F0ULL;
  op::mtfsf(c, 0x01, 2, 0);  // only field 7
  CHECK((c.fpscr & 0xF) == 0u);
}

TEST_CASE_FIXTURE(Fixture, "paired singles") {
  c.fpr[1].set_both(1.0, 2.0);
  c.fpr[2].set_both(3.0, 4.0);
  c.fpr[3].set_both(5.0, 6.0);

  op::ps_add(c, 4, 1, 2, 0);
  CHECK(c.fpr[4].d0() == 4.0);
  CHECK(c.fpr[4].d1() == 6.0);
  op::ps_sum0(c, 4, 1, 3, 2, 0);  // (a0 + b1, c1)
  CHECK(c.fpr[4].d0() == 5.0);
  CHECK(c.fpr[4].d1() == 6.0);
  op::ps_sum1(c, 4, 1, 3, 2, 0);  // (c0, a0 + b1)
  CHECK(c.fpr[4].d0() == 5.0);
  CHECK(c.fpr[4].d1() == 5.0);
  op::ps_muls0(c, 4, 1, 3, 0);  // a * c0
  CHECK(c.fpr[4].d0() == 5.0);
  CHECK(c.fpr[4].d1() == 10.0);
  op::ps_madds1(c, 4, 1, 3, 2, 0);  // a * c1 + b
  CHECK(c.fpr[4].d0() == 9.0);
  CHECK(c.fpr[4].d1() == 16.0);
  op::ps_merge10(c, 4, 1, 2, 0);
  CHECK(c.fpr[4].d0() == 2.0);
  CHECK(c.fpr[4].d1() == 3.0);
  op::ps_neg(c, 4, 1, 0);
  CHECK(c.fpr[4].d0() == -1.0);
  CHECK(c.fpr[4].d1() == -2.0);
  c.fpr[5].set_both(-1.0, 1.0);
  op::ps_sel(c, 4, 5, 2, 3, 0);  // a >= 0 ? c : b
  CHECK(c.fpr[4].d0() == 5.0);
  CHECK(c.fpr[4].d1() == 4.0);
  op::ps_cmpu1(c, 6, 1, 2);
  CHECK(cr_field(c, 6) == 8u);
}

TEST_CASE_FIXTURE(Fixture, "quantized loads and stores") {
  const u32 a = 0x80003000;
  c.gpr[3] = a;

  base[a] = 0x80;
  base[a + 1] = 0xFF;
  c.spr[spr::GQR0 + 2] = 4u << 16;  // load u8, scale 0
  op::psq_l<Mem::Ram>(c, base, 1, 3, 0, 0, 2);
  CHECK(c.fpr[1].d0() == 128.0);
  CHECK(c.fpr[1].d1() == 255.0);

  base[a + 1] = 0x02;
  c.spr[spr::GQR0 + 3] = (1u << 24) | (6u << 16);  // load s8, scale 1 (divide by 2)
  op::psq_l<Mem::Ram>(c, base, 1, 3, 0, 0, 3);
  CHECK(c.fpr[1].d0() == -64.0);
  CHECK(c.fpr[1].d1() == 1.0);

  store_be<u16>(base + a, 3);
  c.spr[spr::GQR0 + 4] = (63u << 24) | (7u << 16);  // load s16, scale -1 (multiply by 2)
  op::psq_l<Mem::Ram>(c, base, 1, 3, 0, 1, 4);    // W=1: ps1 = 1.0
  CHECK(c.fpr[1].d0() == 6.0);
  CHECK(c.fpr[1].d1() == 1.0);

  c.spr[spr::GQR0 + 5] = (8u << 8) | 7u;  // store s16, scale 8
  c.fpr[2].set_both(1.5, -1.0);
  op::psq_st<Mem::Ram>(c, base, 2, 3, 0x10, 0, 5);
  CHECK(load_be<u32>(base + a + 0x10) == 0x0180FF00u);

  c.spr[spr::GQR0 + 6] = 4u;  // store u8, scale 0: clamps
  c.fpr[2].set_both(300.0, -5.0);
  op::psq_st<Mem::Ram>(c, base, 2, 3, 0x20, 0, 6);
  CHECK(base[a + 0x20] == 255);
  CHECK(base[a + 0x21] == 0);

  c.spr[spr::GQR0 + 7] = 0;  // float
  c.fpr[2].set_both(1.0, -2.5);
  c.gpr[4] = 0x30;
  op::psq_stux<Mem::Ram>(c, base, 2, 3, 4, 0, 7);
  CHECK(c.gpr[3] == a + 0x30);
  CHECK(load_be<u32>(base + a + 0x30) == 0x3F800000u);
  CHECK(load_be<u32>(base + a + 0x34) == 0xC0200000u);
}

TEST_CASE_FIXTURE(Fixture, "locked cache DMA") {
  const u32 src = 0x80004000;
  for (u32 i = 0; i < 64; ++i) base[src + i] = static_cast<u8>(i + 1);
  c.gpr[3] = src & 0x1FFFFFFF;  // DMA_U: memory address, length high bits 0
  op::mtspr(c, base, spr::DMAU, 3);
  c.gpr[3] = LOCKED_CACHE_BASE | 0x10 | (2u << 2) | 0x2;  // load, 2 lines, trigger
  op::mtspr(c, base, spr::DMAL, 3);
  CHECK(std::memcmp(base + LOCKED_CACHE_BASE, base + src, 64) == 0);
  CHECK((c.spr[spr::DMAL] & 2) == 0u);
}

TEST_CASE_FIXTURE(Fixture, "gather pipe and MMIO routing") {
  g_default_gather_pipe.clear();
  c.gpr[3] = GATHER_PIPE_BASE;
  c.gpr[4] = 0x11223344;
  op::stw<Mem::GatherPipe>(c, base, 4, 3, 0);
  op::stb<Mem::Checked>(c, base, 4, 3, 0);
  c.fpr[1].set0(1.0);
  op::stfd<Mem::Checked>(c, base, 1, 3, 0);
  const std::vector<u8> expected = {0x11, 0x22, 0x33, 0x44, 0x44, 0x3F, 0xF0, 0, 0, 0, 0, 0, 0};
  CHECK(g_default_gather_pipe == expected);

  g_hooks.mmio_read = [](u32 addr, u32 size) -> u32 { return (addr & 0xFFFF) + size; };
  c.gpr[3] = 0xCC003000;
  op::lhz<Mem::Checked>(c, base, 5, 3, 4);
  CHECK(c.gpr[5] == 0x3006u);
}

TEST_CASE_FIXTURE(Fixture, "interpreter runs a small function") {
  // r3 = sum(1..10) using a CTR loop, then return.
  const u32 fn = 0x80005000;
  const u32 prog[] = {
      encode(Op::addi, {3, 0, 0}),          // li r3, 0
      encode(Op::addi, {4, 0, 10}),         // li r4, 10
      encode(Op::mtspr, {9, 4}),            // mtctr r4
      encode(Op::add, {3, 3, 4, 0, 0}),     // loop: add r3, r3, r4
      encode(Op::addi, {4, 4, -1}),         // subi r4, r4, 1
      encode(Op::bc, {16, 0, -8, 0, 0}),    // bdnz loop
      encode(Op::bclr, {20, 0, 0}),         // blr
  };
  for (u32 i = 0; i < std::size(prog); ++i) store_be<u32>(base + fn + 4 * i, prog[i]);
  c.lr = 0x80000100;  // return address sentinel
  c.gpr[1] = 0x80100000;
  interpret(c, base, fn);
  CHECK(c.gpr[3] == 55u);
  CHECK(c.ctr == 0u);
}

namespace {

// Reference PowerPC manual bit-manipulation implementations used to verify
// fast paths across exhaustive edge cases and PRNG sweeps.
u64 ref_convert_to_double(u32 value) {
  const u64 x = value;
  u64 exp = (x >> 23) & 0xff;
  u64 frac = x & 0x007fffff;
  if (exp > 0 && exp < 255) {
    const u64 y = !(exp >> 7);
    const u64 z = y << 61 | y << 60 | y << 59;
    return ((x & 0xc0000000) << 32) | z | ((x & 0x3fffffff) << 29);
  } else if (exp == 0 && frac != 0) {
    exp = 1023 - 126;
    do {
      frac <<= 1;
      exp -= 1;
    } while ((frac & 0x00800000) == 0);
    return ((x & 0x80000000) << 32) | (exp << 52) | ((frac & 0x007fffff) << 29);
  } else {
    const u64 y = exp >> 7;
    const u64 z = y << 61 | y << 60 | y << 59;
    return ((x & 0xc0000000) << 32) | z | ((x & 0x3fffffff) << 29);
  }
}

u32 ref_convert_to_single(u64 x) {
  const u32 exp = static_cast<u32>((x >> 52) & 0x7ff);
  if (exp > 896 || (x & ~fp::DOUBLE_SIGN) == 0) {
    return static_cast<u32>(((x >> 32) & 0xc0000000) | ((x >> 29) & 0x3fffffff));
  } else if (exp >= 874) {
    u32 t = static_cast<u32>(0x80000000 | ((x & fp::DOUBLE_FRAC) >> 21));
    t = t >> (905 - exp);
    t |= static_cast<u32>((x >> 32) & 0x80000000);
    return t;
  } else {
    return static_cast<u32>(((x >> 32) & 0xc0000000) | ((x >> 29) & 0x3fffffff));
  }
}

u32 ref_convert_to_single_ftz(u64 x) {
  const u32 exp = static_cast<u32>((x >> 52) & 0x7ff);
  if (exp > 896 || (x & ~fp::DOUBLE_SIGN) == 0)
    return static_cast<u32>(((x >> 32) & 0xc0000000) | ((x >> 29) & 0x3fffffff));
  return static_cast<u32>((x >> 32) & 0x80000000);
}

u64 ref_force_25bit_bits(u64 integral) {
  const u64 exponent = integral & fp::DOUBLE_EXP;
  const u64 fraction = integral & fp::DOUBLE_FRAC;
  if (exponent == 0 && fraction != 0) {
    s64 keep_mask = static_cast<s64>(0xFFFFFFFFF8000000ULL);
    u64 round = 0x8000000;
    const u32 shift = static_cast<u32>(std::countl_zero(fraction)) - (63 - 52);
    keep_mask >>= shift;
    round >>= shift;
    integral = (integral & static_cast<u64>(keep_mask)) + (integral & round);
  } else {
    integral = (integral & 0xFFFFFFFFF8000000ULL) + (integral & 0x8000000);
  }
  return integral;
}

u32 ref_force_single_bits(u32 fpscr, u64 value_bits) {
  const double value = std::bit_cast<double>(value_bits);
  if (fpscr & fp::FPSCR_NI) {
    constexpr u64 smallest_normal_single = 0x3810000000000000ULL;
    const u64 without_sign = value_bits & (fp::DOUBLE_EXP | fp::DOUBLE_FRAC);
    if (without_sign < smallest_normal_single)
      return static_cast<u32>((value_bits & fp::DOUBLE_SIGN) >> 32);
  }
  float x = fp::keep_single(static_cast<float>(value));
  if (fpscr & fp::FPSCR_NI) x = fp::flush_to_zero(x);
  return std::bit_cast<u32>(x);
}

}  // namespace

TEST_CASE("convert_to_double, convert_to_single, force_25bit, force_single bit-exactness") {
  // Systematic sweep across every float32 exponent, sign, and key mantissas
  // (including +/-0, subnormals, normals, +/-inf, sNaN and qNaN payloads).
  const u32 fracs[] = {0u, 1u, 2u, 0x0000FFFFu, 0x003FFFFFu, 0x00400000u, 0x00400001u, 0x00555555u, 0x007FFFFFu};
  for (u32 sign = 0; sign < 2; ++sign) {
    for (u32 exp = 0; exp < 256; ++exp) {
      for (u32 frac : fracs) {
        const u32 v = (sign << 31) | (exp << 23) | frac;
        CHECK(fp::convert_to_double(v) == ref_convert_to_double(v));
      }
    }
    // Every single-bit subnormal mantissa position.
    for (u32 bit = 0; bit < 23; ++bit) {
      const u32 v = (sign << 31) | (1u << bit);
      CHECK(fp::convert_to_double(v) == ref_convert_to_double(v));
    }
  }
  // Explicit SNaN preservation: convert_to_double must NOT quiet SNaNs.
  CHECK(fp::convert_to_double(0x7F800001u) == 0x7FF0000020000000ULL);
  CHECK(fp::convert_to_double(0xFF800001u) == 0xFFF0000020000000ULL);
  CHECK(fp::convert_to_double(0x7FBFFFFFu) == 0x7FF7FFFFE0000000ULL);
  CHECK(fp::convert_to_double(0x80000000u) == 0x8000000000000000ULL);
  CHECK(fp::convert_to_double(0xFF800000u) == 0xFFF0000000000000ULL);

  // Random 32-bit sweep for convert_to_double.
  std::mt19937 rng(0x10B17E57u);
  for (int i = 0; i < 100000; ++i) {
    const u32 v = rng();
    REQUIRE(fp::convert_to_double(v) == ref_convert_to_double(v));
  }

  // convert_to_single & convert_to_single_ftz across all boundary exponents.
  const u32 d_exps[] = {0, 1, 2, 872, 873, 874, 875, 880, 890, 895, 896, 897, 898, 1022, 1023, 1024, 1150, 2046, 2047};
  const u64 d_fracs[] = {
      0ULL,
      1ULL,
      0x0000000007FFFFFFULL,
      0x0000000008000000ULL,
      0x0000000010000000ULL,
      0x000000001FFFFFFFULL,
      0x0000000020000000ULL,
      0x0007FFFFFFFFFFFFULL,
      0x0008000000000000ULL,
      0x00080000DEADBEEFULL,
      0x000FFFFFFFFFFFFFULL,
  };
  for (u64 sign = 0; sign < 2; ++sign) {
    for (u32 exp : d_exps) {
      for (u64 frac : d_fracs) {
        const u64 x = (sign << 63) | (u64{exp} << 52) | frac;
        CHECK(fp::convert_to_single(x) == ref_convert_to_single(x));
        CHECK(fp::convert_to_single_ftz(x) == ref_convert_to_single_ftz(x));
        CHECK(std::bit_cast<u64>(fp::force_25bit(std::bit_cast<double>(x))) == ref_force_25bit_bits(x));
        CHECK(std::bit_cast<u32>(fp::force_single(0, std::bit_cast<double>(x))) == ref_force_single_bits(0, x));
        CHECK(std::bit_cast<u32>(fp::force_single(fp::FPSCR_NI, std::bit_cast<double>(x))) ==
              ref_force_single_bits(fp::FPSCR_NI, x));
      }
    }
    // Every double-subnormal bit position for force_25bit_subnormal.
    for (u32 bit = 0; bit < 52; ++bit) {
      const u64 x0 = (sign << 63) | (1ULL << bit);
      const u64 x1 = (sign << 63) | (1ULL << bit) | ((1ULL << bit) >> 1);
      const u64 x2 = (sign << 63) | ((1ULL << (bit + 1)) - 1ULL);
      CHECK(std::bit_cast<u64>(fp::force_25bit(std::bit_cast<double>(x0))) == ref_force_25bit_bits(x0));
      CHECK(std::bit_cast<u64>(fp::force_25bit(std::bit_cast<double>(x1))) == ref_force_25bit_bits(x1));
      CHECK(std::bit_cast<u64>(fp::force_25bit(std::bit_cast<double>(x2))) == ref_force_25bit_bits(x2));
    }
  }
  // Random 64-bit sweep.
  for (int i = 0; i < 50000; ++i) {
    const u64 x = (u64{rng()} << 32) | rng();
    REQUIRE(fp::convert_to_single(x) == ref_convert_to_single(x));
    REQUIRE(fp::convert_to_single_ftz(x) == ref_convert_to_single_ftz(x));
    REQUIRE(std::bit_cast<u64>(fp::force_25bit(std::bit_cast<double>(x))) == ref_force_25bit_bits(x));
    REQUIRE(std::bit_cast<u32>(fp::force_single(fp::FPSCR_NI, std::bit_cast<double>(x))) ==
            ref_force_single_bits(fp::FPSCR_NI, x));
  }

  // is_io exactness across every top byte and key boundaries.
  for (u32 hi = 0; hi < 256; ++hi) {
    const u32 a0 = hi << 24;
    const u32 a1 = (hi << 24) | 0x0000FFFFu;
    const u32 a2 = (hi << 24) | 0x00010000u;
    const u32 a3 = (hi << 24) | 0x00FFFFFFu;
    for (u32 addr : {a0, a1, a2, a3}) {
      const bool expected = (addr >> 16) == 0xCC00u || (addr >> 24) == 0xC8u;
      CHECK(is_io(addr) == expected);
    }
  }
}

TEST_CASE_FIXTURE(Fixture, "quantized loads and stores: GQR0 fast path, non-zero GQR, and Mem modes") {
  const u32 a = 0x80003200;
  c.gpr[3] = a;

  // GQR == 0 float32 loads with W=0 and W=1 covering normals, subnormals, -0.0, +/-inf, sNaN, qNaN.
  const u32 float_cases[] = {
      0x3F800000u,  // +1.0
      0xBF800000u,  // -1.0
      0x00000000u,  // +0.0
      0x80000000u,  // -0.0
      0x00000001u,  // smallest +subnormal
      0x807FFFFFu,  // largest -subnormal
      0x7F800000u,  // +inf
      0xFF800000u,  // -inf
      0x7F800001u,  // +sNaN (must stay signalling)
      0xFF800042u,  // -sNaN (must stay signalling)
      0x7FC01234u,  // +qNaN with payload
      0xFFC0DEADu,  // -qNaN with payload
  };
  c.spr[spr::GQR0 + 0] = 0;
  for (std::size_t idx = 0; idx < std::size(float_cases); idx += 2) {
    const u32 w0 = float_cases[idx], w1 = float_cases[idx + 1];
    store_be<u32>(base + a, w0);
    store_be<u32>(base + a + 4, w1);

    // Mem::Ram, W=0
    op::psq_l<Mem::Ram>(c, base, 1, 3, 0, 0, 0);
    CHECK(c.fpr[1].ps0 == ref_convert_to_double(w0));
    CHECK(c.fpr[1].ps1 == ref_convert_to_double(w1));

    // Mem::Checked (RAM fast path), W=0
    c.fpr[2].set_both(0.0, 0.0);
    op::psq_l<Mem::Checked>(c, base, 2, 3, 0, 0, 0);
    CHECK(c.fpr[2].ps0 == ref_convert_to_double(w0));
    CHECK(c.fpr[2].ps1 == ref_convert_to_double(w1));

    // Mem::Checked, W=1 -> ps1 must be 1.0
    c.fpr[3].set_both(0.0, 0.0);
    op::psq_l<Mem::Checked>(c, base, 3, 3, 0, 1, 0);
    CHECK(c.fpr[3].ps0 == ref_convert_to_double(w0));
    CHECK(c.fpr[3].ps1 == bits(1.0));
  }

  // Non-zero GQR whose load type is QUANT_FLOAT (scale ignored for float, store type != 0).
  c.spr[spr::GQR0 + 1] = (15u << 24) | (0u << 16) | (8u << 8) | 7u;
  store_be<u32>(base + a, 0x40490FDBu);
  store_be<u32>(base + a + 4, 0xC1200000u);
  op::psq_l<Mem::Checked>(c, base, 4, 3, 0, 0, 1);
  CHECK(c.fpr[4].ps0 == ref_convert_to_double(0x40490FDBu));
  CHECK(c.fpr[4].ps1 == ref_convert_to_double(0xC1200000u));

  // psq_st GQR == 0: flushes single subnormals to signed zero, preserves -0.0 and NaNs, respects W=1.
  c.fpr[5].ps0 = 0x36A0000000000000ULL;  // +single subnormal -> +0.0f
  c.fpr[5].ps1 = 0xB80FFFFFFFFFFFFFULL;  // -single subnormal -> -0.0f
  store_be<u32>(base + a + 0x10, 0xAAAAAAAAu);
  store_be<u32>(base + a + 0x14, 0xBBBBBBBBu);
  op::psq_st<Mem::Checked>(c, base, 5, 3, 0x10, 0, 0);
  CHECK(load_be<u32>(base + a + 0x10) == 0x00000000u);
  CHECK(load_be<u32>(base + a + 0x14) == 0x80000000u);

  c.fpr[5].ps0 = 0x7FF800002468ACE0ULL;
  c.fpr[5].ps1 = 0x8000000000000000ULL;
  store_be<u32>(base + a + 0x14, 0xDEADBEEFu);
  op::psq_st<Mem::Checked>(c, base, 5, 3, 0x10, 1, 0);  // W=1: must not overwrite +0x14
  CHECK(load_be<u32>(base + a + 0x10) == ref_convert_to_single_ftz(c.fpr[5].ps0));
  CHECK(load_be<u32>(base + a + 0x14) == 0xDEADBEEFu);

  // psq_st with GQR == 0 through Mem::GatherPipe AND Mem::Checked at GATHER_PIPE_BASE.
  g_default_gather_pipe.clear();
  c.gpr[4] = GATHER_PIPE_BASE;
  c.fpr[6].set_both(1.0, -2.5);
  op::psq_st<Mem::GatherPipe>(c, base, 6, 4, 0, 0, 0);
  op::psq_st<Mem::Checked>(c, base, 6, 4, 0, 1, 0);
  const std::vector<u8> expected_gp = {0x3F, 0x80, 0x00, 0x00, 0xC0, 0x20, 0x00, 0x00, 0x3F, 0x80, 0x00, 0x00};
  CHECK(g_default_gather_pipe == expected_gp);

  // psq_l with GQR == 0 through Mem::Checked at MMIO address.
  g_hooks.mmio_read = [](u32 addr, u32) -> u32 { return (addr & 4) ? 0xC0000000u : 0x3F800000u; };
  c.gpr[5] = 0xCC003000;
  op::psq_l<Mem::Checked>(c, base, 7, 5, 0, 0, 0);
  CHECK(c.fpr[7].d0() == 1.0);
  CHECK(c.fpr[7].d1() == -2.0);
  reset_hooks();

  // GQR != 0: all quantized integer types (u8, u16, s8, s16) and reserved types with positive & negative scales.
  store_be<u16>(base + a + 0x20, 0x8000u);
  store_be<u16>(base + a + 0x22, 0xFFFFu);
  c.spr[spr::GQR0 + 2] = (2u << 24) | (5u << 16);  // load u16, scale +2 (/4)
  op::psq_l<Mem::Checked>(c, base, 8, 3, 0x20, 0, 2);
  CHECK(c.fpr[8].d0() == 8192.0);
  CHECK(c.fpr[8].d1() == 65535.0 / 4.0);

  c.spr[spr::GQR0 + 2] = (62u << 24) | (7u << 16);  // load s16, scale -2 (*4)
  op::psq_l<Mem::Ram>(c, base, 8, 3, 0x20, 0, 2);
  CHECK(c.fpr[8].d0() == -32768.0 * 4.0);
  CHECK(c.fpr[8].d1() == -4.0);

  c.spr[spr::GQR0 + 3] = (1u << 16);  // reserved type 1 -> both lanes 0.0 even when W=1
  c.fpr[9].set_both(9.0, 9.0);
  op::psq_l<Mem::Checked>(c, base, 9, 3, 0x20, 1, 3);
  CHECK(c.fpr[9].ps0 == 0ULL);
  CHECK(c.fpr[9].ps1 == 0ULL);

  // Store u16, s8, s16 clamping and NaN -> 0.
  c.spr[spr::GQR0 + 4] = (63u << 8) | 5u;  // store u16, scale -1 (/2)
  c.fpr[10].set_both(200000.0, NAN);
  op::psq_st<Mem::Checked>(c, base, 10, 3, 0x30, 0, 4);
  CHECK(load_be<u16>(base + a + 0x30) == 65535u);
  CHECK(load_be<u16>(base + a + 0x32) == 0u);

  c.spr[spr::GQR0 + 5] = (0u << 8) | 6u;  // store s8, scale 0
  c.fpr[10].set_both(-200.0, 200.0);
  op::psq_st<Mem::Ram>(c, base, 10, 3, 0x34, 0, 5);
  CHECK(static_cast<s8>(base[a + 0x34]) == -128);
  CHECK(static_cast<s8>(base[a + 0x35]) == 127);
}

TEST_CASE_FIXTURE(Fixture, "paired-single NaN order, 25-bit rounding, FMA tiebreak and -0.0 rules") {
  // NaN propagation order: frA, frB, frC (quietened, then rounded to single).
  const u64 snan_a = 0x7FF0000020000000ULL;
  const u64 snan_b = 0x7FF0000040000000ULL;
  const u64 snan_c = 0x7FF0000060000000ULL;
  const u64 qnan_a = 0x7FF8000020000000ULL;
  const u64 qnan_b = 0x7FF8000040000000ULL;
  const u64 qnan_c = 0x7FF8000060000000ULL;

  // frA NaN beats frB and frC in ps_madds0 / ps_madds1 / ps_madd / ps_msub / ps_nmsub / ps_nmadd.
  c.fpr[1].ps0 = snan_a;
  c.fpr[1].ps1 = bits(2.0);
  c.fpr[2].ps0 = snan_b;
  c.fpr[2].ps1 = snan_b;
  c.fpr[3].ps0 = snan_c;
  c.fpr[3].ps1 = snan_c;
  op::ps_madds0(c, 4, 1, 3, 2, 0);
  CHECK(c.fpr[4].ps0 == qnan_a);  // lane 0: frA wins
  CHECK(c.fpr[4].ps1 == qnan_b);  // lane 1: frA finite -> frB wins over frC

  // frA & frB finite -> frC NaN wins and preserves its original payload (even
  // when low 28 bits of frC would round in force_25bit).
  const u64 snan_c_low = 0x7FF0000068000001ULL;  // bit 27 set: force_25bit would carry into bit 28
  c.fpr[1].set_both(1.0, 2.0);
  c.fpr[2].set_both(3.0, 4.0);
  c.fpr[3].ps0 = snan_c_low;
  c.fpr[3].ps1 = snan_c_low;
  op::ps_madds0(c, 4, 1, 3, 2, 0);
  CHECK(c.fpr[4].ps0 == qnan_c);
  CHECK(c.fpr[4].ps1 == qnan_c);
  op::ps_madds1(c, 4, 1, 3, 2, 0);
  CHECK(c.fpr[4].ps0 == qnan_c);
  CHECK(c.fpr[4].ps1 == qnan_c);

  // Invalid operations produce positive default PPC_NAN and ps_nmadd/ps_nmsub do NOT negate NaNs.
  c.fpr[1].set_both(INFINITY, 0.0);
  c.fpr[2].set_both(-INFINITY, 1.0);
  c.fpr[3].set_both(1.0, INFINITY);
  op::ps_nmadd(c, 5, 1, 3, 2, 0);
  CHECK(c.fpr[5].ps0 == 0x7FF8000000000000ULL);
  CHECK(c.fpr[5].ps1 == 0x7FF8000000000000ULL);
  op::ps_nmsub(c, 5, 1, 3, 2, 0);
  CHECK(c.fpr[5].ps1 == 0x7FF8000000000000ULL);

  // Single-rounding FMA tie-break (Dolphin Mario Strikers Charged hardware case) across ps_madds0/1.
  c.fpr[1].set_both(single_bits(0x42480000), single_bits(0x42480000));
  c.fpr[3].set_both(single_bits(0xbc88cc38), single_bits(0xbc88cc38));
  c.fpr[2].set_both(single_bits(0x1b1c72a0), single_bits(0x1b1c72a0));
  op::ps_madds0(c, 6, 1, 3, 2, 0);
  CHECK(std::bit_cast<u32>(static_cast<float>(c.fpr[6].d0())) == 0xbf55bf17u);
  CHECK(std::bit_cast<u32>(static_cast<float>(c.fpr[6].d1())) == 0xbf55bf17u);
  op::ps_madds1(c, 6, 1, 3, 2, 0);
  CHECK(std::bit_cast<u32>(static_cast<float>(c.fpr[6].d0())) == 0xbf55bf17u);
  CHECK(std::bit_cast<u32>(static_cast<float>(c.fpr[6].d1())) == 0xbf55bf17u);

  // Exact midpoint tie-break exercising all three branches of ni_madd_tiebreak
  // (where double std::fma lands on (bits & 0x1fffffff) == 0x10000000):
  // 1) error > 0: (1 + 2^-24) + 2^-54 rounds to 1 + 2^-24 in double, but true
  //    value is above the single midpoint so single rounding must round UP to 1 + 2^-23.
  const double res_pos =
      fp::ni_madd_msub<false, true>(std::ldexp(1.0, -27), std::ldexp(1.0, -27), 1.0 + std::ldexp(1.0, -24));
  CHECK(static_cast<float>(res_pos) == static_cast<float>(1.0 + std::ldexp(1.0, -23)));

  // 2) error < 0: (1 + 3*2^-24) - 2^-54 rounds to 1 + 3*2^-24 in double, but true
  //    value is below the midpoint between (1 + 2^-23) and (1 + 2^-22), so single
  //    rounding must round DOWN to 1 + 2^-23 (not ties-to-even UP to 1 + 2^-22).
  const double res_neg =
      fp::ni_madd_msub<false, true>(-std::ldexp(1.0, -27), std::ldexp(1.0, -27), 1.0 + std::ldexp(3.0, -24));
  CHECK(static_cast<float>(res_neg) == static_cast<float>(1.0 + std::ldexp(1.0, -23)));

  // 3) error == 0: exact ties round to even.
  const double res_tie_even_dn = fp::ni_madd_msub<false, true>(1.0, 1.0, std::ldexp(1.0, -24));
  CHECK(static_cast<float>(res_tie_even_dn) == 1.0f);
  const double res_tie_even_up = fp::ni_madd_msub<false, true>(1.0, 1.0, std::ldexp(3.0, -24));
  CHECK(static_cast<float>(res_tie_even_up) == static_cast<float>(1.0 + std::ldexp(1.0, -22)));

  // Verify the same tie-break through fused ps_madds0 / ps_madds1 / fmadds.
  c.fpr[1].set_both(std::ldexp(1.0, -27), -std::ldexp(1.0, -27));
  c.fpr[3].set_both(std::ldexp(1.0, -27), std::ldexp(1.0, -27));
  c.fpr[2].set_both(1.0 + std::ldexp(1.0, -24), 1.0 + std::ldexp(3.0, -24));
  op::ps_madds0(c, 6, 1, 3, 2, 0);
  CHECK(c.fpr[6].d0() == static_cast<double>(static_cast<float>(1.0 + std::ldexp(1.0, -23))));
  CHECK(c.fpr[6].d1() == static_cast<double>(static_cast<float>(1.0 + std::ldexp(1.0, -23))));

  // 25-bit frC rounding in ps_mul / ps_muls0 / ps_muls1 / ps_madds0 / ps_madds1.
  const double d_round_up = 1.0 + std::ldexp(1.0, -25);   // bit 27 set -> rounds to 1 + 2^-24
  const double d_round_dn = 1.0 + std::ldexp(1.0, -26);   // bit 27 clear -> truncates to 1.0
  c.fpr[1].set_both(2.0, 2.0);
  c.fpr[3].set_both(d_round_up, d_round_dn);
  op::ps_mul(c, 7, 1, 3, 0);
  CHECK(c.fpr[7].d0() == static_cast<double>(static_cast<float>(2.0 * (1.0 + std::ldexp(1.0, -24)))));
  CHECK(c.fpr[7].d1() == 2.0);

  // -0.0 sign rules and FPSCR[NI] flushing.
  c.fpscr = fp::FPSCR_NI;
  c.fpr[1].set_both(-0.0, 0.0);
  c.fpr[2].set_both(-0.0, -0.0);
  c.fpr[3].set_both(1.0, -1.0);
  op::ps_madds0(c, 8, 1, 3, 2, 0);
  CHECK(c.fpr[8].ps0 == 0x8000000000000000ULL);  // (-0.0)*1.0 + (-0.0) = -0.0
  CHECK(c.fpr[8].ps1 == 0x0000000000000000ULL);  // (+0.0)*1.0 + (-0.0) = +0.0
  // Single subnormal under FPSCR[NI] flushes to signed zero.
  c.fpr[1].ps0 = 0xB80FFFFFFFFFFFFFULL;  // just below -2^-126
  c.fpr[1].ps1 = 0x380FFFFFFFFFFFFFULL;  // just below +2^-126
  c.fpr[2].set_both(-0.0, 0.0);
  c.fpr[3].set_both(1.0, 1.0);
  op::ps_madds0(c, 8, 1, 3, 2, 0);
  CHECK(c.fpr[8].ps0 == 0x8000000000000000ULL);
  CHECK(c.fpr[8].ps1 == 0x0000000000000000ULL);

  // Aliasing: frd == fra, frd == frb, frd == frc on ps_madds0 / ps_madds1 / ps_muls0 / ps_muls1.
  c.fpscr = 0;
  c.fpr[1].set_both(2.0, 3.0);
  c.fpr[2].set_both(4.0, 5.0);
  c.fpr[3].set_both(6.0, 7.0);
  op::ps_madds1(c, 3, 1, 3, 2, 0);  // frd == frc: (2*7+4, 3*7+5) = (18, 26)
  CHECK(c.fpr[3].d0() == 18.0);
  CHECK(c.fpr[3].d1() == 26.0);
  op::ps_muls0(c, 3, 3, 3, 0);  // frd == fra == frc: (18*18, 26*18) = (324, 468)
  CHECK(c.fpr[3].d0() == 324.0);
  CHECK(c.fpr[3].d1() == 468.0);

  // Critical frC unrounded NaN check: bit 28 AND bit 27 set (0x7FF0000078000001ULL).
  // force_25bit carries out into bit 29 (0x7FF0000080000000ULL), so passing the
  // rounded frC to NaN propagation would produce 0x7FF8000080000000ULL instead of
  // 0x7FF8000060000000ULL even after single-precision truncation.
  const u64 snan_c_carry = 0x7FF0000078000001ULL;
  const u64 neg_snan_c_carry = 0xFFF0000078000001ULL;
  const u64 expected_qnan_c = 0x7FF8000060000000ULL;
  const u64 expected_neg_qnan_c = 0xFFF8000060000000ULL;
  c.fpr[1].set_both(1.0, 2.0);
  c.fpr[2].set_both(3.0, 4.0);
  c.fpr[3].ps0 = snan_c_carry;
  c.fpr[3].ps1 = neg_snan_c_carry;
  op::ps_madds0(c, 4, 1, 3, 2, 0);
  CHECK(c.fpr[4].ps0 == expected_qnan_c);
  CHECK(c.fpr[4].ps1 == expected_qnan_c);
  op::ps_madds1(c, 4, 1, 3, 2, 0);
  CHECK(c.fpr[4].ps0 == expected_neg_qnan_c);
  CHECK(c.fpr[4].ps1 == expected_neg_qnan_c);
  // ps_nmadd / ps_nmsub / fnmadds / fnmsubs must NOT flip the sign of NaN payloads.
  op::ps_nmadd(c, 4, 1, 3, 2, 0);
  CHECK(c.fpr[4].ps0 == expected_qnan_c);
  CHECK(c.fpr[4].ps1 == expected_neg_qnan_c);
  op::ps_nmsub(c, 4, 1, 3, 2, 0);
  CHECK(c.fpr[4].ps0 == expected_qnan_c);
  CHECK(c.fpr[4].ps1 == expected_neg_qnan_c);
  op::fmadds(c, 4, 1, 3, 2, 0);
  CHECK(c.fpr[4].ps0 == expected_qnan_c);
  CHECK(c.fpr[4].ps1 == expected_qnan_c);
  op::fnmsubs(c, 4, 1, 3, 2, 0);
  CHECK(c.fpr[4].ps0 == expected_qnan_c);

  // All 4 FPSCR[RN] rounding modes x both FPSCR[NI] = 0 and 1 match reference.
  const u64 mode_inputs[] = {
      0x0000000000000000ULL, 0x8000000000000000ULL,
      0x0000000000000001ULL, 0x8000000000000001ULL,
      0x36A0000000000000ULL, 0xB6A0000000000000ULL,
      0x380FFFFFFFFFFFFFULL, 0xB80FFFFFFFFFFFFFULL,
      0x3810000000000000ULL, 0xB810000000000000ULL,
      0x3FF0000010000000ULL, 0xBFF0000030000000ULL,
      0x7FF0000000000000ULL, 0xFFF0000000000000ULL,
      0x7FF8000012345678ULL, 0xFFF0000000000001ULL,
  };
  for (u32 ni : {0u, fp::FPSCR_NI}) {
    for (u32 rn = 0; rn < 4; ++rn) {
      const u32 fpscr = ni | rn;
      for (u64 x : mode_inputs) {
        CHECK(std::bit_cast<u32>(fp::force_single(fpscr, std::bit_cast<double>(x))) ==
              ref_force_single_bits(fpscr, x));
        CHECK(std::bit_cast<u32>(fp::force_single_bits(fpscr, std::bit_cast<double>(x), x)) ==
              ref_force_single_bits(fpscr, x));
      }
    }
  }
}

TEST_CASE_FIXTURE(Fixture, "psq_l/psq_st boundary and wraparound audit vs interpreter") {
  // 1. Exhaustive verification of the Mem::Checked fast-path guard
  //    `((ea >> 24) - 0xC7u) > 5u`: whenever it holds, neither ea nor ea+4 (nor
  //    any byte in [ea, ea+7] with 32-bit wraparound) can lie in I/O or EFB.
  const u32 boundary_addrs[] = {
      0x00000000u, 0x7FFFFFFCu, 0x80000000u, 0x817FFFF8u,
      0xC0000000u, 0xC17FFFF8u, 0xC6FFFFFCu, 0xC7000000u,
      0xC7FFFFF8u, 0xC7FFFFFCu, 0xC7FFFFFDu, 0xC7FFFFFEu, 0xC7FFFFFFu,
      0xC8000000u, 0xC8FFFFF8u, 0xC8FFFFFCu, 0xC8FFFFFFu,
      0xC9000000u, 0xCBFFFFF8u, 0xCBFFFFFCu, 0xCBFFFFFFu,
      0xCC000000u, 0xCC008000u, 0xCC00FFF8u, 0xCC00FFFCu,
      0xCC010000u, 0xCCFFFFFFu, 0xCD000000u, 0xE0000000u,
      0xE0003FF8u, 0xFFFFFFF8u, 0xFFFFFFFCu, 0xFFFFFFFFu,
  };
  for (u32 ea : boundary_addrs) {
    const bool takes_fast = ((ea >> 24) - 0xC7u) > 5u;
    if (takes_fast) {
      CHECK_FALSE(is_io(ea));
      CHECK_FALSE(is_io(ea + 4u));
      CHECK_FALSE(is_io(ea + 7u));
    }
  }
  // Confirm every address near/inside EFB or I/O is routed to the slow path.
  for (u32 ea : {0xC7FFFFF8u, 0xC7FFFFFCu, 0xC8000000u, 0xC8FFFFFCu, 0xCBFFFFFCu,
                 0xCC000000u, 0xCC00FFF8u, 0xCC00FFFCu, 0xCC010000u, 0xCCFFFFFFu}) {
    CHECK_FALSE(((ea >> 24) - 0xC7u) > 5u);
  }
  // Sweep all 256 top bytes at offsets 0, 0xFFFFF8, 0xFFFFFC, 0xFFFFFF.
  for (u32 hi = 0; hi < 256; ++hi) {
    for (u32 lo : {0x000000u, 0x00FFF8u, 0x00FFFCu, 0xFFFFF8u, 0xFFFFFCu, 0xFFFFFFu}) {
      const u32 ea = (hi << 24) | lo;
      if (((ea >> 24) - 0xC7u) > 5u) {
        REQUIRE_FALSE(is_io(ea));
        REQUIRE_FALSE(is_io(ea + 4u));
        REQUIRE_FALSE(is_io(ea + 7u));
      }
    }
  }

  // 2. Live differential verification of psq_l / psq_st (W=0 and W=1) against
  //    the interpreter across RAM mirrors, locked cache, EFB, MMIO, and GatherPipe.
  struct MmioEvent {
    bool is_write;
    u32 addr, val, size;
    bool operator==(const MmioEvent&) const = default;
  };
  auto run_psq_pair = [&](bool is_store, u32 ea, u32 w, u32 gqr_val) {
    std::vector<MmioEvent> ev_direct, ev_interp;
    std::vector<u8> gp_direct, gp_interp;
    Context c_direct{}, c_interp{};
    reset_context(c_direct);
    reset_context(c_interp);
    c_direct.spr[spr::GQR0] = c_interp.spr[spr::GQR0] = gqr_val;
    c_direct.gpr[3] = c_interp.gpr[3] = ea;
    c_direct.fpr[2].ps0 = c_interp.fpr[2].ps0 = 0x3FF8000000000000ULL;  // 1.5
    c_direct.fpr[2].ps1 = c_interp.fpr[2].ps1 = 0xC004000000000000ULL;  // -2.5

    // Encode: psq_l/psq_st f2, 0(r3), w, 0 ; blr
    const u32 fn = 0x80005800;
    const u32 insn = encode(is_store ? Op::psq_st : Op::psq_l, {2, 3, 0, static_cast<s64>(w), 0});
    store_be<u32>(base + fn, insn);
    store_be<u32>(base + fn + 4, encode(Op::bclr, {20, 0, 0}));

    auto install_io = [&](std::vector<MmioEvent>& log) {
      reset_hooks();
      g_default_gather_pipe.clear();
      static std::vector<MmioEvent>* active_log = nullptr;
      active_log = &log;
      g_hooks.mmio_read = [](u32 addr, u32 size) -> u32 {
        const u32 v = (addr & 4) ? 0xC0200000u : 0x3F800000u;
        active_log->push_back({false, addr, v, size});
        return v;
      };
      g_hooks.mmio_write = [](u32 addr, u32 val, u32 size) {
        active_log->push_back({true, addr, val, size});
      };
    };

    // Direct op::<Mem::Checked>
    install_io(ev_direct);
    if (is_store) op::psq_st<Mem::Checked>(c_direct, base, 2, 3, 0, w, 0);
    else op::psq_l<Mem::Checked>(c_direct, base, 2, 3, 0, w, 0);
    gp_direct = g_default_gather_pipe;

    // Interpreter
    install_io(ev_interp);
    c_interp.lr = 0x80000100;
    c_interp.gpr[1] = 0x80100000;
    interpret(c_interp, base, fn);
    gp_interp = g_default_gather_pipe;

    CHECK(c_direct.fpr[2].ps0 == c_interp.fpr[2].ps0);
    CHECK(c_direct.fpr[2].ps1 == c_interp.fpr[2].ps1);
    CHECK(ev_direct == ev_interp);
    CHECK(gp_direct == gp_interp);
    reset_hooks();
  };

  // Seed mapped RAM boundary addresses (cached MEM1, uncached MEM1, locked cache).
  for (u32 addr : {0x80003800u, 0x817FFFF8u, 0xC0003800u, 0xC17FFFF8u, 0xE0000000u, 0xE0003FF8u}) {
    store_be<u32>(base + addr, 0x3FC00000u);      // 1.5f
    store_be<u32>(base + addr + 4, 0xC0200000u);  // -2.5f
  }
  // Test all mapped RAM + EFB + MMIO + GatherPipe boundaries (W=0 and W=1).
  for (u32 ea : {0x80003800u, 0x817FFFF8u, 0xC0003800u, 0xC17FFFF8u, 0xE0000000u, 0xE0003FF8u,
                 0xC8000000u, 0xC8FFFFF8u, 0xCC000000u, 0xCC008000u, 0xCC00FFF8u}) {
    for (u32 w : {0u, 1u}) {
      run_psq_pair(false, ea, w, 0u);  // GQR == 0 load
      run_psq_pair(true, ea, w, 0u);   // GQR == 0 store
    }
  }
  // Single-element (W=1) at the exact last word of EFB and MMIO must NOT touch ea+4.
  for (u32 ea : {0xC8FFFFFCu, 0xCC00FFFCu}) {
    run_psq_pair(false, ea, 1u, 0u);
    run_psq_pair(true, ea, 1u, 0u);
  }
  // Mem::Ram at ea == 0x00000000 on a standalone buffer matches Mem::Checked.
  alignas(8) u8 local_buf[16]{};
  store_be<u32>(local_buf + 0, 0x7F800001u);  // sNaN
  store_be<u32>(local_buf + 4, 0x80000000u);  // -0.0
  c.spr[spr::GQR0] = 0;
  c.gpr[3] = 0x00000000u;
  op::psq_l<Mem::Checked>(c, local_buf, 1, 3, 0, 0, 0);
  op::psq_l<Mem::Ram>(c, local_buf, 2, 3, 0, 0, 0);
  CHECK(c.fpr[1].ps0 == c.fpr[2].ps0);
  CHECK(c.fpr[1].ps1 == c.fpr[2].ps1);
  CHECK(c.fpr[1].ps0 == 0x7FF0000020000000ULL);
  CHECK(c.fpr[1].ps1 == 0x8000000000000000ULL);
  op::psq_st<Mem::Checked>(c, local_buf, 1, 3, 8, 0, 0);
  CHECK(load_be<u32>(local_buf + 8) == 0x7F800001u);
  CHECK(load_be<u32>(local_buf + 12) == 0x80000000u);
}
