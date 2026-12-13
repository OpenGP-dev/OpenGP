// SPDX-License-Identifier: GPL-3.0-or-later

#include "input/controls_file.h"

#include <SDL3/SDL.h>

#include <cstdio>
#include <iterator>
#include <utility>

#include "os/text.h"

#define TOML_EXCEPTIONS 0
#include <toml.hpp>

namespace input {

namespace {

// The bindings a new file starts with. The settings beside them start as
// Config has them, and config_text() has the comments.
constexpr const char* kDefaultBindings = R"([keyboard]
steer_left = ["Left", "A"]
steer_right = ["Right", "D"]
gas = ["Up", "W"]
brake = ["Down", "S"]
item = ["Space", "J"]
cancel = ["Backspace", "K"]
start = ["Return", "1"]
coin = ["5", "C"]
service = ["F1"]
test = ["F2"]
pause = ["P", "Pause"]
profile_overlay = ["F7"]

[gamepad]
steer = ["leftx"]
steer_left = ["dpleft"]
steer_right = ["dpright"]
gas = ["righttrigger"]
brake = ["lefttrigger"]
item = ["a", "rightshoulder"]
cancel = ["b", "leftshoulder"]
start = ["start"]
coin = ["back"]
deadzone = 0.12

[joystick]
steer = ["axis0"]
item = ["button0"]
cancel = ["button1"]
start = ["button9"]
)";

constexpr const char* kHeader = R"(# OpenGP controls. Delete this file to get the defaults back.
#
# Each control lists the inputs that drive it; every connected device works
# at once.
#
#   [keyboard]  SDL key names: "Left", "A", "Space", "Return", "Left Shift", "F1"
#   [gamepad]   controllers SDL knows (Xbox, PlayStation, Switch and so on).
#               Buttons: a b x y back guide start leftstick rightstick
#               leftshoulder rightshoulder dpup dpdown dpleft dpright misc1
#               (a b x y are positions: bottom, right, left, top).
#               Axes: leftx lefty rightx righty lefttrigger righttrigger
#   [joystick]  other devices, such as most wheels and pedals: "button0",
#               "axis0", "hat0up" (hat0down, hat0left, hat0right). After an
#               "@", the device it is on, as OpenGP's log names it: one bound
#               in the menu works on that device only ("-axis2 @ FANATEC
#               Wheel"); one without a device works on every joystick.
#
# Axes: "axis2" is the whole axis, "axis2+" and "axis2-" one half of it, and
# a leading "-" turns it around. As a pedal, a whole axis goes from released
# at its minimum to pressed at its maximum ("-axis2" for a pedal that reads
# highest when released). Without a device, such a pedal leaves out devices
# whose axis rests in the middle, as a stick's does: it would be half pressed.
#
# Steering: "steer" takes whole axes (a wheel, a stick); "steer_left" and
# "steer_right" take keys, buttons or half axes.
#
# "pause" is OpenGP's, not the cabinet's: it freezes the game until pressed
# again.
#
# "profile_overlay" shows live performance information (F7 by default).

)";

// The file's section for each kind of device.
struct Section {
  DeviceKind kind;
  const char* name;
  bool analog;          // it has whole axes ("steer") and a dead zone
  const char* comment;  // under its heading
};
constexpr Section kSections[] = {
    {DeviceKind::Keyboard, "keyboard", false, ""},
    {DeviceKind::Gamepad, "gamepad", true, ""},
    {DeviceKind::Joystick, "joystick", true,
     "# Wheels differ: set these up for yours. Pedals are often \"-axis1\", \"-axis2\"\n# and so on.\n"},
};

// Parses one input name for a kind of device. Returns false if unknown.
bool parse_source(std::string_view name, DeviceKind device, Source* out) {
  Source s;
  if (device == DeviceKind::Keyboard) {
    const SDL_Scancode code = SDL_GetScancodeFromName(std::string(name).c_str());
    if (code == SDL_SCANCODE_UNKNOWN) return false;
    s.kind = Source::Kind::Key;
    s.index = code;
    *out = s;
    return true;
  }
  if (!name.empty() && name.front() == '-') {
    s.invert = true;
    name.remove_prefix(1);
  }
  if (!name.empty() && (name.back() == '+' || name.back() == '-')) {
    s.range = name.back() == '+' ? Source::Range::Positive : Source::Range::Negative;
    name.remove_suffix(1);
  }
  auto number_after = [&](std::string_view prefix, int* value) {
    if (name.substr(0, prefix.size()) != prefix) return false;
    const std::string_view digits = name.substr(prefix.size());
    if (digits.empty() || digits.size() > 3) return false;
    int v = 0;
    for (const char c : digits) {
      if (c < '0' || c > '9') return false;
      v = v * 10 + (c - '0');
    }
    *value = v;
    return true;
  };
  if (device == DeviceKind::Gamepad) {
    const std::string n(name);
    if (const SDL_GamepadButton b = SDL_GetGamepadButtonFromString(n.c_str()); b != SDL_GAMEPAD_BUTTON_INVALID) {
      s.kind = Source::Kind::PadButton;
      s.index = b;
    } else if (const SDL_GamepadAxis a = SDL_GetGamepadAxisFromString(n.c_str()); a != SDL_GAMEPAD_AXIS_INVALID) {
      s.kind = Source::Kind::PadAxis;
      s.index = a;
    } else {
      return false;
    }
  } else if (number_after("button", &s.index)) {
    s.kind = Source::Kind::JoyButton;
  } else if (number_after("axis", &s.index)) {
    s.kind = Source::Kind::JoyAxis;
  } else if (name.substr(0, 3) == "hat") {
    // hat<N><direction>
    static constexpr std::pair<std::string_view, u8> kHats[] = {
        {"up", SDL_HAT_UP}, {"down", SDL_HAT_DOWN}, {"left", SDL_HAT_LEFT}, {"right", SDL_HAT_RIGHT}};
    const std::size_t digits_end = name.find_first_not_of("0123456789", 3);
    if (digits_end == 3 || digits_end == std::string_view::npos || digits_end > 6) return false;
    const auto it = std::find_if(std::begin(kHats), std::end(kHats),
                                 [&](const auto& h) { return h.first == name.substr(digits_end); });
    if (it == std::end(kHats)) return false;
    s.kind = Source::Kind::JoyHat;
    s.index = std::stoi(std::string(name.substr(3, digits_end - 3)));
    s.hat = it->second;
  } else {
    return false;
  }
  *out = s;
  return true;
}

// Reads one section's table over `out`: a control it leaves out stays as it
// was.
void parse_bindings(const toml::table& table, const Section& section, Bindings* out, std::string* error) {
  for (std::size_t c = 0; c < kControlCount; ++c) {
    const toml::node* node = table.get(kControlNames[c]);
    if (!node) continue;
    std::vector<Source> sources;
    // An input it does not know is left out, with a warning: the rest of the
    // file still counts.
    auto add = [&](const toml::node& item) {
      const auto name = item.value<std::string>();
      Source s;
      // A joystick's input may name its device: "-axis2 @ FANATEC Wheel".
      // Input names have no "@", device names may.
      std::string_view input = name ? std::string_view(*name) : std::string_view();
      std::string_view on;
      const std::size_t at = section.kind == DeviceKind::Joystick ? input.find('@') : std::string_view::npos;
      if (at != std::string_view::npos) {
        on = trim(input.substr(at + 1));
        input = trim(input.substr(0, at));
      }
      if (!name || !parse_source(input, section.kind, &s) || (at != std::string_view::npos && on.empty())) {
        *error += std::string(error->empty() ? "" : "; ") + "[" + section.name + "] " + kControlNames[c] +
                  ": unknown input \"" + (name ? *name : std::string("?")) + "\" (left out)";
        return;
      }
      s.device = on;
      sources.push_back(s);
    };
    if (const toml::array* list = node->as_array()) {
      for (const toml::node& item : *list) add(item);
    } else {
      add(*node);
    }
    out->sources[c] = std::move(sources);
  }
  if (!section.analog) return;
  if (const auto deadzone = table["deadzone"].value<double>()) kDeadzone.set(&out->deadzone, *deadzone);
}

bool same_input(const Source& a, const Source& b) {
  return a.kind == b.kind && a.index == b.index && a.hat == b.hat && a.range == b.range && a.invert == b.invert;
}

std::string real(float v) {
  char number[32];
  std::snprintf(number, sizeof(number), "%.2f", static_cast<double>(v));
  return number;
}

std::string degrees(float v) {
  char number[32];
  std::snprintf(number, sizeof(number), "%.0f", static_cast<double>(v));
  return number;
}

}  // namespace

std::string_view trim(std::string_view s) {
  const std::size_t first = s.find_first_not_of(" \t");
  if (first == std::string_view::npos) return {};
  return s.substr(first, s.find_last_not_of(" \t") - first + 1);
}

Config default_config() {
  Config config;
  std::string error;
  parse_config(kDefaultBindings, &config, &error);
  return config;
}

bool parse_config(std::string_view text, Config* config, std::string* error) {
  toml::parse_result parsed = toml::parse(text);
  if (!parsed) {
    const toml::source_position pos = parsed.error().source().begin;
    *error = "line " + std::to_string(pos.line) + ": " + std::string(parsed.error().description());
    return false;
  }
  const toml::table& root = parsed.table();
  Config& c = *config;
  for (const Section& section : kSections) {
    if (const toml::table* table = root[section.name].as_table()) parse_bindings(*table, section, &c.of(section.kind), error);
  }
  kSteerSpeed.set(&c.steer_speed, root["steering"]["speed"].value_or(double{c.steer_speed}));
  kWheelDegrees.set(&c.wheel_rotation, root["wheel"]["rotation"].value_or(double{c.wheel_rotation}));
  kWheelDegrees.set(&c.wheel_range, root["wheel"]["range"].value_or(double{c.wheel_range}));
  c.wheel_range = std::min(c.wheel_range, c.wheel_rotation);
  kForceFeedback.set(&c.ffb_strength, root["force_feedback"]["strength"].value_or(double{c.ffb_strength}));
  c.rumble = root["force_feedback"]["rumble"].value_or(c.rumble);
  c.background = root["background"]["input"].value_or(c.background);
  return true;
}

// The inverse of parse_source().
std::string input_name(const Source& s) {
  std::string name;
  switch (s.kind) {
    case Source::Kind::Key: return SDL_GetScancodeName(static_cast<SDL_Scancode>(s.index));
    case Source::Kind::PadButton: {
      const char* n = SDL_GetGamepadStringForButton(static_cast<SDL_GamepadButton>(s.index));
      return n ? n : "";
    }
    case Source::Kind::JoyButton: return "button" + std::to_string(s.index);
    case Source::Kind::JoyHat: {
      const char* dir = s.hat == SDL_HAT_UP ? "up" : s.hat == SDL_HAT_DOWN ? "down" : s.hat == SDL_HAT_LEFT ? "left" : "right";
      return "hat" + std::to_string(s.index) + dir;
    }
    case Source::Kind::PadAxis: {
      const char* n = SDL_GetGamepadStringForAxis(static_cast<SDL_GamepadAxis>(s.index));
      name = n ? n : "";
      break;
    }
    case Source::Kind::JoyAxis: name = "axis" + std::to_string(s.index); break;
  }
  if (s.range == Source::Range::Positive) name += '+';
  else if (s.range == Source::Range::Negative) name += '-';
  if (s.invert) name = "-" + name;
  return name;
}

std::string source_name(const Source& s) {
  std::string name = input_name(s);
  if (!name.empty() && !s.device.empty()) name += " @ " + s.device;
  return name;
}

bool add_source(std::vector<Source>* sources, const Source& source) {
  bool changed = false;
  if (!source.device.empty()) {
    changed = std::erase_if(*sources, [&](const Source& s) { return s.device.empty() && same_input(s, source); }) > 0;
  }
  const bool there = std::any_of(sources->begin(), sources->end(), [&](const Source& s) {
    return same_input(s, source) && s.device == source.device;
  });
  if (there) return changed;
  sources->push_back(source);
  return true;
}

std::string config_text(const Config& c) {
  std::string out = kHeader;
  for (const Section& section : kSections) {
    out += std::string("[") + section.name + "]\n" + section.comment;
    const Bindings& b = c.of(section.kind);
    for (std::size_t control = 0; control < kControlCount; ++control) {
      if (control == kSteer && !section.analog) continue;
      out += std::string(kControlNames[control]) + " = [";
      bool first = true;
      for (const Source& source : b.sources[control]) {
        const std::string name = source_name(source);
        if (name.empty()) continue;  // an input with no name could not be read back
        out += (first ? "" : ", ") + os::toml_quote(name);
        first = false;
      }
      out += "]\n";
    }
    if (section.analog) out += "deadzone = " + real(b.deadzone) + "\n";
    out += "\n";
  }
  out += "[steering]\n";
  out += "# Keys and buttons turn the wheel gradually: full turns per second.\n";
  out += "speed = " + real(c.steer_speed) + "\n\n";
  out += "[wheel]\n";
  out += "# Steering wheels ([joystick]): how far yours turns from lock to lock, in\n";
  out += "# degrees, as its driver sets it (900 for most), and how far to turn it for\n";
  out += "# full lock in the game. Arcade wheels turn much less, about 200 to 270\n";
  out += "# degrees: a range of 270 steers like one. The same as the rotation turns the\n";
  out += "# game's wheel as far as yours.\n";
  out += "rotation = " + degrees(c.wheel_rotation) + "\n";
  out += "range = " + degrees(c.wheel_range) + "\n\n";
  out += "[force_feedback]\n";
  out += "# 0 turns it off, 1 is the game's full strength.\n";
  out += "strength = " + real(c.ffb_strength) + "\n";
  out += "# Gamepads rumble on bumps and hits.\n";
  out += std::string("rumble = ") + (c.rumble ? "true" : "false") + "\n\n";
  out += "[background]\n";
  out += "# Read the controls while the window is in the background too (to drive several\n";
  out += "# copies of OpenGP at once): gamepads, and the keyboard on Windows.\n";
  out += std::string("input = ") + (c.background ? "true" : "false") + "\n";
  return out;
}

}  // namespace input
