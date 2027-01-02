// SPDX-License-Identifier: GPL-3.0-or-later

#include "symbols.h"
#include "os/utf8.h"

#include <charconv>
#include <cstdio>
#include <cstring>
#include <string_view>

namespace recomp {

namespace {

constexpr char kHexUp[] = "0123456789ABCDEF";

inline bool is_ascii_space(char ch) {
  return ch == ' ' || static_cast<unsigned char>(ch - '\t') <= static_cast<unsigned char>('\r' - '\t');
}

inline std::string_view trim_sv(std::string_view s) {
  std::size_t b = 0, e = s.size();
  while (b < e && is_ascii_space(s[b])) ++b;
  while (e > b && is_ascii_space(s[e - 1])) --e;
  return s.substr(b, e - b);
}

bool parse_number(std::string_view s, u32* out) {
  if (s.empty()) return false;
  if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
    u64 v = 0;
    for (std::size_t i = 2; i < s.size(); ++i) {
      const unsigned char ch = static_cast<unsigned char>(s[i]);
      unsigned d;
      if (static_cast<unsigned>(ch - '0') <= 9u) d = ch - '0';
      else if (static_cast<unsigned>(ch - 'a') <= 5u) d = 10u + (ch - 'a');
      else if (static_cast<unsigned>(ch - 'A') <= 5u) d = 10u + (ch - 'A');
      else return false;
      v = (v << 4) | d;
      if (v > 0xFFFFFFFFull) return false;
    }
    *out = static_cast<u32>(v);
    return true;
  }
  u64 v = 0;
  const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v, 10);
  if (ec != std::errc() || ptr != s.data() + s.size() || v > 0xFFFFFFFFull) return false;
  *out = static_cast<u32>(v);
  return true;
}

const char* type_name(Symbol::Type t) {
  switch (t) {
    case Symbol::Type::Function: return "function";
    case Symbol::Type::Object: return "object";
    case Symbol::Type::Label: return "label";
    case Symbol::Type::Unknown: break;
  }
  return nullptr;
}

bool needs_quotes(const std::string& name) {
  for (char ch : name)
    if (is_ascii_space(ch) || ch == '=' || ch == ';' || ch == '"') return true;
  return name.empty();
}

void append_hex32_padded(std::string& out, u32 v) {
  char buf[10];
  buf[0] = '0';
  buf[1] = 'x';
  for (int i = 0; i < 8; ++i) buf[2 + i] = kHexUp[(v >> (28 - 4 * i)) & 15u];
  out.append(buf, 10);
}

void append_hex32_compact(std::string& out, u32 v) {
  char buf[10];
  buf[0] = '0';
  buf[1] = 'x';
  if (v == 0) {
    buf[2] = '0';
    out.append(buf, 3);
    return;
  }
  char tmp[8];
  int n = 0;
  while (v) {
    tmp[n++] = kHexUp[v & 15u];
    v >>= 4;
  }
  for (int i = 0; i < n; ++i) buf[2 + i] = tmp[n - 1 - i];
  out.append(buf, static_cast<std::size_t>(2 + n));
}

}  // namespace

bool SymbolFile::load(const std::string& path, std::string* error) {
  std::FILE* f = os::fopen_utf8(path, "rb");
  if (!f) {
    if (error) *error = "cannot open " + path;
    return false;
  }
  std::string text;
  bool read_ok = true;
  if (std::fseek(f, 0, SEEK_END) == 0) {
    const long sz = std::ftell(f);
    if (sz >= 0 && std::fseek(f, 0, SEEK_SET) == 0) {
      text.resize(static_cast<std::size_t>(sz));
      if (sz > 0) {
        const std::size_t got = std::fread(text.data(), 1, text.size(), f);
        if (got != text.size() && std::ferror(f)) read_ok = false;
        text.resize(got);
      }
    } else {
      read_ok = false;
    }
  } else {
    char chunk[65536];
    while (true) {
      const std::size_t got = std::fread(chunk, 1, sizeof(chunk), f);
      if (got > 0) text.append(chunk, got);
      if (got < sizeof(chunk)) {
        if (std::ferror(f)) read_ok = false;
        break;
      }
    }
  }
  std::fclose(f);
  if (!read_ok) {
    if (error) *error = "cannot open " + path;
    return false;
  }
  if (!parse(text, error)) {
    if (error) *error = path + ": " + *error;
    return false;
  }
  return true;
}

bool SymbolFile::parse(const std::string& text, std::string* error) {
  const char* const data = text.data();
  const std::size_t total = text.size();
  if (total == 0) return true;

  symbols.reserve(symbols.size() + total / 64 + 16);

  int line_no = 0;
  auto fail = [&](const std::string& msg) {
    if (error) *error = "line " + std::to_string(line_no) + ": " + msg;
    return false;
  };

  std::size_t offset = 0;
  while (offset < total) {
    const void* nl = std::memchr(data + offset, '\n', total - offset);
    const std::size_t line_end = nl ? static_cast<std::size_t>(static_cast<const char*>(nl) - data) : total;
    const std::string_view line(data + offset, line_end - offset);
    offset = nl ? line_end + 1 : total;
    ++line_no;

    const std::size_t n = line.size();
    std::size_t pos = 0;
    while (pos < n && is_ascii_space(line[pos])) ++pos;
    if (pos == n) continue;
    if (pos + 1 < n && line[pos] == '/' && line[pos + 1] == '/') continue;

    Symbol& sym = symbols.emplace_back();
    auto fail_sym = [&](const std::string& msg) {
      symbols.pop_back();
      return fail(msg);
    };
    // Name (optionally quoted).
    if (line[pos] == '"') {
      const std::size_t end = line.find('"', pos + 1);
      if (end == std::string_view::npos) return fail_sym("unterminated quoted name");
      sym.name.assign(line.data() + pos + 1, end - pos - 1);
      pos = line.find('=', end + 1);
      if (pos == std::string_view::npos) return fail_sym("expected '='");
      ++pos;
    } else {
      const std::size_t eq = line.find('=', pos);
      if (eq == std::string_view::npos) return fail_sym("expected '='");
      const std::string_view name_sv = trim_sv(line.substr(pos, eq - pos));
      sym.name.assign(name_sv.data(), name_sv.size());
      pos = eq + 1;
    }

    // Section:address;
    const std::size_t semi = line.find(';', pos);
    if (semi == std::string_view::npos) return fail_sym("expected ';'");
    const std::string_view loc = trim_sv(line.substr(pos, semi - pos));
    const std::size_t colon = loc.rfind(':');
    if (colon == std::string_view::npos) {
      // Absolute symbol: "name = 0x80001234;"
      if (!parse_number(loc, &sym.address)) return fail_sym("bad address '" + std::string(loc) + "'");
    } else {
      sym.section.assign(loc.data(), colon);
      if (!parse_number(loc.substr(colon + 1), &sym.address))
        return fail_sym("bad address '" + std::string(loc) + "'");
    }

    // Attributes after "//".
    const std::size_t comment = line.find("//", semi + 1);
    if (comment != std::string_view::npos) {
      std::size_t a = comment + 2;
      while (a < n) {
        while (a < n && is_ascii_space(line[a])) ++a;
        if (a >= n) break;
        const std::size_t tok_start = a;
        while (a < n && !is_ascii_space(line[a])) ++a;
        const std::string_view tok(line.data() + tok_start, a - tok_start);
        const std::size_t c = tok.find(':');
        const std::string_view key = c == std::string_view::npos ? tok : tok.substr(0, c);
        const std::string_view value = c == std::string_view::npos ? std::string_view{} : tok.substr(c + 1);
        if (key == "type") {
          if (value == "function") sym.type = Symbol::Type::Function;
          else if (value == "object") sym.type = Symbol::Type::Object;
          else if (value == "label") sym.type = Symbol::Type::Label;
        } else if (key == "size") {
          u32 size;
          if (!parse_number(value, &size)) return fail_sym("bad size '" + std::string(value) + "'");
          sym.size = size;
        } else if (key == "scope") {
          sym.scope.assign(value.data(), value.size());
        } else {
          sym.attributes.insert_or_assign(std::string(key), std::string(value));
        }
      }
    }
  }
  return true;
}

std::string SymbolFile::serialize() const {
  std::string out;
  out.reserve(symbols.size() * 72);
  for (const Symbol& s : symbols) {
    if (needs_quotes(s.name)) {
      out.push_back('"');
      out.append(s.name);
      out.push_back('"');
    } else {
      out.append(s.name);
    }
    out.append(" = ", 3);
    if (!s.section.empty()) {
      out.append(s.section);
      out.push_back(':');
    }
    append_hex32_padded(out, s.address);
    out.push_back(';');

    const char* t = type_name(s.type);
    const bool has_attrs = t != nullptr || s.size.has_value() || !s.scope.empty() || !s.attributes.empty();
    if (has_attrs) {
      out.append(" //", 3);
      if (t) {
        out.append(" type:", 6);
        out.append(t);
      }
      if (s.size) {
        out.append(" size:", 6);
        append_hex32_compact(out, *s.size);
      }
      if (!s.scope.empty()) {
        out.append(" scope:", 7);
        out.append(s.scope);
      }
      for (const auto& [k, v] : s.attributes) {
        out.push_back(' ');
        out.append(k);
        if (!v.empty()) {
          out.push_back(':');
          out.append(v);
        }
      }
    }
    out.push_back('\n');
  }
  return out;
}

}  // namespace recomp
