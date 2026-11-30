// SPDX-License-Identifier: GPL-3.0-or-later
// The games' wheel and pedal calibration stays at a new backup's.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>
#include "calibration.h"

TEST_CASE("a calibration taken with a pedal half pressed keeps the pedal's rest at 0") {
  // What the games store from a pedal that reads half pressed (issue #19).
  CHECK(calibration::gas(10433) == calibration::kPedalRest);
  CHECK(calibration::brake(10433) == calibration::kPedalRest);
}

TEST_CASE("a calibration taken with the wheel turned keeps the wheel's centre") {
  CHECK(calibration::steering(41363) == calibration::kSteeringCentre);
  CHECK(calibration::steering(0) == calibration::kSteeringCentre);
}

TEST_CASE("the defaults, and the I/O board's own centre, are kept") {
  CHECK(calibration::gas(0) == 0);
  CHECK(calibration::brake(0) == 0);
  CHECK(calibration::steering(0x7FFF) == 0x7FFF);
  CHECK(calibration::steering(0x8000) == 0x7FFF);
}
