// SPDX-License-Identifier: GPL-3.0-or-later
//
// A connected game controller, wheel or other joystick.
#pragma once

#include <SDL3/SDL.h>

#include <map>
#include <string>
#include <vector>

#include "input/force_feedback.h"

namespace input {

struct Device {
  SDL_Gamepad* gamepad = nullptr;
  SDL_Joystick* joystick = nullptr;  // owned only without a gamepad
  ForceFeedback feedback;
  bool wheel = false;  // SDL says it is a steering wheel
  int axes = 0, buttons = 0, hats = 0;
  std::string name;           // SDL's joystick name: what a binding's device is matched with
  std::vector<bool> centred;  // axes the log has said are left out of pedals (see rests_centred)
};

using Devices = std::map<SDL_JoystickID, Device>;

// Beyond this an axis rests at one end, as a pedal's does; nearer the middle,
// as a stick's or a wheel's does.
inline constexpr int kPedalRest = 24000;

inline bool is_trigger(int axis) { return axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER; }

}  // namespace input
