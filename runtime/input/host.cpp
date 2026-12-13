// SPDX-License-Identifier: GPL-3.0-or-later

#include "input/host.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <vector>

#include "input/capture.h"
#include "input/controls_file.h"
#include "input/device.h"
#include "input/force_feedback.h"
#include "input/menu_chord.h"
#include "input/system_keys.h"
#include "os/atomic_file.h"

namespace input {

namespace {

float apply_deadzone(float v, float deadzone) {
  const float m = std::fabs(v);
  if (m <= deadzone) return 0.0f;
  return std::copysign((m - deadzone) / (1.0f - deadzone), v);
}

}  // namespace

struct HostInput::Impl {
  Config config;
  std::string path;
  MenuChord menu_chord;
  bool dirty = false;      // bindings changed since load() or save()
  bool keep_file = false;  // the file could not be read nor set aside: never overwritten
  Devices devices;
  Capture capture;             // binding an input from the menu
  float digital_steer = 0.0f;  // -1..1, keys and buttons turn it gradually
  bool pause_held = false;     // the pause control's buttons and axes, at the last poll
  bool pause_pressed = false;  // pressed since take_pause_press()
  u32 profiler_held = 0;       // the profiler's controls' inputs, at the last poll
  u32 profiler_pressed = 0;    // ... pressed since take_profiler_actions()
  std::chrono::steady_clock::time_point last_poll = std::chrono::steady_clock::now();
  triforce::Outputs outputs;
  std::chrono::steady_clock::time_point last_play{};
  bool outputs_stopped = false;  // stop_outputs(): the effects stay stopped

  // Gamepads' events come to a window in the background only if SDL is told.
  void apply_background() { SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, config.background ? "1" : "0"); }
  void open(SDL_JoystickID id);
  void close(SDL_JoystickID id);
  void play(Device& d);

  // A source's raw value: -1..1 for whole axes, 0..1 otherwise.
  float raw(const Source& s, const Device* d) const {
    switch (s.kind) {
      case Source::Kind::Key: {
        if (kSystemKeys && config.background) return system_key_down(s.index) ? 1.0f : 0.0f;
        int count = 0;
        const bool* keys = SDL_GetKeyboardState(&count);
        return s.index < count && keys[s.index] ? 1.0f : 0.0f;
      }
      case Source::Kind::PadButton: return SDL_GetGamepadButton(d->gamepad, static_cast<SDL_GamepadButton>(s.index)) ? 1.0f : 0.0f;
      case Source::Kind::PadAxis: {
        const float v = SDL_GetGamepadAxis(d->gamepad, static_cast<SDL_GamepadAxis>(s.index)) / 32767.0f;
        return std::clamp(v, -1.0f, 1.0f);
      }
      case Source::Kind::JoyButton: return SDL_GetJoystickButton(d->joystick, s.index) ? 1.0f : 0.0f;
      case Source::Kind::JoyAxis: return std::clamp(SDL_GetJoystickAxis(d->joystick, s.index) / 32767.0f, -1.0f, 1.0f);
      case Source::Kind::JoyHat: return (SDL_GetJoystickHat(d->joystick, s.index) & s.hat) ? 1.0f : 0.0f;
    }
    return 0.0f;
  }
  static bool is_axis(const Source& s) { return s.kind == Source::Kind::PadAxis || s.kind == Source::Kind::JoyAxis; }
  // Whether the device has the input at all: SDL reads one it lacks as 0,
  // which a whole-axis pedal would take as half pressed.
  static bool present(const Source& s, const Device* d) {
    if (!d) return true;
    switch (s.kind) {
      case Source::Kind::JoyAxis: return s.index < d->axes;
      case Source::Kind::JoyButton: return s.index < d->buttons;
      case Source::Kind::JoyHat: return s.index < d->hats;
      default: return true;
    }
  }
  // As a whole axis (steering): -1..1.
  float axis_value(const Source& s, const Device* d, float deadzone) const {
    float v = raw(s, d);
    if (s.invert) v = -v;
    return apply_deadzone(v, deadzone);
  }
  // Whether a joystick axis has reported where it is. Until a device sends
  // its first report SDL reads every axis as 0, the middle: a pedal that
  // rests at one end would read half pressed until it was first moved.
  static bool reported(const Source& s, const Device* d) {
    if (s.kind != Source::Kind::JoyAxis || !d || !d->joystick) return true;
    Sint16 initial = 0;
    return SDL_GetJoystickAxisInitialState(d->joystick, s.index, &initial);
  }
  // Whether a binding is for this device: one that names its device only
  // there (joysticks share their bindings).
  static bool for_device(const Source& s, const Device* d) {
    return s.device.empty() || (d && !d->gamepad && s.device == d->name);
  }
  // Whether a whole joystick axis, as a pedal or button, rests in the middle
  // on this device: a stick's or wheel's, not a pedal's, which would read
  // half pressed. A binding without a device leaves it out (older files, and
  // ones written by hand); one bound in the menu is on its own device.
  static bool rests_centred(const Source& s, const Device* d) {
    if (s.kind != Source::Kind::JoyAxis || s.range != Source::Range::Whole || !d || !d->joystick) return false;
    Sint16 initial = 0;
    return SDL_GetJoystickAxisInitialState(d->joystick, s.index, &initial) && std::abs(int{initial}) < kPedalRest;
  }
  // As a pedal or button: 0..1.
  float amount(const Source& s, const Device* d, float deadzone) const {
    if (!reported(s, d)) return 0.0f;  // at rest, wherever that is
    float v = raw(s, d);
    if (!is_axis(s)) return v;
    if (s.invert) v = -v;
    if (s.range == Source::Range::Positive) v = std::max(v, 0.0f);
    else if (s.range == Source::Range::Negative) v = std::max(-v, 0.0f);
    else if (!(s.kind == Source::Kind::PadAxis && is_trigger(s.index))) v = (v + 1.0f) * 0.5f;  // triggers are 0..1
    return std::clamp((v - deadzone) / (1.0f - deadzone), 0.0f, 1.0f);
  }
};

HostInput::HostInput() : impl_(std::make_unique<Impl>()) {}

void HostInput::stop_outputs() {
  impl_->outputs_stopped = true;
  for (auto& [id, d] : impl_->devices) {
    d.feedback.stop();
    if (d.gamepad) SDL_RumbleGamepad(d.gamepad, 0, 0, 0);
  }
}

HostInput::~HostInput() {
  if (!impl_) return;
  std::vector<SDL_JoystickID> ids;
  for (const auto& [id, d] : impl_->devices) ids.push_back(id);
  for (const SDL_JoystickID id : ids) impl_->close(id);
}

bool HostInput::load(const std::string& path, std::string* error) {
  namespace fs = std::filesystem;
  impl_->path = path;
  impl_->dirty = false;
  impl_->config = default_config();
  std::error_code ec;
  const fs::path file = os::utf8_path(path);
  if (!fs::exists(file, ec)) {
    const std::string text = config_text(impl_->config);
    os::write_file_atomically(path, text.data(), text.size());
  }
  std::string why;
  bool ok = true;
  if (std::ifstream f(file, std::ios::binary); f) {
    const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    ok = parse_config(text, &impl_->config, &why);
  }
  if (!ok) {
    // Kept aside, not overwritten by the next save: the player can fix it.
    fs::rename(file, os::utf8_path(path + ".bad"), ec);
    if (ec) {
      impl_->keep_file = true;  // never overwrite it
      if (error)
        *error = "The controls file can't be read (" + why + "), so OpenGP's defaults are in use. Changes aren't saved until it's fixed.";
    } else {
      impl_->dirty = true;
      if (error) *error = "The controls file can't be read (" + why + "), so OpenGP's defaults are in use. The old file was renamed to controls.toml.bad.";
    }
  } else if (!why.empty() && error) {
    *error = path + ": " + why;
  }
  impl_->apply_background();
  return ok;
}

bool HostInput::init(std::string* error) {
  if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD | SDL_INIT_JOYSTICK)) {
    if (error) *error = SDL_GetError();
    return false;
  }
  SDL_InitSubSystem(SDL_INIT_HAPTIC);  // optional
  return true;
}

void HostInput::handle_event(const SDL_Event& e) {
  if (e.type == SDL_EVENT_JOYSTICK_ADDED) impl_->open(e.jdevice.which);
  else if (e.type == SDL_EVENT_JOYSTICK_REMOVED) impl_->close(e.jdevice.which);
  // Pause keys go by their key presses, which a poll can miss if they are
  // quick (the game's controls are held). The profiler's actions are quick
  // presses too: a key, or a button on a controller.
  auto press = [&](const Bindings& b, Source::Kind kind, int index, const Device* d = nullptr) {
    for (std::size_t c = kProfilerFirst; c < kControlCount; ++c)
      for (const Source& s : b.sources[c])
        if (s.kind == kind && s.index == index && Impl::for_device(s, d))
          impl_->profiler_pressed |= 1u << (c - kProfilerFirst);
  };
  if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat) {
    for (const Source& s : impl_->config.of(DeviceKind::Keyboard).sources[kPause])
      if (s.kind == Source::Kind::Key && s.index == static_cast<int>(e.key.scancode)) impl_->pause_pressed = true;
    press(impl_->config.of(DeviceKind::Keyboard), Source::Kind::Key, e.key.scancode);
  } else if (e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
    press(impl_->config.of(DeviceKind::Gamepad), Source::Kind::PadButton, e.gbutton.button);
  } else if (e.type == SDL_EVENT_JOYSTICK_BUTTON_DOWN) {
    const auto it = impl_->devices.find(e.jbutton.which);
    press(impl_->config.of(DeviceKind::Joystick), Source::Kind::JoyButton, e.jbutton.button,
          it != impl_->devices.end() ? &it->second : nullptr);
  }
}

void HostInput::Impl::open(SDL_JoystickID id) {
  if (devices.count(id)) return;
  Device d;
  if (SDL_IsGamepad(id)) {
    d.gamepad = SDL_OpenGamepad(id);
    if (d.gamepad) d.joystick = SDL_GetGamepadJoystick(d.gamepad);
  } else {
    d.joystick = SDL_OpenJoystick(id);
  }
  if (!d.joystick) return;
  d.wheel = SDL_GetJoystickType(d.joystick) == SDL_JOYSTICK_TYPE_WHEEL;
  d.axes = SDL_GetNumJoystickAxes(d.joystick);
  d.buttons = SDL_GetNumJoystickButtons(d.joystick);
  d.hats = SDL_GetNumJoystickHats(d.joystick);
  d.centred.assign(static_cast<std::size_t>(std::max(d.axes, 0)), false);
  if (const char* joystick_name = SDL_GetJoystickName(d.joystick)) d.name = trim(joystick_name);
  const char* name = d.gamepad ? SDL_GetGamepadName(d.gamepad) : d.name.c_str();
  std::fprintf(stderr, "[input] %s connected: %s\n", d.gamepad ? "gamepad" : "joystick", name && *name ? name : "?");
  d.feedback.open(d.joystick);
  devices[id] = d;
  play(devices[id]);
}

void HostInput::Impl::close(SDL_JoystickID id) {
  const auto it = devices.find(id);
  if (it == devices.end()) return;
  Device& d = it->second;
  d.feedback.close();
  if (d.gamepad) SDL_CloseGamepad(d.gamepad);
  else if (d.joystick) SDL_CloseJoystick(d.joystick);
  devices.erase(it);
}

// The game's forces on one device: a wheel's effects, or a gamepad's rumble.
void HostInput::Impl::play(Device& d) {
  const Forces forces = wheel_forces(outputs, config.ffb_strength);
  if (d.feedback.play(forces)) return;
  if (d.gamepad && config.rumble) rumble(d.gamepad, forces.roll);
}

void HostInput::set_outputs(const triforce::Outputs& outputs) {
  Impl& m = *impl_;
  const triforce::Outputs previous = m.outputs;
  m.outputs = outputs;
  const bool changed = previous.centering != outputs.centering || previous.friction != outputs.friction ||
                       previous.roll != outputs.roll;
  const auto now = std::chrono::steady_clock::now();
  if (!m.outputs_stopped) {
    for (auto& [id, d] : m.devices) d.feedback.keep(now);
  }
  // Rumble runs out by itself, so it is renewed while it lasts.
  const bool renew = now - m.last_play > std::chrono::milliseconds(150);
  if (!changed && !renew) return;
  m.last_play = now;
  for (auto& [id, d] : m.devices) {
    if (changed || (d.gamepad && !d.feedback.haptic())) m.play(d);
  }
}

triforce::Controls HostInput::poll() {
  Impl& m = *impl_;
  const auto now = std::chrono::steady_clock::now();
  const float dt = std::min(std::chrono::duration<float>(now - m.last_poll).count(), 0.1f);
  m.last_poll = now;

  std::array<float, kControlCount> amount{};  // strongest input for each control
  float steer_axis = 0.0f;
  // With a steering wheel connected, the joysticks' steering comes from
  // wheels only: the same [joystick] bindings apply to every joystick, and a
  // separate set of pedals, a handbrake or a throttle could otherwise turn
  // the wheel by its own axis 0.
  bool have_wheel = false;
  for (const auto& [id, d] : m.devices) have_wheel |= !d.gamepad && d.wheel;
  auto gather = [&](const Bindings& b, Device* d) {
    for (std::size_t c = 0; c < kControlCount; ++c) {
      if (c == kPause && !d) continue;  // pause keys: see handle_event()
      for (const Source& s : b.sources[c]) {
        if (!Impl::present(s, d) || !Impl::for_device(s, d)) continue;
        if (c == kSteer) {
          if (!Impl::is_axis(s)) continue;
          if (s.device.empty() && d && !d->gamepad && have_wheel && !d->wheel) continue;
          float v = m.axis_value(s, d, b.deadzone);
          // Wheels and other controllers: the wheel's range (gamepads' sticks have none).
          if (d && !d->gamepad) v = wheel_steering(v, m.config.wheel_rotation, m.config.wheel_range);
          if (std::fabs(v) > std::fabs(steer_axis)) steer_axis = v;
        } else {
          if (s.device.empty() && Impl::rests_centred(s, d)) {
            if (!d->centred[static_cast<std::size_t>(s.index)]) {
              d->centred[static_cast<std::size_t>(s.index)] = true;
              std::fprintf(stderr,
                           "[input] %s: \"%s\" leaves out %s, whose axis %d rests in the middle (bind it in "
                           "Controls to choose its device)\n",
                           kControlNames[c], source_name(s).c_str(), d->name.c_str(), s.index);
            }
            continue;
          }
          amount[c] = std::max(amount[c], m.amount(s, d, c == kGas || c == kBrake ? b.deadzone : 0.0f));
        }
      }
    }
  };
  gather(m.config.of(DeviceKind::Keyboard), nullptr);
  for (auto& [id, d] : m.devices) gather(m.config.of(d.gamepad ? DeviceKind::Gamepad : DeviceKind::Joystick), &d);

  // Digital steering (and half axes) turns gradually, and recentres faster.
  const float target = amount[kSteerRight] - amount[kSteerLeft];
  const float step = m.config.steer_speed * dt * ((target == 0.0f || target * m.digital_steer < 0.0f) ? 2.0f : 1.0f);
  if (m.digital_steer < target) m.digital_steer = std::min(m.digital_steer + step, target);
  else m.digital_steer = std::max(m.digital_steer - step, target);
  const float steer = std::clamp(steer_axis + m.digital_steer, -1.0f, 1.0f);

  triforce::Controls c;
  c.steering = steer;
  c.gas = amount[kGas];
  c.brake = amount[kBrake];
  c.item = amount[kItem] > 0.5f;
  c.cancel = amount[kCancel] > 0.5f;
  c.start = amount[kStart] > 0.5f;
  c.coin = amount[kCoin] > 0.5f;
  c.test = amount[kTest] > 0.5f;
  c.service = amount[kService] > 0.5f;

  // Back + Start opens the menu (see menu_chord.h): the first of the two is
  // held back from the game for a moment.
  bool half = false, both = false;
  for (const auto& [id, d] : m.devices) {
    if (!d.gamepad) continue;
    const bool back = SDL_GetGamepadButton(d.gamepad, SDL_GAMEPAD_BUTTON_BACK);
    const bool start = SDL_GetGamepadButton(d.gamepad, SDL_GAMEPAD_BUTTON_START);
    both |= back && start;
    half |= back != start;
  }
  m.menu_chord.filter(half, both, now, &c);

  const bool pause = amount[kPause] > 0.5f;
  if (pause && !m.pause_held) m.pause_pressed = true;
  m.pause_held = pause;

  // The profiler's actions, from held keys, buttons and axes. Like the pause
  // control, their quick key and button presses are also caught by
  // handle_event(); here they are seen as edges, so holding one does not
  // repeat it. While an input is being chosen for a control (the menu's
  // capture), what is pressed is for the capture: no action.
  u32 profiler = 0;
  for (std::size_t c = kProfilerFirst; c < kControlCount; ++c)
    if (amount[c] > 0.5f) profiler |= 1u << (c - kProfilerFirst);
  if (!m.capture.active()) m.profiler_pressed |= profiler & ~m.profiler_held;
  m.profiler_held = profiler;
  return c;
}

u32 HostInput::take_profiler_actions() {
  const u32 actions = impl_->profiler_pressed;
  impl_->profiler_pressed = 0;
  return actions;
}

bool HostInput::take_pause_press() {
  const bool pressed = impl_->pause_pressed;
  impl_->pause_pressed = false;
  return pressed;
}

// ---- Seeing and changing the bindings ------------------------------------------------------

const char* HostInput::control_name(std::size_t control) { return control < kControlCount ? kControlNames[control] : ""; }
const char* HostInput::control_label(std::size_t control) { return control < kControlCount ? kControlLabels[control] : ""; }
bool HostInput::control_is_axis(std::size_t control) { return control == kSteer; }

std::vector<std::string> HostInput::bindings(DeviceKind kind, std::size_t control) const {
  std::vector<std::string> names;
  if (control >= kControlCount) return names;
  for (const Source& source : impl_->config.of(kind).sources[control]) names.push_back(source_name(source));
  return names;
}

std::vector<std::string> HostInput::binding_labels(DeviceKind kind, std::size_t control) const {
  std::vector<std::string> names;
  if (control >= kControlCount) return names;
  for (const Source& source : impl_->config.of(kind).sources[control]) {
    std::string name;
    if (source.kind == Source::Kind::Key) {
      // As in key events: Latin letters on non-Latin layouts and the digits on
      // a French number row (SDL_HINT_KEYCODE_OPTIONS), which is what the key
      // caps of a game's controls are usually called by.
      const SDL_Keycode key = SDL_GetKeyFromScancode(static_cast<SDL_Scancode>(source.index), SDL_KMOD_NONE, true);
      if (key == SDLK_RETURN) name = "Enter";  // as most keyboards print it (SDL says Return)
      else if (const char* n = SDL_GetKeyName(key)) name = n;
    }
    if (name.empty()) name = input_name(source);
    if (!source.device.empty()) name += " (" + source.device + ")";
    names.push_back(name);
  }
  return names;
}

void HostInput::remove_binding(DeviceKind kind, std::size_t control, std::size_t index) {
  if (control >= kControlCount) return;
  auto& sources = impl_->config.of(kind).sources[control];
  if (index >= sources.size()) return;
  sources.erase(sources.begin() + static_cast<std::ptrdiff_t>(index));
  impl_->dirty = true;
}

void HostInput::start_capture(DeviceKind kind, std::size_t control) {
  impl_->capture.cancel();
  if (control < kControlCount) impl_->capture.start(kind, control, impl_->devices);
}

void HostInput::cancel_capture() { impl_->capture.cancel(); }
bool HostInput::capturing() const { return impl_->capture.active(); }

bool HostInput::capture_event(const SDL_Event& event) {
  Impl& m = *impl_;
  std::optional<Source> chosen;
  const bool used = m.capture.event(event, m.devices, &chosen);
  if (chosen && add_source(&m.config.of(m.capture.kind()).sources[m.capture.control()], *chosen)) m.dirty = true;
  return used;
}

float HostInput::force_feedback() const { return impl_->config.ffb_strength; }
void HostInput::set_force_feedback(float strength) {
  if (!kForceFeedback.set(&impl_->config.ffb_strength, strength)) return;
  impl_->dirty = true;
  for (auto& [id, d] : impl_->devices) impl_->play(d);
}

float HostInput::steer_speed() const { return impl_->config.steer_speed; }
void HostInput::set_steer_speed(float speed) {
  if (kSteerSpeed.set(&impl_->config.steer_speed, speed)) impl_->dirty = true;
}

float HostInput::wheel_steering(float axis, float rotation, float range) {
  if (!(range > 0.0f) || !(range < rotation)) return axis;
  return std::clamp(axis * (rotation / range), -1.0f, 1.0f);
}

float HostInput::wheel_rotation() const { return impl_->config.wheel_rotation; }
void HostInput::set_wheel_rotation(float degrees) {
  Config& c = impl_->config;
  // A range as far as the whole rotation stays so (the game's wheel turns as
  // far as this one); another stays as it is, within the new rotation.
  const bool whole = c.wheel_range >= c.wheel_rotation;
  if (!kWheelDegrees.set(&c.wheel_rotation, degrees)) return;
  c.wheel_range = whole ? c.wheel_rotation : std::min(c.wheel_range, c.wheel_rotation);
  impl_->dirty = true;
}

float HostInput::wheel_range() const { return impl_->config.wheel_range; }
void HostInput::set_wheel_range(float degrees) {
  Config& c = impl_->config;
  if (Bounds{kWheelDegrees.min, c.wheel_rotation}.set(&c.wheel_range, degrees)) impl_->dirty = true;
}

bool HostInput::background_input() const { return impl_->config.background; }
void HostInput::set_background_input(bool on) {
  if (on == impl_->config.background) return;
  impl_->config.background = on;
  impl_->apply_background();
  impl_->dirty = true;
}

bool HostInput::background_keyboard() { return kSystemKeys; }

float HostInput::deadzone(DeviceKind kind) const { return impl_->config.of(kind).deadzone; }
void HostInput::set_deadzone(DeviceKind kind, float deadzone) {
  if (kDeadzone.set(&impl_->config.of(kind).deadzone, deadzone)) impl_->dirty = true;
}

void HostInput::restore_defaults() {
  impl_->config = default_config();
  impl_->apply_background();
  impl_->dirty = true;
}

bool HostInput::save(std::string* error) {
  Impl& m = *impl_;
  if (!m.dirty || m.path.empty() || m.keep_file) return true;
  const std::string text = config_text(m.config);
  if (!os::write_file_atomically(m.path, text.data(), text.size(), error)) return false;
  m.dirty = false;
  return true;
}

const std::string& HostInput::path() const { return impl_->path; }

}  // namespace input
