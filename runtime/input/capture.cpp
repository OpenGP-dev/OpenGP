// SPDX-License-Identifier: GPL-3.0-or-later

#include "input/capture.h"

#include <cstdlib>
#include <string>

namespace input {

namespace {

// The baseline of an axis that hasn't reported yet (outside -32768..32767).
constexpr int kUnknownAxis = 1 << 20;

// How far an axis must move from where it was.
constexpr int kMoved = 16000;

}  // namespace

void Capture::start(DeviceKind kind, std::size_t control, const Devices& devices) {
  active_ = true;
  kind_ = kind;
  control_ = control;
  axes_.clear();
  for (const auto& [id, d] : devices) {
    std::vector<int>& axes = axes_[id];
    if (d.gamepad) {
      for (int a = 0; a < SDL_GAMEPAD_AXIS_COUNT; ++a) axes.push_back(SDL_GetGamepadAxis(d.gamepad, static_cast<SDL_GamepadAxis>(a)));
    } else {
      // An axis that hasn't reported yet reads 0 whatever its position: its
      // first report sets where it rests (see event()).
      for (int a = 0; a < SDL_GetNumJoystickAxes(d.joystick); ++a) {
        Sint16 initial = 0;
        axes.push_back(SDL_GetJoystickAxisInitialState(d.joystick, a, &initial) ? SDL_GetJoystickAxis(d.joystick, a)
                                                                                : kUnknownAxis);
      }
    }
  }
}

bool Capture::event(const SDL_Event& e, const Devices& devices, std::optional<Source>* chosen) {
  if (!active_) return false;
  const DeviceKind kind = kind_;
  const bool steering = control_ == kSteer;
  auto baseline = [&](SDL_JoystickID id, int axis) -> int {
    const auto it = axes_.find(id);
    return it != axes_.end() && axis < static_cast<int>(it->second.size()) ? it->second[axis] : 0;
  };
  auto is_gamepad = [&](SDL_JoystickID id) {
    const auto it = devices.find(id);
    return it != devices.end() && it->second.gamepad;
  };
  // A joystick's input is bound to its device: joysticks share their bindings.
  auto device = [&](SDL_JoystickID id) {
    const auto it = devices.find(id);
    return it != devices.end() ? it->second.name : std::string();
  };
  auto choose = [&](const Source& source) {
    *chosen = source;
    active_ = false;
    return true;
  };
  Source s;
  switch (e.type) {
    case SDL_EVENT_KEY_DOWN:
      if (e.key.scancode == SDL_SCANCODE_ESCAPE) {
        active_ = false;
        return true;
      }
      if (kind != DeviceKind::Keyboard || steering || e.key.repeat) return true;
      // A key SDL has no name for could not be saved: keep waiting.
      if (e.key.scancode == SDL_SCANCODE_UNKNOWN || !*SDL_GetScancodeName(e.key.scancode)) return true;
      s.kind = Source::Kind::Key;
      s.index = e.key.scancode;
      return choose(s);
    case SDL_EVENT_KEY_UP:
    case SDL_EVENT_TEXT_INPUT: return true;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
      if (kind != DeviceKind::Gamepad || steering) return true;
      s.kind = Source::Kind::PadButton;
      s.index = e.gbutton.button;
      return choose(s);
    case SDL_EVENT_GAMEPAD_BUTTON_UP: return true;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
      if (kind != DeviceKind::Gamepad) return true;
      const int moved = e.gaxis.value - baseline(e.gaxis.which, e.gaxis.axis);
      if (std::abs(moved) < kMoved) return true;
      s.kind = Source::Kind::PadAxis;
      s.index = e.gaxis.axis;
      if (!steering && !is_trigger(s.index)) s.range = moved > 0 ? Source::Range::Positive : Source::Range::Negative;
      if (steering && is_trigger(s.index)) return true;
      return choose(s);
    }
    case SDL_EVENT_JOYSTICK_BUTTON_DOWN:
      if (kind != DeviceKind::Joystick || steering || is_gamepad(e.jbutton.which)) return kind == DeviceKind::Joystick;
      s.kind = Source::Kind::JoyButton;
      s.index = e.jbutton.button;
      s.device = device(e.jbutton.which);
      return choose(s);
    case SDL_EVENT_JOYSTICK_HAT_MOTION: {
      if (kind != DeviceKind::Joystick || steering || is_gamepad(e.jhat.which)) return kind == DeviceKind::Joystick;
      const u8 v = e.jhat.value;
      if (v != SDL_HAT_UP && v != SDL_HAT_DOWN && v != SDL_HAT_LEFT && v != SDL_HAT_RIGHT) return true;
      s.kind = Source::Kind::JoyHat;
      s.index = e.jhat.hat;
      s.hat = v;
      s.device = device(e.jhat.which);
      return choose(s);
    }
    case SDL_EVENT_JOYSTICK_AXIS_MOTION: {
      if (kind != DeviceKind::Joystick || is_gamepad(e.jaxis.which)) return kind == DeviceKind::Joystick;
      if (baseline(e.jaxis.which, e.jaxis.axis) == kUnknownAxis) {
        // The axis's first report: where it rests, not a movement.
        axes_[e.jaxis.which][e.jaxis.axis] = e.jaxis.value;
        return true;
      }
      const int base = baseline(e.jaxis.which, e.jaxis.axis);
      const int moved = e.jaxis.value - base;
      if (std::abs(moved) < kMoved) return true;
      s.kind = Source::Kind::JoyAxis;
      s.index = e.jaxis.axis;
      s.device = device(e.jaxis.which);
      if (!steering) {
        // A pedal resting at one end is a whole axis (turned around if it
        // rests at the top); an axis resting in the middle, half of one.
        if (base < -kPedalRest) s.range = Source::Range::Whole;
        else if (base > kPedalRest) s.invert = true;
        else s.range = moved > 0 ? Source::Range::Positive : Source::Range::Negative;
      }
      return choose(s);
    }
    default: return false;
  }
}

}  // namespace input
