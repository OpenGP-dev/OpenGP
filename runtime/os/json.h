// SPDX-License-Identifier: GPL-3.0-or-later
//
// Just enough JSON for the online services' replies (online/client.h) and
// Discord's (discord/presence.h): a parser into a tree of values, and string
// quoting for the few bodies sent.
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace os::json {

class Value {
 public:
  enum class Type { Null, Bool, Number, String, Array, Object };

  Type type() const { return type_; }
  bool is_null() const { return type_ == Type::Null; }

  // The value as a type, or `fallback` if it's another type.
  bool boolean(bool fallback = false) const { return type_ == Type::Bool ? bool_ : fallback; }
  double number(double fallback = 0) const { return type_ == Type::Number ? number_ : fallback; }
  std::string string(const std::string& fallback = {}) const { return type_ == Type::String ? string_ : fallback; }
  const std::vector<Value>& array() const;  // empty unless an array

  // An object's member (the last of that name), or a null value if there is
  // none or this isn't an object, so lookups chain: reply["session"]["token"].
  const Value& operator[](std::string_view key) const;

 private:
  friend class Parser;

  Type type_ = Type::Null;
  bool bool_ = false;
  double number_ = 0;
  std::string string_;
  std::vector<Value> items_;        // an array's items, or an object's values
  std::vector<std::string> keys_;   // an object's keys, one per value
};

// Parses a whole document; nullopt if it isn't valid JSON (or nests deeper
// than 64).
std::optional<Value> parse(std::string_view text);

// A JSON string literal, quotes included.
std::string quote(std::string_view s);

}  // namespace os::json
