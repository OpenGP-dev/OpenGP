// SPDX-License-Identifier: GPL-3.0-or-later
//
// Unit tests for the games' text on the console (runtime/os/printf.h).
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <string>

#include "os/printf.h"

#ifdef OPENGP_HAVE_ICONV
#include <iconv.h>
#endif

TEST_CASE("sjis: ASCII is unchanged") {
  CHECK(os::sjis_to_utf8("") == "");
  CHECK(os::sjis_to_utf8("PCB ID : 1 OK\n") == "PCB ID : 1 OK\n");
  // Exercise 8-byte SWAR ASCII boundaries.
  for (std::size_t n = 0; n <= 40; ++n) {
    const std::string ascii(n, 'A');
    CHECK(os::sjis_to_utf8(ascii) == ascii);
  }
}

TEST_CASE("sjis: Japanese becomes UTF-8") {
  // The media board's "OK" in GP 2's network library: "正常終了" (completed normally).
  CHECK(os::sjis_to_utf8("AC_MEDIACMD_OK : \x90\xb3\x8f\xed\x8fI\x97\xb9") ==
        "AC_MEDIACMD_OK : \xe6\xad\xa3\xe5\xb8\xb8\xe7\xb5\x82\xe4\xba\x86");
  // Half-width katakana are one byte in Shift JIS and three in UTF-8: "ｿｹｯﾄ" (socket).
  CHECK(os::sjis_to_utf8("\xbf\xb9\xaf\xc4") == "\xef\xbd\xbf\xef\xbd\xb9\xef\xbd\xaf\xef\xbe\x84");
  // NEC special / circled digit (CP932 extension): 0x87 0x40 -> U+2460 (①).
  CHECK(os::sjis_to_utf8("\x87\x40") == "\xe2\x91\xa0");
  // Long string (>512 bytes UTF-8) exercises heap allocation path.
  std::string long_in, long_expected;
  for (int i = 0; i < 60; ++i) {
    long_in += "OK:\x90\xb3\x8f\xed\xbf ";
    long_expected += "OK:\xe6\xad\xa3\xe5\xb8\xb8\xef\xbd\xbf ";
  }
  CHECK(os::sjis_to_utf8(long_in) == long_expected);
  // Embedded NUL bytes are preserved.
  const std::string with_nul("a\0\x90\xb3\0b", 6);
  const std::string want_nul("a\0\xe6\xad\xa3\0b", 7);
  CHECK(os::sjis_to_utf8(with_nul) == want_nul);
}

TEST_CASE("sjis: bytes that are not Shift JIS come back unchanged") {
  // A lead byte at the end, with nothing after it.
  CHECK(os::sjis_to_utf8("abc\x90") == "abc\x90");
  // Lead byte followed by invalid trail bytes (0x3F, 0x7F).
  CHECK(os::sjis_to_utf8("abc\x81\x3fxyz") == "abc\x81\x3fxyz");
  CHECK(os::sjis_to_utf8("abc\x81\x7fxyz") == "abc\x81\x7fxyz");
}

#ifdef OPENGP_HAVE_ICONV
TEST_CASE("sjis: exhaustive byte-for-byte parity with iconv(UTF-8, CP932)") {
  iconv_t cd = iconv_open("UTF-8", "CP932");
  REQUIRE(cd != reinterpret_cast<iconv_t>(-1));
  auto ref = [&](const std::string& text) -> std::string {
    iconv(cd, nullptr, nullptr, nullptr, nullptr);
    std::string out(text.size() * 3 + 8, '\0');
    char* src = const_cast<char*>(text.data());
    char* dst = out.data();
    std::size_t sl = text.size(), dl = out.size();
    if (iconv(cd, &src, &sl, &dst, &dl) == static_cast<std::size_t>(-1)) return text;
    out.resize(out.size() - dl);
    return out;
  };

  // Every single byte 0x00..0xFF.
  for (int b = 0; b < 256; ++b) {
    const std::string s(1, static_cast<char>(b));
    CHECK(os::sjis_to_utf8(s) == ref(s));
  }
  // Every 2-byte pair across all CP932 lead bytes (0x81..0x9F, 0xE0..0xFC) and
  // trail bytes (including invalid trails 0x3E, 0x3F, 0x7F, 0xFD..0xFF).
  for (int b1 = 0x81; b1 <= 0xFC; ++b1) {
    if (b1 > 0x9F && b1 < 0xE0) continue;
    for (int b2 = 0x3E; b2 <= 0xFF; ++b2) {
      const char pair[2] = {static_cast<char>(b1), static_cast<char>(b2)};
      const std::string s(pair, 2);
      REQUIRE(os::sjis_to_utf8(s) == ref(s));
    }
  }
  iconv_close(cd);
}
#endif
