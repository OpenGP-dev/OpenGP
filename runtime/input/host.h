// SPDX-License-Identifier: GPL-3.0-or-later
//
// The player's input devices: the keyboard, game controllers and wheels
// (through SDL3), mapped onto the cabinet's controls, with the cabinet's
// force feedback played back on them.
//
// Bindings come from a TOML file (user/controls.toml), which is written with
// the defaults (see kDefaultConfig in host.cpp) the first time. Every
// connected device works at once. Joysticks share one set of bindings, and
// one bound in the menu works only on the device it was bound on.
//
// Force feedback: wheels with haptics get the game's centering spring,
// friction and roll (a push to one side); gamepads rumble when it is strong.
#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "triforce/io_ports.h"

union SDL_Event;

namespace input {

using namespace gekko;

class HostInput {
 public:
  HostInput();
  ~HostInput();
  HostInput(const HostInput&) = delete;
  HostInput& operator=(const HostInput&) = delete;

  // Reads the bindings from `path`, writing the defaults there first if the
  // file does not exist. On error the defaults are used.
  bool load(const std::string& path, std::string* error);

  // Starts SDL's gamepad, joystick and haptic support.
  bool init(std::string* error);

  // Connects and disconnects controllers, and sees the pause keys pressed.
  void handle_event(const SDL_Event& event);

  // Reads the devices. Call about once a frame, on the thread that owns the
  // window.
  triforce::Controls poll();

  // Whether the pause control (OpenGP's own) was pressed since the last call:
  // its keys as handle_event() sees them, its buttons and axes as poll()
  // reads them.
  bool take_pause_press();

  // Live performance overlay, bound like the cabinet's controls.
  enum ProfilerAction : u32 { kProfilerOverlay = 1u << 0 };
  u32 take_profiler_actions();

  // Plays the cabinet's outputs (wheel forces) on the devices.
  void set_outputs(const triforce::Outputs& outputs);

  // ---- Seeing and changing the bindings (the menu) ----

  enum class DeviceKind { Keyboard, Gamepad, Joystick };
  // The cabinet's controls come first, then the profiler's.
  static constexpr std::size_t kCabinetControlCount = 12;
  static constexpr std::size_t kProfilerFirst = kCabinetControlCount;
  static constexpr std::size_t kControlCount = 13;
  // A control's name in the file ("gas") and in the menu ("Gas").
  static const char* control_name(std::size_t control);
  static const char* control_label(std::size_t control);
  // Steering takes whole axes; the other controls take keys, buttons and
  // half axes (and whole axes as pedals).
  static bool control_is_axis(std::size_t control);

  // A control's inputs on one kind of device, named as in the file.
  std::vector<std::string> bindings(DeviceKind kind, std::size_t control) const;
  // The same, named for the player: keys as the keyboard's layout prints them
  // (the file keeps the key's place, so "Q" on a QWERTY keyboard shows as "A"
  // on an AZERTY one), and a joystick's device after its input
  // ("-axis2 (FANATEC Wheel)").
  std::vector<std::string> binding_labels(DeviceKind kind, std::size_t control) const;
  void remove_binding(DeviceKind kind, std::size_t control, std::size_t index);
  // Waits for the next input of that kind (a key, a button, a hat, or an
  // axis moved well away from where it was) and adds it to the control; a
  // joystick's, with its device (replacing the same input without one).
  // Esc cancels.
  void start_capture(DeviceKind kind, std::size_t control);
  void cancel_capture();
  bool capturing() const;
  // Gives an event to an ongoing capture. Returns true if it used the event
  // (the menu and the game should not see it).
  bool capture_event(const SDL_Event& event);

  float force_feedback() const;  // 0 (off) to 2
  void set_force_feedback(float strength);
  // Connected joysticks that receive force feedback under the current bindings.
  std::vector<std::string> force_feedback_devices() const;
  float steer_speed() const;     // full turns per second for keys and buttons
  void set_steer_speed(float speed);
  float deadzone(DeviceKind kind) const;
  void set_deadzone(DeviceKind kind, float deadzone);
  // Steering wheels (the joystick bindings' steering): the wheel's rotation
  // from lock to lock, in degrees, as its driver sets it, and how far it is
  // turned for full lock in the game (no more than its rotation). A range of
  // 270 on a 900-degree wheel steers like an arcade cabinet's.
  float wheel_rotation() const;
  // A range as far as the whole rotation stays so; another stays as it is,
  // within the new rotation.
  void set_wheel_rotation(float degrees);
  float wheel_range() const;
  void set_wheel_range(float degrees);
  // A wheel's steering axis (-1..1 over its whole rotation) as the game gets
  // it: full lock once the wheel has turned `range` of its `rotation`.
  static float wheel_steering(float axis, float rotation, float range);
  // Reads the controls while the window is in the background too, so that
  // several OpenGPs on one computer can be driven at once: gamepads
  // everywhere, the keyboard on Windows.
  bool background_input() const;
  void set_background_input(bool on);
  static bool background_keyboard();  // whether this system reads the keyboard in the background
  void restore_defaults();

  // Writes the bindings back to the file load() read, if they changed.
  bool save(std::string* error);

  // Stops every force and rumble at once: for a process about to end without
  // destructors (a wheel would otherwise keep its last force).
  void stop_outputs();
  const std::string& path() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace input
