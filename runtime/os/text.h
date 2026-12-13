// SPDX-License-Identifier: GPL-3.0-or-later
//
// Small pieces of text that the host's files and messages share.
#pragma once

#include <cstdio>
#include <string>
#include <string_view>

namespace os {

// A TOML basic string, quotes included. Control characters are escaped, not
// dropped: names that come from a device's driver or a server can hold any.
inline std::string toml_quote(std::string_view s) {
  std::string out = "\"";
  for (const char c : s) {
    const auto byte = static_cast<unsigned char>(c);
    if (byte < 0x20 || byte == 0x7F) {
      char escape[8];
      std::snprintf(escape, sizeof(escape), "\\u%04X", static_cast<unsigned>(byte));
      out += escape;
      continue;
    }
    if (c == '"' || c == '\\') out += '\\';
    out += c;
  }
  return out + "\"";
}

// "1st", "2nd", "3rd", "4th", "11th", "22nd".
inline std::string ordinal(long long n) {
  const long long tens = n % 100, ones = n % 10;
  const char* suffix = (tens >= 11 && tens <= 13) ? "th" : ones == 1 ? "st" : ones == 2 ? "nd" : ones == 3 ? "rd" : "th";
  return std::to_string(n) + suffix;
}

}  // namespace os
