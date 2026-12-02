// SPDX-License-Identifier: GPL-3.0-or-later

#include "calibration.h"

#include <cstdio>
#include <cstdlib>

namespace calibration {

namespace {

gekko::u32 keep(const char* control, gekko::u32 given, gekko::u32 value) {
  // Not a step or two either way: the I/O board's centre is 0x8000.
  constexpr int kNear = 0x100;
  if (std::abs(static_cast<int>(given) - static_cast<int>(value)) > kNear) {
    std::fprintf(stderr, "[input] the game's %s calibration stays at %u (it was given %d)\n", control, value,
                 static_cast<int>(given));
  }
  return value;
}

}  // namespace

gekko::u32 steering(gekko::u32 given) { return keep("steering", given, kSteeringCentre); }
gekko::u32 gas(gekko::u32 given) { return keep("gas", given, kPedalRest); }
gekko::u32 brake(gekko::u32 given) { return keep("brake", given, kPedalRest); }

}  // namespace calibration
