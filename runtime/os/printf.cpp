// SPDX-License-Identifier: GPL-3.0-or-later

#include "os/printf.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>

#include "ppc/memory.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#elif defined(OPENGP_HAVE_ICONV)
#include <iconv.h>
#endif

namespace os {

namespace {

// In MEM1 as mapped (48 MiB for GP 2, 24 MiB for GP): through the cached or
// the uncached view.
bool readable(u32 addr, u32 bytes = 1) {
  const u64 size = ppc::g_mem1_size ? ppc::g_mem1_size : 24u << 20;
  return u64{addr - 0x80000000u} + bytes <= size || u64{addr - 0xC0000000u} + bytes <= size;
}

}  // namespace

std::string read_guest_string(const u8* base, u32 addr, std::size_t max) {
  std::string s;
  while (s.size() < max && readable(addr)) {
    const char ch = static_cast<char>(base[addr]);
    if (!ch) break;
    s += ch;
    ++addr;
  }
  return s;
}

std::string format_guest(const ppc::Context& ctx, const u8* base, u32 fmt_addr, u32 first_gpr) {
  const std::string fmt = read_guest_string(base, fmt_addr);
  u32 next_gpr = first_gpr, next_fpr = 1;
  u32 stack = ctx.gpr[1] + 8;
  auto next_int = [&]() -> u32 {
    if (next_gpr <= 10) return ctx.gpr[next_gpr++];
    const u32 v = readable(stack, 4) ? ppc::load_be<u32>(base + stack) : 0;
    stack += 4;
    return v;
  };
  auto next_double = [&]() -> double {
    if (next_fpr <= 8) return ctx.fpr[next_fpr++].d0();
    stack = (stack + 7) & ~7u;
    const u64 v = readable(stack, 8) ? ppc::load_be<u64>(base + stack) : 0;
    stack += 8;
    return std::bit_cast<double>(v);
  };

  std::string out;
  for (std::size_t i = 0; i < fmt.size(); ++i) {
    if (fmt[i] != '%') {
      out += fmt[i];
      continue;
    }
    std::string spec = "%";
    ++i;
    while (i < fmt.size() && std::strchr("-+ #0123456789.", fmt[i])) spec += fmt[i++];
    bool long_long = false;
    while (i < fmt.size() && std::strchr("hlLqjzt", fmt[i])) {
      if (fmt[i] == 'l' && i + 1 < fmt.size() && fmt[i + 1] == 'l') long_long = true;
      ++i;
    }
    if (i >= fmt.size()) break;
    const char conv = fmt[i];
    char buf[512];
    switch (conv) {
      case 'd':
      case 'i':
        if (long_long) {
          next_gpr += (next_gpr & 1) == 0 ? 1 : 0;  // 64-bit values use an odd/even register pair
          const u64 hi = next_int(), lo = next_int();
          std::snprintf(buf, sizeof(buf), (spec + "lld").c_str(), static_cast<long long>((hi << 32) | lo));
        } else {
          std::snprintf(buf, sizeof(buf), (spec + "d").c_str(), static_cast<int>(next_int()));
        }
        break;
      case 'u':
      case 'x':
      case 'X':
      case 'o':
        if (long_long) {
          next_gpr += (next_gpr & 1) == 0 ? 1 : 0;
          const u64 hi = next_int(), lo = next_int();
          std::snprintf(buf, sizeof(buf), (spec + "ll" + conv).c_str(), static_cast<unsigned long long>((hi << 32) | lo));
        } else {
          std::snprintf(buf, sizeof(buf), (spec + conv).c_str(), next_int());
        }
        break;
      case 'c': std::snprintf(buf, sizeof(buf), (spec + "c").c_str(), static_cast<int>(next_int())); break;
      case 'p': std::snprintf(buf, sizeof(buf), "0x%08X", next_int()); break;
      case 's':
        std::snprintf(buf, sizeof(buf), (spec + "s").c_str(), read_guest_string(base, next_int()).c_str());
        break;
      case 'f':
      case 'F':
      case 'e':
      case 'E':
      case 'g':
      case 'G':
      case 'a':
      case 'A': std::snprintf(buf, sizeof(buf), (spec + conv).c_str(), next_double()); break;
      case '%': std::snprintf(buf, sizeof(buf), "%%"); break;
      default: std::snprintf(buf, sizeof(buf), "%s%c", spec.c_str(), conv); break;
    }
    out += buf;
  }
  return out;
}

#if defined(_WIN32) || defined(OPENGP_HAVE_ICONV)
namespace {

// Compact CP932 (Shift JIS) -> UTF-8 lookup table, built lazily once from the
// host's own CP932 converter so every single-byte and 2-byte codepoint matches
// the platform exactly without per-call iconv_open/iconv_close or Win32 overhead.
// Each entry packs: bits 0..7 = UTF-8 byte length (1..3, or 0 if invalid),
// bits 8..31 = UTF-8 bytes 0..2.
struct Cp932Table {
  bool available = false;
  std::array<u32, 256> single{};
  std::array<std::array<u32, 189>, 60> pair{};  // lead 0x81..0x9F, 0xE0..0xFC; trail 0x40..0xFC
};

inline int cp932_lead_index(u8 b) {
  if (b >= 0x81 && b <= 0x9F) return b - 0x81;
  if (b >= 0xE0 && b <= 0xFC) return 31 + (b - 0xE0);
  return -1;
}

inline u32 pack_utf8(const u8* bytes, std::size_t len) {
  if (len == 0 || len > 3) return 0;
  u32 v = static_cast<u32>(len) | (u32{bytes[0]} << 8);
  if (len >= 2) v |= u32{bytes[1]} << 16;
  if (len == 3) v |= u32{bytes[2]} << 24;
  return v;
}

inline void emit_packed_utf8(char*& dst, u32 entry) {
  const u32 len = entry & 0xFFu;
  dst[0] = static_cast<char>((entry >> 8) & 0xFFu);
  if (len >= 2) dst[1] = static_cast<char>((entry >> 16) & 0xFFu);
  if (len == 3) dst[2] = static_cast<char>((entry >> 24) & 0xFFu);
  dst += len;
}

Cp932Table build_cp932_table() {
  Cp932Table t;
  for (u32 b = 0; b < 0x80; ++b) t.single[b] = 1u | (b << 8);

#ifdef _WIN32
  auto encode_bmp = [](wchar_t wc) -> u32 {
    const u32 cp = static_cast<u16>(wc);
    if (cp >= 0xD800 && cp <= 0xDFFF) return 0;
    u8 u[3];
    if (cp < 0x80) {
      u[0] = static_cast<u8>(cp);
      return pack_utf8(u, 1);
    }
    if (cp < 0x800) {
      u[0] = static_cast<u8>(0xC0 | (cp >> 6));
      u[1] = static_cast<u8>(0x80 | (cp & 0x3F));
      return pack_utf8(u, 2);
    }
    u[0] = static_cast<u8>(0xE0 | (cp >> 12));
    u[1] = static_cast<u8>(0x80 | ((cp >> 6) & 0x3F));
    u[2] = static_cast<u8>(0x80 | (cp & 0x3F));
    return pack_utf8(u, 3);
  };
  auto conv = [&](const char* in, int len) -> u32 {
    wchar_t wc[2];
    if (MultiByteToWideChar(932, MB_ERR_INVALID_CHARS, in, len, wc, 2) != 1) return 0;
    return encode_bmp(wc[0]);
  };
  for (int b = 0x80; b < 256; ++b) {
    const char c = static_cast<char>(b);
    t.single[static_cast<std::size_t>(b)] = conv(&c, 1);
  }
  for (int b1 = 0x81; b1 <= 0xFC; ++b1) {
    const int li = cp932_lead_index(static_cast<u8>(b1));
    if (li < 0 || t.single[static_cast<std::size_t>(b1)] != 0) continue;
    for (int b2 = 0x40; b2 <= 0xFC; ++b2) {
      const char seq[2] = {static_cast<char>(b1), static_cast<char>(b2)};
      t.pair[static_cast<std::size_t>(li)][static_cast<std::size_t>(b2 - 0x40)] = conv(seq, 2);
    }
  }
  t.available = true;
#elif defined(OPENGP_HAVE_ICONV)
  iconv_t cd = iconv_open("UTF-8", "CP932");
  if (cd == reinterpret_cast<iconv_t>(-1)) return t;
  auto conv = [&](const char* in, std::size_t len) -> u32 {
    char buf[8];
    char* src = const_cast<char*>(in);
    char* dst = buf;
    std::size_t src_left = len, dst_left = sizeof(buf);
    const std::size_t r = iconv(cd, &src, &src_left, &dst, &dst_left);
    if (r == static_cast<std::size_t>(-1) || src_left != 0) {
      iconv(cd, nullptr, nullptr, nullptr, nullptr);
      return 0;
    }
    return pack_utf8(reinterpret_cast<const u8*>(buf), sizeof(buf) - dst_left);
  };
  for (int b = 0x80; b < 256; ++b) {
    const char c = static_cast<char>(b);
    t.single[static_cast<std::size_t>(b)] = conv(&c, 1);
  }
  for (int b1 = 0x81; b1 <= 0xFC; ++b1) {
    const int li = cp932_lead_index(static_cast<u8>(b1));
    if (li < 0 || t.single[static_cast<std::size_t>(b1)] != 0) continue;
    for (int b2 = 0x40; b2 <= 0xFC; ++b2) {
      const char seq[2] = {static_cast<char>(b1), static_cast<char>(b2)};
      t.pair[static_cast<std::size_t>(li)][static_cast<std::size_t>(b2 - 0x40)] = conv(seq, 2);
    }
  }
  iconv_close(cd);
  t.available = true;
#endif
  return t;
}

}  // namespace
#endif

std::string sjis_to_utf8(const std::string& text) {
  const auto* p = reinterpret_cast<const u8*>(text.data());
  const std::size_t len = text.size();
  std::size_t i = 0;
  for (; i + 8 <= len; i += 8) {
    u64 w;
    std::memcpy(&w, p + i, 8);
    if (w & 0x8080808080808080ULL) break;
  }
  for (; i < len && p[i] < 0x80; ++i) {}
  if (i == len) return text;

#if defined(_WIN32) || defined(OPENGP_HAVE_ICONV)
  static const Cp932Table table = build_cp932_table();
  if (!table.available) return text;

  // A byte of Shift JIS (half-width katakana) is at most 3 bytes of UTF-8.
  const std::size_t max_out = i + (len - i) * 3;
  char stack_buf[512];
  std::string heap_buf;
  char* base = stack_buf;
  if (max_out > sizeof(stack_buf)) {
    heap_buf.resize(max_out);
    base = heap_buf.data();
  }
  if (i > 0) std::memcpy(base, text.data(), i);
  char* dst = base + i;

  while (i < len) {
    const u8 b = p[i];
    if (b < 0x80) {
      *dst++ = static_cast<char>(b);
      ++i;
      continue;
    }
    if (const u32 entry = table.single[b]) {
      emit_packed_utf8(dst, entry);
      ++i;
      continue;
    }
    const int li = cp932_lead_index(b);
    if (li < 0 || i + 1 >= len) return text;
    const u8 b2 = p[i + 1];
    if (b2 < 0x40 || b2 > 0xFC) return text;
    const u32 entry = table.pair[static_cast<std::size_t>(li)][static_cast<std::size_t>(b2 - 0x40)];
    if (!entry) return text;
    emit_packed_utf8(dst, entry);
    i += 2;
  }

  const std::size_t out_len = static_cast<std::size_t>(dst - base);
  if (base == stack_buf) return std::string(stack_buf, out_len);
  heap_buf.resize(out_len);
  return heap_buf;
#else
  return text;
#endif
}

void use_utf8_console() {
#ifdef _WIN32
  SetConsoleOutputCP(CP_UTF8);
#endif
}

namespace {
void (*g_console_close)() = nullptr;
}

void on_console_close(void (*callback)()) {
  g_console_close = callback;
#ifdef _WIN32
  SetConsoleCtrlHandler(
      [](DWORD type) -> BOOL {
        if (type != CTRL_CLOSE_EVENT && type != CTRL_LOGOFF_EVENT && type != CTRL_SHUTDOWN_EVENT) return FALSE;
        if (g_console_close) g_console_close();
        Sleep(5000);  // the callback ends the process before this returns
        return TRUE;
      },
      TRUE);
#endif
}

}  // namespace os
