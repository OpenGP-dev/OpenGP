// SPDX-License-Identifier: GPL-3.0-or-later
//
// Binding an input from the menu: waiting for the next input of one kind of
// device (a key, a button, a hat, or an axis moved well away from where it
// was), for one control.
#pragma once

#include <SDL3/SDL.h>

#include <cstddef>
#include <map>
#include <optional>
#include <vector>

#include "input/controls_file.h"
#include "input/device.h"

namespace input {

class Capture {
 public:
  // Starts waiting, from where the devices' axes are now.
  void start(DeviceKind kind, std::size_t control, const Devices& devices);
  void cancel() { active_ = false; }
  bool active() const { return active_; }
  DeviceKind kind() const { return kind_; }
  std::size_t control() const { return control_; }

  // Gives it an event. Returns whether it used the event (the menu and the
  // game should not see it). An event that chooses an input ends the capture
  // and gives the input in `chosen`; a joystick's, with its device. Esc
  // cancels.
  bool event(const SDL_Event& event, const Devices& devices, std::optional<Source>* chosen);

 private:
  bool active_ = false;
  DeviceKind kind_ = DeviceKind::Keyboard;
  std::size_t control_ = 0;
  std::map<SDL_JoystickID, std::vector<int>> axes_;  // where each axis was at the start, or kUnknownAxis
};

}  // namespace input
