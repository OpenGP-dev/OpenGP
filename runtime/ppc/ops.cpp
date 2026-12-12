// SPDX-License-Identifier: GPL-3.0-or-later

#include "ppc/ops.h"

namespace ppc {

void reset_context(Context& ctx) {
  std::memset(&ctx, 0, sizeof(ctx));
  ctx.spr[spr::PVR] = GEKKO_PVR;
  // What the IPL leaves behind: paired singles, quantized load/store and the
  // write-gather pipe enabled; translation and FP enabled in the MSR.
  ctx.spr[spr::HID2] = HID2_LSQE | HID2_WPE | HID2_PSE;
  ctx.spr[spr::WPAR] = GATHER_PIPE_BASE & 0x1FFFFFFF;
  ctx.msr = 0x00002032;  // FP | IR | DR
}

namespace op {

namespace detail {

template <Mem K>
void quantized_load_slow(Context& c, u8* base, u32 ea, u32 frd, u32 w, u32 gqr) {
  const u32 type = (gqr >> 16) & 7;
  const u32 scale = (gqr >> 24) & 0x3F;
  double ps0 = 0.0, ps1 = 1.0;
  auto deq = [&](float v) { return static_cast<double>(v * fp::dequantize_table[scale]); };
  switch (type) {
    case QUANT_U8:
      ps0 = deq(static_cast<float>(read<K, u8>(base, ea)));
      if (!w) ps1 = deq(static_cast<float>(read<K, u8>(base, ea + 1)));
      break;
    case QUANT_U16:
      ps0 = deq(static_cast<float>(read<K, u16>(base, ea)));
      if (!w) ps1 = deq(static_cast<float>(read<K, u16>(base, ea + 2)));
      break;
    case QUANT_S8:
      ps0 = deq(static_cast<float>(static_cast<s8>(read<K, u8>(base, ea))));
      if (!w) ps1 = deq(static_cast<float>(static_cast<s8>(read<K, u8>(base, ea + 1))));
      break;
    case QUANT_S16:
      ps0 = deq(static_cast<float>(static_cast<s16>(read<K, u16>(base, ea))));
      if (!w) ps1 = deq(static_cast<float>(static_cast<s16>(read<K, u16>(base, ea + 2))));
      break;
    default:  // reserved types
      ps0 = 0.0;
      ps1 = 0.0;
      break;
  }
  c.fpr[frd].set_both(ps0, ps1);
}

template <Mem K>
void quantized_store_slow(Context& c, u8* base, u32 ea, u32 frs, u32 w, u32 gqr) {
  const u32 type = gqr & 7;
  const u32 scale = (gqr >> 8) & 0x3F;
  const double ps0 = c.fpr[frs].d0(), ps1 = c.fpr[frs].d1();
  switch (type) {
    case QUANT_U8:
      write<K, u8>(base, ea, scale_and_clamp<u8>(ps0, scale));
      if (!w) write<K, u8>(base, ea + 1, scale_and_clamp<u8>(ps1, scale));
      break;
    case QUANT_U16:
      write<K, u16>(base, ea, scale_and_clamp<u16>(ps0, scale));
      if (!w) write<K, u16>(base, ea + 2, scale_and_clamp<u16>(ps1, scale));
      break;
    case QUANT_S8:
      write<K, u8>(base, ea, static_cast<u8>(scale_and_clamp<s8>(ps0, scale)));
      if (!w) write<K, u8>(base, ea + 1, static_cast<u8>(scale_and_clamp<s8>(ps1, scale)));
      break;
    case QUANT_S16:
      write<K, u16>(base, ea, static_cast<u16>(scale_and_clamp<s16>(ps0, scale)));
      if (!w) write<K, u16>(base, ea + 2, static_cast<u16>(scale_and_clamp<s16>(ps1, scale)));
      break;
    default:
      break;
  }
}

template void quantized_load_slow<Mem::Ram>(Context&, u8*, u32, u32, u32, u32);
template void quantized_load_slow<Mem::Mmio>(Context&, u8*, u32, u32, u32, u32);
template void quantized_load_slow<Mem::GatherPipe>(Context&, u8*, u32, u32, u32, u32);
template void quantized_load_slow<Mem::Checked>(Context&, u8*, u32, u32, u32, u32);
template void quantized_store_slow<Mem::Ram>(Context&, u8*, u32, u32, u32, u32);
template void quantized_store_slow<Mem::Mmio>(Context&, u8*, u32, u32, u32, u32);
template void quantized_store_slow<Mem::GatherPipe>(Context&, u8*, u32, u32, u32, u32);
template void quantized_store_slow<Mem::Checked>(Context&, u8*, u32, u32, u32, u32);

void convert_to_integer_slow(Context& c, u32 frd, u32 frb, u32 rounding) {
  const double b = d0(c, frb);
  double rounded;
  switch (rounding) {
    case 0: {  // nearest, ties to even (host is in round-to-nearest)
      const double int_precision = std::copysign(4503599627370496.0, b);
      rounded = (b + int_precision) - int_precision;
      break;
    }
    case 1: rounded = std::trunc(b); break;
    case 2: rounded = std::ceil(b); break;
    default: rounded = std::floor(b); break;
  }
  u32 value;
  if (std::isnan(b)) value = 0x80000000u;
  else if (rounded >= static_cast<double>(0x80000000u)) value = 0x7FFFFFFFu;
  else if (rounded < -static_cast<double>(0x80000000u)) value = 0x80000000u;
  else value = static_cast<u32>(static_cast<s32>(rounded));
  // Upper word is 0xFFF80000 (0xFFF80001 for -0.0), per hardware tests.
  u64 result = 0xFFF8000000000000ULL | value;
  if (value == 0 && std::signbit(b)) result |= 0x100000000ULL;
  c.fpr[frd].ps0 = result;
}

}  // namespace detail

// Locked cache <-> memory DMA, triggered by setting DMA_L[T]. Completes
// instantly (as in Dolphin).
void locked_cache_dma(Context& c, u8* base) {
  const u32 dmau = c.spr[spr::DMAU];
  const u32 dmal = c.spr[spr::DMAL];
  const u32 mem_addr = (dmau & ~31u) & 0x1FFFFFFF;  // physical
  const u32 lc_addr = (dmal & ~31u) & (LOCKED_CACHE_SIZE - 1);
  u32 lines = ((dmau & 31) << 2) | ((dmal >> 2) & 3);
  if (lines == 0) lines = 128;
  const u32 bytes = lines * 32;

  u8* ram = base + (MEM1_CACHED | mem_addr);
  u8* lc = base + LOCKED_CACHE_BASE + lc_addr;
  const u32 lc_room = LOCKED_CACHE_SIZE - lc_addr;
  const u32 n = bytes < lc_room ? bytes : lc_room;
  if (dmal & 0x10)
    std::memcpy(lc, ram, n);  // load: memory -> locked cache
  else
    std::memcpy(ram, lc, n);  // store: locked cache -> memory
  c.spr[spr::DMAL] &= ~2u;    // clear T
}

}  // namespace op
}  // namespace ppc
