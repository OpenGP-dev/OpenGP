// SPDX-License-Identifier: GPL-3.0-or-later

#include "online/json.h"

#include <cstdio>
#include <cstdlib>

namespace online::json {

namespace {

const Value kNull;
const std::vector<Value> kEmpty;

}  // namespace

class Parser {
 public:
  explicit Parser(std::string_view text) : s_(text) {}

  std::optional<Value> document() {
    auto v = value(0);
    space();
    if (!v || i_ != s_.size()) return std::nullopt;
    return v;
  }

 private:
  void space() {
    while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\t' || s_[i_] == '\n' || s_[i_] == '\r')) ++i_;
  }

  bool literal(std::string_view word) {
    if (s_.substr(i_, word.size()) != word) return false;
    i_ += word.size();
    return true;
  }

  std::optional<Value> value(int depth) {
    if (depth > 64) return std::nullopt;
    space();
    if (i_ >= s_.size()) return std::nullopt;
    const char c = s_[i_];
    if (c == '{') return object(depth);
    if (c == '[') return array(depth);
    if (c == '"') {
      auto str = string();
      if (!str) return std::nullopt;
      return make_string(std::move(*str));
    }
    if (literal("true")) return make_bool(true);
    if (literal("false")) return make_bool(false);
    if (literal("null")) return Value();
    return number();
  }

  std::optional<Value> number() {
    const std::size_t start = i_;
    if (i_ < s_.size() && s_[i_] == '-') ++i_;
    auto digits = [&] {
      const std::size_t from = i_;
      while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') ++i_;
      return i_ > from;
    };
    if (!digits()) return std::nullopt;
    if (i_ < s_.size() && s_[i_] == '.') {
      ++i_;
      if (!digits()) return std::nullopt;
    }
    if (i_ < s_.size() && (s_[i_] == 'e' || s_[i_] == 'E')) {
      ++i_;
      if (i_ < s_.size() && (s_[i_] == '+' || s_[i_] == '-')) ++i_;
      if (!digits()) return std::nullopt;
    }
    const std::string text(s_.substr(start, i_ - start));
    return make_number(std::strtod(text.c_str(), nullptr));
  }

  static void append_utf8(std::string* out, unsigned cp) {
    if (cp < 0x80) {
      *out += static_cast<char>(cp);
    } else if (cp < 0x800) {
      *out += static_cast<char>(0xC0 | (cp >> 6));
      *out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
      *out += static_cast<char>(0xE0 | (cp >> 12));
      *out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
      *out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
      *out += static_cast<char>(0xF0 | (cp >> 18));
      *out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
      *out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
      *out += static_cast<char>(0x80 | (cp & 0x3F));
    }
  }

  std::optional<unsigned> hex4() {
    if (i_ + 4 > s_.size()) return std::nullopt;
    unsigned v = 0;
    for (int k = 0; k < 4; ++k) {
      const char c = s_[i_++];
      v <<= 4;
      if (c >= '0' && c <= '9') v |= static_cast<unsigned>(c - '0');
      else if (c >= 'a' && c <= 'f') v |= static_cast<unsigned>(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F') v |= static_cast<unsigned>(c - 'A' + 10);
      else return std::nullopt;
    }
    return v;
  }

  std::optional<std::string> string() {
    ++i_;  // the opening quote
    std::string out;
    while (i_ < s_.size()) {
      const char c = s_[i_++];
      if (c == '"') return out;
      if (static_cast<unsigned char>(c) < 0x20) return std::nullopt;
      if (c != '\\') {
        out += c;
        continue;
      }
      if (i_ >= s_.size()) return std::nullopt;
      switch (s_[i_++]) {
        case '"': out += '"'; break;
        case '\\': out += '\\'; break;
        case '/': out += '/'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'n': out += '\n'; break;
        case 'r': out += '\r'; break;
        case 't': out += '\t'; break;
        case 'u': {
          auto cp = hex4();
          if (!cp) return std::nullopt;
          if (*cp >= 0xD800 && *cp < 0xDC00 && s_.substr(i_, 2) == "\\u") {  // a surrogate pair
            i_ += 2;
            auto low = hex4();
            if (!low || *low < 0xDC00 || *low >= 0xE000) return std::nullopt;
            *cp = 0x10000 + ((*cp - 0xD800) << 10) + (*low - 0xDC00);
          }
          append_utf8(&out, *cp);
          break;
        }
        default: return std::nullopt;
      }
    }
    return std::nullopt;
  }

  std::optional<Value> array(int depth) {
    ++i_;
    std::vector<Value> items;
    space();
    if (i_ < s_.size() && s_[i_] == ']') {
      ++i_;
      return make_array(std::move(items));
    }
    for (;;) {
      auto v = value(depth + 1);
      if (!v) return std::nullopt;
      items.push_back(std::move(*v));
      space();
      if (i_ >= s_.size()) return std::nullopt;
      if (s_[i_] == ',') {
        ++i_;
        continue;
      }
      if (s_[i_] != ']') return std::nullopt;
      ++i_;
      return make_array(std::move(items));
    }
  }

  std::optional<Value> object(int depth) {
    ++i_;
    std::vector<std::string> keys;
    std::vector<Value> values;
    space();
    if (i_ < s_.size() && s_[i_] == '}') {
      ++i_;
      return make_object(std::move(keys), std::move(values));
    }
    for (;;) {
      space();
      if (i_ >= s_.size() || s_[i_] != '"') return std::nullopt;
      auto key = string();
      if (!key) return std::nullopt;
      space();
      if (i_ >= s_.size() || s_[i_] != ':') return std::nullopt;
      ++i_;
      auto v = value(depth + 1);
      if (!v) return std::nullopt;
      keys.push_back(std::move(*key));
      values.push_back(std::move(*v));
      space();
      if (i_ >= s_.size()) return std::nullopt;
      if (s_[i_] == ',') {
        ++i_;
        continue;
      }
      if (s_[i_] != '}') return std::nullopt;
      ++i_;
      return make_object(std::move(keys), std::move(values));
    }
  }

  static Value make_bool(bool b) {
    Value v;
    v.type_ = Value::Type::Bool;
    v.bool_ = b;
    return v;
  }
  static Value make_number(double n) {
    Value v;
    v.type_ = Value::Type::Number;
    v.number_ = n;
    return v;
  }
  static Value make_string(std::string s) {
    Value v;
    v.type_ = Value::Type::String;
    v.string_ = std::move(s);
    return v;
  }
  static Value make_array(std::vector<Value> items) {
    Value v;
    v.type_ = Value::Type::Array;
    v.items_ = std::move(items);
    return v;
  }
  static Value make_object(std::vector<std::string> keys, std::vector<Value> values) {
    Value v;
    v.type_ = Value::Type::Object;
    v.keys_ = std::move(keys);
    v.items_ = std::move(values);
    return v;
  }

  std::string_view s_;
  std::size_t i_ = 0;
};

const std::vector<Value>& Value::array() const { return type_ == Type::Array ? items_ : kEmpty; }

const Value& Value::operator[](std::string_view key) const {
  if (type_ != Type::Object) return kNull;
  for (std::size_t i = keys_.size(); i-- > 0;)
    if (keys_[i] == key) return items_[i];
  return kNull;
}

std::optional<Value> parse(std::string_view text) { return Parser(text).document(); }

std::string quote(std::string_view s) {
  std::string out = "\"";
  for (const char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
          out += buf;
        } else {
          out += c;
        }
    }
  }
  return out + "\"";
}

}  // namespace online::json
