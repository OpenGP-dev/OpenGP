// SPDX-License-Identifier: GPL-3.0-or-later

#include "ranking.h"

#include <cstdio>
#include <cstring>

#include "status.h"

namespace ranking {

namespace {

std::function<void(const std::string&)> g_on_password;

}  // namespace

const char* board() {
  if (std::strcmp(OPENGP_GAME_ID, "GGPE02") == 0) return "gp2";
  if (std::strcmp(OPENGP_GAME_ID, "GGPE01") == 0) return "gp1";
  return "";
}

std::string course_name(int course) {
  const int cup = course / 2 + 1;
  if (course < 0 || cup > static_cast<int>(game_status::kCupNames.size())) return {};
  return game_status::kCupNames[static_cast<std::size_t>(cup - 1)].courses[course % 2].name;
}

void set(std::function<void(const std::string&)> on_password) { g_on_password = std::move(on_password); }

void on_password(const gekko::u8* base, gekko::u32 address) {
  std::string password;
  for (gekko::u32 i = 0; i < 32; ++i) {
    const char c = static_cast<char>(base[address + i]);
    if (c == '\0') break;
    if ((c < '0' || c > '9') && (c < 'a' || c > 'z')) return;  // not a password: the alphabets are 0-9 a-z
    password += c;
  }
  if (password.empty()) return;
  std::fprintf(stderr, "[opengp] Ranking Password: %s\n", password.c_str());
  if (g_on_password) g_on_password(password);
}

}  // namespace ranking
