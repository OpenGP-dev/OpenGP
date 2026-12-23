// SPDX-License-Identifier: GPL-3.0-or-later
//
// OpenGP's version as players see it. A beta build's has a fourth number
// (docs/packaging.md, "Beta builds").
#pragma once

#include <algorithm>
#include <string>
#include <string_view>

namespace app {

constexpr bool is_beta(std::string_view version) { return std::count(version.begin(), version.end(), '.') == 3; }

// "OpenGP 1.1.3", or "OpenGP 1.1.3.1 beta".
inline std::string version_name(std::string_view version) {
  return "OpenGP " + std::string(version) + (is_beta(version) ? " beta" : "");
}

// The game window's title: a beta says so in it.
inline std::string window_title(std::string_view version, std::string_view game) {
  return (is_beta(version) ? version_name(version) : "OpenGP") + " - " + std::string(game);
}

}  // namespace app
