// SPDX-License-Identifier: GPL-3.0-or-later
//
// The cabinet's force feedback on one device. Wheels with haptics get a
// centering spring, friction and the roll (a push to one side); gamepads
// rumble when the roll is strong.
#pragma once

#include <SDL3/SDL.h>

#include <array>
#include <chrono>

#include "triforce/io_ports.h"

namespace input {

using namespace gekko;

// The game's forces as a device plays them: centering and friction 0..1, the
// roll -1..1.
struct Forces {
  float centering = 0.0f;
  float friction = 0.0f;
  float roll = 0.0f;
};

// The cabinet's outputs at a strength (0 is off, 1 the game's own).
Forces wheel_forces(const triforce::Outputs& outputs, float strength);

// A gamepad's rumble for the roll: bumps and hits. It runs out by itself, so
// it is sent again while it lasts.
void rumble(SDL_Gamepad* gamepad, float roll);

// A wheel's effects: a spring and friction on the steering axis, and a
// constant force for the roll. Started once, then changed as the game
// changes them. It is copied with its device; close() ends it.
class ForceFeedback {
 public:
  // Takes the joystick's haptics, if it has any, and starts the effects it
  // supports at nothing.
  void open(SDL_Joystick* joystick);
  void close();

  // Whether the device has haptics at all (its effects may still be none).
  bool haptic() const { return haptic_ != nullptr; }

  // Plays the forces: only those that changed are sent. Returns false if the
  // device has no effects to play them with.
  bool play(const Forces& forces);

  // Starts again an effect that has stopped. Asked once a second.
  void keep(std::chrono::steady_clock::time_point now);

  // Stops every effect at once; the next play() sends them all again.
  void stop();

 private:
  struct Effect {
    int id = -1;          // -1: not supported
    float sent = -2.0f;   // the amount last sent
    u8 stopped = 0;       // checks in a row that found it stopped
    u32 restarts = 0;
    bool failed = false;  // a change was refused (logged once)
  };

  void update(int i, const SDL_HapticEffect& effect);

  SDL_Haptic* haptic_ = nullptr;
  std::array<Effect, 3> effects_;  // the spring, the friction and the roll
  // Whether the effects are playing is asked once a second (see keep()).
  bool status_ = false;  // the device can say
  std::chrono::steady_clock::time_point checked_{};
};

}  // namespace input
