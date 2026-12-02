// SPDX-License-Identifier: GPL-3.0-or-later
//
// The games' analog calibration: where the wheel's centre and the pedals'
// rest positions are. Both games set it with JvsInput_SetSteeringCalibration,
// JvsInput_SetAccelCalibration and JvsInput_SetBrakeCalibration: at start-up
// from their settings block, and again from what the controls read at the
// time on the test menu's handle set-up page (HandleInitialize_Page) and when
// the I/O test's calibration page closes (VolumeCalibration_Dtor, which takes
// the lowest each pedal read while it was open).
//
// A cabinet needs that, as its potentiometers differ. OpenGP's I/O board
// doesn't: it already scales the controls to the calibration a new backup has
// (triforce/mkgp.cpp), so any other one can only lose travel. One taken while
// a pedal read half pressed made the game take half pressed as released, so
// the pedal never reached full (issue #19), and one taken with the wheel
// turned made the steering pull to one side. So the setters always set the
// new backup's calibration, whatever they are given.
#pragma once

#include "gekko/types.h"

namespace calibration {

// A new backup's settings (the settings block's +0x34, +0x40 and +0x3C).
constexpr gekko::u32 kSteeringCentre = 0x7FFF;
constexpr gekko::u32 kPedalRest = 0;

// Call before the game's setter, with the value it was given: the value to
// set instead. A value far from the default is logged.
gekko::u32 steering(gekko::u32 given);
gekko::u32 gas(gekko::u32 given);
gekko::u32 brake(gekko::u32 given);

}  // namespace calibration
