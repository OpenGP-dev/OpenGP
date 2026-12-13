// SPDX-License-Identifier: GPL-3.0-or-later
//
// The controls file (user/controls.toml): which inputs drive each control on
// each kind of device, and the settings beside them. Reading it, the
// defaults, and writing it back. No devices here: an input is a name until
// host.cpp reads it from one.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "input/host.h"

namespace input {

using DeviceKind = HostInput::DeviceKind;

// The controls, in the file's and the menu's order.
enum Control : std::size_t {
  kSteer,  // whole axes
  kSteerLeft,
  kSteerRight,
  kGas,
  kBrake,
  kItem,
  kCancel,
  kStart,
  kCoin,
  kTest,
  kService,
  kPause,  // OpenGP's, not the cabinet's
  kProfileOverlay,
  kControlCount
};
static_assert(kControlCount == HostInput::kControlCount);
static_assert(kProfileOverlay == HostInput::kProfilerFirst);

// A control's name in the file ("gas") and in the menu ("Gas").
inline constexpr std::array<const char*, kControlCount> kControlNames = {
    "steer", "steer_left", "steer_right", "gas", "brake", "item", "cancel", "start", "coin", "test", "service", "pause",
    "profile_overlay"};
inline constexpr std::array<const char*, kControlCount> kControlLabels = {
    "Steering", "Steer left", "Steer right", "Gas", "Brake", "Item button", "Cancel button", "Start", "Coin", "Test",
    "Service", "Pause", "Performance overlay"};

// Where a value comes from.
struct Source {
  enum class Kind : u8 { Key, PadButton, PadAxis, JoyButton, JoyAxis, JoyHat };
  enum class Range : u8 { Whole, Positive, Negative };
  Kind kind = Kind::Key;
  int index = 0;  // scancode, button, axis or hat
  u8 hat = 0;     // SDL_HAT_* mask
  Range range = Range::Whole;
  bool invert = false;
  // [joystick]: the device it was bound on, by SDL's name for it; empty for
  // every device. Joysticks share their bindings, so without one a pedal
  // could be pressed by another device's axis (issue #19).
  std::string device;
};

// An input's name, without its device ("-axis2"), and as the file has it,
// with its device ("-axis2 @ FANATEC Wheel"). Empty for an input with no
// name, which could not be read back.
std::string input_name(const Source& source);
std::string source_name(const Source& source);

// Adds an input to a control's list, unless it is there. One on a device
// takes the place of the same input without a device (from an older file).
// Returns whether the list changed.
bool add_source(std::vector<Source>* sources, const Source& source);

// A setting's bounds.
struct Bounds {
  float min, max;
  // Sets `field` to `value`, kept within the bounds. A value that is not a
  // number is refused (nan and inf are TOML numbers too: they would pass a
  // clamp). Returns whether the field changed.
  bool set(float* field, double value) const {
    if (!std::isfinite(value)) return false;
    const auto within = static_cast<float>(std::clamp(value, double{min}, double{max}));
    if (within == *field) return false;
    *field = within;
    return true;
  }
};
inline constexpr Bounds kDeadzone{0.0f, 0.9f};
inline constexpr Bounds kSteerSpeed{0.1f, std::numeric_limits<float>::max()};  // full turns per second
inline constexpr Bounds kWheelDegrees{90.0f, 3600.0f};                         // a wheel's rotation and range
inline constexpr Bounds kForceFeedback{0.0f, 2.0f};

// The bindings of one kind of device.
struct Bindings {
  std::array<std::vector<Source>, kControlCount> sources;
  float deadzone = 0.0f;
};

struct Config {
  std::array<Bindings, 3> bindings;  // by DeviceKind
  float steer_speed = 4.0f;
  float wheel_rotation = 900.0f;  // the wheel's own, lock to lock
  float wheel_range = 900.0f;     // turned for full lock in the game: no more than wheel_rotation
  float ffb_strength = 1.0f;
  bool rumble = true;
  bool background = false;  // read the controls while the window is in the background

  Bindings& of(DeviceKind kind) { return bindings[static_cast<std::size_t>(kind)]; }
  const Bindings& of(DeviceKind kind) const { return bindings[static_cast<std::size_t>(kind)]; }
};

// The controls a new file starts with.
Config default_config();

// Reads a file's text over `config`: what the text leaves out stays as it
// was. An input it does not know is left out, with a note in `error`: the
// rest of the file still counts. Returns false, with `config` untouched, if
// the text is not TOML at all.
bool parse_config(std::string_view text, Config* config, std::string* error);

// The file for `config`, with its comments.
std::string config_text(const Config& config);

// Without the spaces and tabs around it.
std::string_view trim(std::string_view text);

}  // namespace input
