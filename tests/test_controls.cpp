// SPDX-License-Identifier: GPL-3.0-or-later
//
// The player's controls (runtime/input/host.h): reading user/controls.toml,
// changing bindings as the menu does, and writing the file back.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <SDL3/SDL.h>

#include <filesystem>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "input/host.h"
#include "test_temp.h"

namespace fs = std::filesystem;
using input::HostInput;
using Kind = HostInput::DeviceKind;

namespace {

fs::path temp_file(const char* name) {
  static const fs::path dir = opengp_test::temp_dir("controls");
  fs::remove(dir / name);
  return dir / name;
}

std::size_t control(const char* name) {
  for (std::size_t c = 0; c < HostInput::kControlCount; ++c)
    if (std::string(HostInput::control_name(c)) == name) return c;
  FAIL("no control " << name);
  return 0;
}

using Names = std::vector<std::string>;

}  // namespace

TEST_CASE("the defaults are written the first time and read back") {
  const fs::path path = temp_file("defaults.toml");
  HostInput in;
  std::string error;
  REQUIRE_MESSAGE(in.load(path.string(), &error), error);
  CHECK(fs::exists(path));
  CHECK(in.bindings(Kind::Keyboard, control("gas")) == Names{"Up", "W"});
  CHECK(in.bindings(Kind::Gamepad, control("steer")) == Names{"leftx"});
  CHECK(in.bindings(Kind::Joystick, control("steer")) == Names{"axis0"});
}

TEST_CASE("performance overlay defaults survive an older controls file without recording actions") {
  const fs::path path = temp_file("old-performance.toml");
  std::ofstream(path) << "[keyboard]\ngas = [\"W\"]\n";
  HostInput in;
  std::string error;
  REQUIRE(in.load(path.string(), &error));
  CHECK(in.bindings(Kind::Keyboard, control("profile_overlay")) == Names{"F7"});
  for (std::size_t c = 0; c < HostInput::kControlCount; ++c) {
    CHECK(std::string(HostInput::control_name(c)) != "profile_toggle");
    CHECK(std::string(HostInput::control_name(c)) != "profile_mark");
    CHECK(std::string(HostInput::control_name(c)) != "profile_capture");
  }
  SDL_Event e{};
  e.type = SDL_EVENT_KEY_DOWN;
  e.key.scancode = SDL_SCANCODE_F7;
  in.handle_event(e);
  CHECK(in.take_profiler_actions() == HostInput::kProfilerOverlay);
  CHECK(in.take_profiler_actions() == 0);
  e.key.repeat = true;
  in.handle_event(e);
  CHECK(in.take_profiler_actions() == 0);
  e.key.repeat = false;
  for (const auto key : {SDL_SCANCODE_F8, SDL_SCANCODE_F9, SDL_SCANCODE_F10}) {
    e.key.scancode = key;
    in.handle_event(e);
    CHECK(in.take_profiler_actions() == 0);
  }
}

TEST_CASE("changed bindings survive saving") {
  const fs::path path = temp_file("changed.toml");
  std::ofstream(path) << "[keyboard]\ngas = [\"Left Shift\"]\n[joystick]\ngas = [\"-axis2\"]\nbrake = [\"axis1+\", \"hat0up\"]\n";
  HostInput in;
  std::string error;
  REQUIRE_MESSAGE(in.load(path.string(), &error), error);
  CHECK(in.bindings(Kind::Keyboard, control("gas")) == Names{"Left Shift"});
  CHECK(in.bindings(Kind::Keyboard, control("brake")) == Names{"Down", "S"});  // not in the file: the default
  CHECK(in.bindings(Kind::Joystick, control("brake")) == Names{"axis1+", "hat0up"});

  // Remove one, add a key and a joystick axis the way the menu does.
  in.remove_binding(Kind::Joystick, control("brake"), 0);
  in.start_capture(Kind::Keyboard, control("item"));
  CHECK(in.capturing());
  SDL_Event e{};
  e.type = SDL_EVENT_KEY_DOWN;
  e.key.scancode = SDL_SCANCODE_Q;
  CHECK(in.capture_event(e));
  CHECK_FALSE(in.capturing());
  in.start_capture(Kind::Joystick, control("gas"));
  e = {};
  e.type = SDL_EVENT_JOYSTICK_AXIS_MOTION;
  e.jaxis.axis = 3;
  e.jaxis.value = 5000;  // too small a move
  CHECK(in.capture_event(e));
  CHECK(in.capturing());
  e.jaxis.value = 30000;  // an axis resting in the middle, moved up: half of it
  CHECK(in.capture_event(e));
  CHECK_FALSE(in.capturing());
  // Esc cancels.
  in.start_capture(Kind::Keyboard, control("coin"));
  e = {};
  e.type = SDL_EVENT_KEY_DOWN;
  e.key.scancode = SDL_SCANCODE_ESCAPE;
  CHECK(in.capture_event(e));
  CHECK_FALSE(in.capturing());
  in.set_force_feedback(0.5f);
  CHECK_FALSE(in.background_input());
  in.set_background_input(true);

  REQUIRE_MESSAGE(in.save(&error), error);
  HostInput again;
  REQUIRE_MESSAGE(again.load(path.string(), &error), error);
  CHECK(again.bindings(Kind::Keyboard, control("gas")) == Names{"Left Shift"});
  CHECK(again.bindings(Kind::Keyboard, control("item")) == Names{"Space", "J", "Q"});
  CHECK(again.bindings(Kind::Keyboard, control("coin")) == Names{"5", "C"});
  CHECK(again.bindings(Kind::Joystick, control("gas")) == Names{"-axis2", "axis3+"});
  CHECK(again.bindings(Kind::Joystick, control("brake")) == Names{"hat0up"});
  CHECK(again.force_feedback() == doctest::Approx(0.5f));
  CHECK(again.background_input());

  // The comments at the top are kept.
  std::ifstream f(path);
  std::string first;
  std::getline(f, first);
  CHECK(first.rfind("# OpenGP controls", 0) == 0);
}

TEST_CASE("a wheel's range: full lock in less of its rotation") {
  // Untouched: a range as far as the rotation, or no range at all.
  CHECK(HostInput::wheel_steering(0.5f, 900, 900) == doctest::Approx(0.5f));
  CHECK(HostInput::wheel_steering(-1.0f, 900, 900) == doctest::Approx(-1.0f));
  CHECK(HostInput::wheel_steering(0.25f, 900, 0) == doctest::Approx(0.25f));
  // 270 of 900 degrees: 45 degrees right is a third of the way, 135 is full lock.
  CHECK(HostInput::wheel_steering(0.1f, 900, 270) == doctest::Approx(1.0f / 3.0f));
  CHECK(HostInput::wheel_steering(-0.3f, 900, 270) == doctest::Approx(-1.0f));
  CHECK(HostInput::wheel_steering(0.8f, 900, 270) == doctest::Approx(1.0f));  // past it: still full lock
  CHECK(HostInput::wheel_steering(0.0f, 900, 270) == doctest::Approx(0.0f));

  const fs::path path = temp_file("wheel.toml");
  HostInput in;
  std::string error;
  REQUIRE_MESSAGE(in.load(path.string(), &error), error);
  CHECK(in.wheel_rotation() == doctest::Approx(900.0f));
  CHECK(in.wheel_range() == doctest::Approx(900.0f));
  // A range as far as the rotation follows it; another stays as it is.
  in.set_wheel_rotation(1080);
  CHECK(in.wheel_range() == doctest::Approx(1080.0f));
  in.set_wheel_range(270);
  in.set_wheel_rotation(900);
  CHECK(in.wheel_range() == doctest::Approx(270.0f));
  in.set_wheel_rotation(200);  // the range is no more than the rotation
  CHECK(in.wheel_range() == doctest::Approx(200.0f));
  in.set_wheel_rotation(900);
  in.set_wheel_range(2000);
  CHECK(in.wheel_range() == doctest::Approx(900.0f));
  in.set_wheel_range(10);
  CHECK(in.wheel_range() == doctest::Approx(90.0f));
  in.set_wheel_range(std::numeric_limits<float>::quiet_NaN());
  CHECK(in.wheel_range() == doctest::Approx(90.0f));
  in.set_wheel_range(270);
  REQUIRE_MESSAGE(in.save(&error), error);

  {
    std::ifstream f(path);
    const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    CHECK(text.find("\n[wheel]\n# Steering wheels ([joystick]): how far yours turns") != std::string::npos);
    CHECK(text.find("\nrotation = 900\nrange = 270\n\n[force_feedback]") != std::string::npos);
    if (std::getenv("OPENGP_PRINT_CONTROLS")) MESSAGE(text);
  }
  HostInput again;
  REQUIRE_MESSAGE(again.load(path.string(), &error), error);
  CHECK(again.wheel_rotation() == doctest::Approx(900.0f));
  CHECK(again.wheel_range() == doctest::Approx(270.0f));

  // By hand: a range past the rotation is the rotation; nan and out of bounds are left out or clamped.
  std::ofstream(path) << "[wheel]\nrotation = 540\nrange = 720\n";
  HostInput hand;
  REQUIRE_MESSAGE(hand.load(path.string(), &error), error);
  CHECK(hand.wheel_rotation() == doctest::Approx(540.0f));
  CHECK(hand.wheel_range() == doctest::Approx(540.0f));
  std::ofstream(path) << "[wheel]\nrotation = nan\nrange = 5\n";
  HostInput bad;
  REQUIRE_MESSAGE(bad.load(path.string(), &error), error);
  CHECK(bad.wheel_rotation() == doctest::Approx(900.0f));
  CHECK(bad.wheel_range() == doctest::Approx(90.0f));
}

TEST_CASE("a bad entry costs only itself, and a broken file is kept aside") {
  const fs::path path = temp_file("bad.toml");
  // An input name it does not know, and nan, which TOML allows.
  std::ofstream(path) << "[keyboard]\ngas = [\"Left Shift\", \"NoSuchKey\"]\n[gamepad]\ndeadzone = nan\n"
                         "[force_feedback]\nstrength = nan\n";
  HostInput in;
  std::string error;
  CHECK(in.load(path.string(), &error));
  CHECK(error.find("NoSuchKey") != std::string::npos);
  CHECK(in.bindings(Kind::Keyboard, control("gas")) == Names{"Left Shift"});
  CHECK(in.deadzone(Kind::Gamepad) == doctest::Approx(0.12f));  // the default's, not nan
  CHECK(in.force_feedback() == doctest::Approx(1.0f));
  in.set_deadzone(Kind::Gamepad, std::numeric_limits<float>::quiet_NaN());
  CHECK(in.deadzone(Kind::Gamepad) == in.deadzone(Kind::Gamepad));  // not NaN

  // A key SDL has no name for is not bound: capture keeps waiting.
  in.start_capture(Kind::Keyboard, control("item"));
  SDL_Event e{};
  e.type = SDL_EVENT_KEY_DOWN;
  e.key.scancode = SDL_SCANCODE_UNKNOWN;
  CHECK(in.capture_event(e));
  CHECK(in.capturing());

  // A file that cannot be parsed is kept as .bad, and the defaults are used.
  const fs::path broken = temp_file("broken.toml");
  fs::remove(fs::path(broken.string() + ".bad"));
  std::ofstream(broken) << "[keyboard\ngas = ";
  HostInput again;
  CHECK_FALSE(again.load(broken.string(), &error));
  CHECK(fs::exists(fs::path(broken.string() + ".bad")));
  CHECK(again.bindings(Kind::Keyboard, control("gas")) == Names{"Up", "W"});
}

// ---- Pedals (an SDL virtual joystick) ----

namespace {

// A virtual joystick with three axes and no buttons (a set of pedals).
struct VirtualPedals {
  SDL_JoystickID id = 0;
  SDL_Joystick* joystick = nullptr;
  explicit VirtualPedals(const char* name = "OpenGP test pedals") {
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_UNKNOWN;
    desc.naxes = 3;
    desc.name = name;
    id = SDL_AttachVirtualJoystick(&desc);
    if (id) joystick = SDL_OpenJoystick(id);
  }
  ~VirtualPedals() {
    if (joystick) SDL_CloseJoystick(joystick);
    if (id) SDL_DetachVirtualJoystick(id);
  }
  void set(int axis, Sint16 value) { SDL_SetJoystickVirtualAxis(joystick, axis, value); }
};

// A virtual steering wheel with 3 axes (wheel, brake, gas), 12 buttons, and 1 hat.
struct VirtualWheel {
  SDL_JoystickID id = 0;
  SDL_Joystick* joystick = nullptr;
  explicit VirtualWheel(const char* name = "Logitech G29 Driving Force Racing Wheel",
                        Uint16 type = SDL_JOYSTICK_TYPE_WHEEL, int naxes = 3, int nbuttons = 12, int nhats = 1) {
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = type;
    desc.naxes = static_cast<Uint16>(naxes);
    desc.nbuttons = static_cast<Uint16>(nbuttons);
    desc.nhats = static_cast<Uint16>(nhats);
    desc.name = name;
    id = SDL_AttachVirtualJoystick(&desc);
    if (id) joystick = SDL_OpenJoystick(id);
  }
  ~VirtualWheel() {
    if (joystick) SDL_CloseJoystick(joystick);
    if (id) SDL_DetachVirtualJoystick(id);
  }
  void set_axis(int axis, Sint16 value) { SDL_SetJoystickVirtualAxis(joystick, axis, value); }
  void set_button(int button, bool down) { SDL_SetJoystickVirtualButton(joystick, button, down); }
  void set_hat(int hat, Uint8 value) { SDL_SetJoystickVirtualHat(joystick, hat, value); }
};

void drain_events() {
  SDL_UpdateJoysticks();
  SDL_Event e;
  while (SDL_PollEvent(&e)) {}
}

void pump(HostInput& in) {
  SDL_UpdateJoysticks();
  SDL_Event e;
  while (SDL_PollEvent(&e)) {
    if (in.capturing() && in.capture_event(e)) continue;
    in.handle_event(e);
  }
}

void pump_all(std::initializer_list<HostInput*> inputs) {
  SDL_UpdateJoysticks();
  SDL_Event e;
  while (SDL_PollEvent(&e)) {
    for (HostInput* in : inputs) {
      if (in->capturing() && in->capture_event(e)) continue;
      in->handle_event(e);
    }
  }
}

}  // namespace

TEST_CASE("a pedal reads released until it reports, and binds the right way round") {
  const fs::path path = temp_file("pedals.toml");
  std::ofstream(path) << "[keyboard]\ngas = []\nbrake = []\n[joystick]\ngas = [\"-axis2\"]\n";
  HostInput in;
  std::string error;
  REQUIRE_MESSAGE(in.load(path.string(), &error), error);
  if (!in.init(&error)) {
    MESSAGE("no joystick support here: " << error);
    return;
  }
  {
    VirtualPedals pedals;
    REQUIRE(pedals.joystick);
    pump(in);
    // No report yet: SDL reads 0, half way, but the pedal is released.
    CHECK(in.poll().gas == 0.0f);
    // Released, resting at the top ("-axis2"), then pressed all the way.
    pedals.set(2, 32767);
    pump(in);
    CHECK(in.poll().gas == doctest::Approx(0.0f));
    pedals.set(2, -32768);
    pump(in);
    CHECK(in.poll().gas == doctest::Approx(1.0f));
  }
  pump(in);

  // Binding the brake from the menu, on pedals that haven't reported yet:
  // axis 1 rests at the top. Its first report sets where it rests; pressing
  // it then binds the whole axis, turned around.
  VirtualPedals fresh;
  REQUIRE(fresh.joystick);
  pump(in);
  in.start_capture(Kind::Joystick, control("brake"));
  fresh.set(1, 32767);
  pump(in);
  CHECK(in.capturing());  // a first report is not a press
  fresh.set(1, -32768);
  pump(in);
  CHECK_FALSE(in.capturing());
  CHECK(in.bindings(Kind::Joystick, control("brake")) == Names{"-axis1 @ OpenGP test pedals"});
}

TEST_CASE("a joystick input can name its device, and keeps it when saved") {
  const fs::path path = temp_file("devices.toml");
  std::ofstream(path) << "[keyboard]\nitem = [\"Space @ Keyboard\"]\n"
                         "[joystick]\ngas = [\"-axis2 @ FANATEC Wheel\", \"axis1+@ Odd \\\"Box\\\" @ 2\"]\n"
                         "brake = [\"button3 @ \", \"hat0up @ Pad\"]\n";
  HostInput in;
  std::string error;
  REQUIRE_MESSAGE(in.load(path.string(), &error), error);
  // A device is the joystick's only, and not an empty one.
  CHECK(error.find("Space @ Keyboard") != std::string::npos);
  CHECK(error.find("button3 @") != std::string::npos);
  CHECK(in.bindings(Kind::Joystick, control("gas")) == Names{"-axis2 @ FANATEC Wheel", "axis1+ @ Odd \"Box\" @ 2"});
  CHECK(in.binding_labels(Kind::Joystick, control("gas")) == Names{"-axis2 (FANATEC Wheel)", "axis1+ (Odd \"Box\" @ 2)"});
  CHECK(in.bindings(Kind::Joystick, control("brake")) == Names{"hat0up @ Pad"});

  in.remove_binding(Kind::Joystick, control("brake"), 0);
  REQUIRE_MESSAGE(in.save(&error), error);
  HostInput again;
  error.clear();
  REQUIRE_MESSAGE(again.load(path.string(), &error), error);
  CHECK(error.empty());
  CHECK(again.bindings(Kind::Joystick, control("gas")) == Names{"-axis2 @ FANATEC Wheel", "axis1+ @ Odd \"Box\" @ 2"});
  CHECK(again.bindings(Kind::Joystick, control("brake")).empty());
}

TEST_CASE("another joystick's axis doesn't press the pedals (issue #19)") {
  // Gas bound in the menu, on the pedals; brake from an older file, on every
  // joystick.
  const fs::path path = temp_file("two-devices.toml");
  std::ofstream(path) << "[keyboard]\ngas = []\nbrake = []\n"
                         "[joystick]\nsteer = []\ngas = [\"-axis2 @ OpenGP test pedals\"]\nbrake = [\"-axis1\"]\n";
  HostInput in;
  std::string error;
  REQUIRE_MESSAGE(in.load(path.string(), &error), error);
  if (!in.init(&error)) {
    MESSAGE("no joystick support here: " << error);
    return;
  }
  VirtualPedals pedals;
  VirtualPedals stick("OpenGP test stick");  // its axes rest in the middle
  REQUIRE(pedals.joystick);
  REQUIRE(stick.joystick);
  pedals.set(1, 32767);  // released
  pedals.set(2, 32767);
  stick.set(0, 200);  // a virtual joystick reports all its axes: 200, 0, 0
  pump(in);
  // The stick's axes, at rest, would read half pressed for both.
  triforce::Controls c = in.poll();
  CHECK(c.gas == doctest::Approx(0.0f));
  CHECK(c.brake == doctest::Approx(0.0f));
  // Nor does moving them press the pedals.
  stick.set(1, -32768);
  stick.set(2, -32768);
  pump(in);
  c = in.poll();
  CHECK(c.gas == doctest::Approx(0.0f));
  CHECK(c.brake == doctest::Approx(0.0f));
  // The pedals do.
  pedals.set(1, -32768);
  pedals.set(2, -32768);
  pump(in);
  c = in.poll();
  CHECK(c.gas == doctest::Approx(1.0f));
  CHECK(c.brake == doctest::Approx(1.0f));

  // Binding the brake again in the menu puts it on the pedals, in place of
  // the one on every joystick.
  pedals.set(1, 32767);
  pump(in);
  in.start_capture(Kind::Joystick, control("brake"));
  pedals.set(1, -32768);
  pump(in);
  CHECK_FALSE(in.capturing());
  CHECK(in.bindings(Kind::Joystick, control("brake")) == Names{"-axis1 @ OpenGP test pedals"});
}

TEST_CASE("two identical wheels bind as #1 and #2 and stay isolated across cabinets (issue #78)") {
  const fs::path path1 = temp_file("dual-cab1.toml");
  const fs::path path2 = temp_file("dual-cab2.toml");
  const char* base_cfg =
      "[keyboard]\nsteer_left = []\nsteer_right = []\ngas = []\nbrake = []\nitem = []\nprofile_overlay = []\n"
      "[joystick]\nsteer = [\"axis0\"]\ngas = []\nbrake = []\nitem = [\"button0\"]\nprofile_overlay = []\n";
  std::ofstream(path1) << base_cfg;
  std::ofstream(path2) << base_cfg;

  HostInput cab1, cab2;
  std::string error;
  REQUIRE_MESSAGE(cab1.load(path1.string(), &error), error);
  REQUIRE_MESSAGE(cab2.load(path2.string(), &error), error);
  if (!cab1.init(&error)) {
    MESSAGE("no joystick support here: " << error);
    return;
  }
  REQUIRE_MESSAGE(cab2.init(&error), error);
  drain_events();

  constexpr const char* kWheel = "Logitech G29 Driving Force Racing Wheel";
  {
    VirtualWheel w1(kWheel);
    VirtualWheel w2(kWheel);
    REQUIRE(w1.joystick);
    REQUIRE(w2.joystick);
    w1.set_axis(0, 0);
    w1.set_axis(1, 32767);
    w1.set_axis(2, 32767);
    w2.set_axis(0, 0);
    w2.set_axis(1, 32767);
    w2.set_axis(2, 32767);
    pump_all({&cab1, &cab2});

    // Cabinet 1 captures controls on wheel #1.
    cab1.start_capture(Kind::Joystick, control("steer"));
    w1.set_axis(0, 24000);
    pump_all({&cab1, &cab2});
    CHECK_FALSE(cab1.capturing());
    w1.set_axis(0, 0);
    pump_all({&cab1, &cab2});

    cab1.start_capture(Kind::Joystick, control("gas"));
    w1.set_axis(2, -32768);
    pump_all({&cab1, &cab2});
    CHECK_FALSE(cab1.capturing());
    w1.set_axis(2, 32767);
    pump_all({&cab1, &cab2});

    cab1.start_capture(Kind::Joystick, control("brake"));
    w1.set_axis(1, -32768);
    pump_all({&cab1, &cab2});
    CHECK_FALSE(cab1.capturing());
    w1.set_axis(1, 32767);
    pump_all({&cab1, &cab2});

    cab1.start_capture(Kind::Joystick, control("item"));
    w1.set_button(0, true);
    pump_all({&cab1, &cab2});
    CHECK_FALSE(cab1.capturing());
    w1.set_button(0, false);
    pump_all({&cab1, &cab2});

    cab1.start_capture(Kind::Joystick, control("profile_overlay"));
    w1.set_button(4, true);
    pump_all({&cab1, &cab2});
    CHECK_FALSE(cab1.capturing());
    w1.set_button(4, false);
    pump_all({&cab1, &cab2});

    // Cabinet 2 captures the same controls on wheel #2.
    cab2.start_capture(Kind::Joystick, control("steer"));
    w2.set_axis(0, 24000);
    pump_all({&cab1, &cab2});
    CHECK_FALSE(cab2.capturing());
    w2.set_axis(0, 0);
    pump_all({&cab1, &cab2});

    cab2.start_capture(Kind::Joystick, control("gas"));
    w2.set_axis(2, -32768);
    pump_all({&cab1, &cab2});
    CHECK_FALSE(cab2.capturing());
    w2.set_axis(2, 32767);
    pump_all({&cab1, &cab2});

    cab2.start_capture(Kind::Joystick, control("brake"));
    w2.set_axis(1, -32768);
    pump_all({&cab1, &cab2});
    CHECK_FALSE(cab2.capturing());
    w2.set_axis(1, 32767);
    pump_all({&cab1, &cab2});

    cab2.start_capture(Kind::Joystick, control("item"));
    w2.set_button(0, true);
    pump_all({&cab1, &cab2});
    CHECK_FALSE(cab2.capturing());
    w2.set_button(0, false);
    pump_all({&cab1, &cab2});

    cab2.start_capture(Kind::Joystick, control("profile_overlay"));
    w2.set_button(4, true);
    pump_all({&cab1, &cab2});
    CHECK_FALSE(cab2.capturing());
    w2.set_button(4, false);
    pump_all({&cab1, &cab2});

    CHECK(cab1.bindings(Kind::Joystick, control("steer")) == Names{"axis0 @ Logitech G29 Driving Force Racing Wheel #1"});
    CHECK(cab1.binding_labels(Kind::Joystick, control("steer")) == Names{"axis0 (Logitech G29 Driving Force Racing Wheel #1)"});
    CHECK(cab1.bindings(Kind::Joystick, control("gas")) == Names{"-axis2 @ Logitech G29 Driving Force Racing Wheel #1"});
    CHECK(cab1.bindings(Kind::Joystick, control("brake")) == Names{"-axis1 @ Logitech G29 Driving Force Racing Wheel #1"});
    CHECK(cab1.bindings(Kind::Joystick, control("item")) == Names{"button0 @ Logitech G29 Driving Force Racing Wheel #1"});
    CHECK(cab1.bindings(Kind::Joystick, control("profile_overlay")) == Names{"button4 @ Logitech G29 Driving Force Racing Wheel #1"});

    CHECK(cab2.bindings(Kind::Joystick, control("steer")) == Names{"axis0 @ Logitech G29 Driving Force Racing Wheel #2"});
    CHECK(cab2.binding_labels(Kind::Joystick, control("steer")) == Names{"axis0 (Logitech G29 Driving Force Racing Wheel #2)"});
    CHECK(cab2.bindings(Kind::Joystick, control("gas")) == Names{"-axis2 @ Logitech G29 Driving Force Racing Wheel #2"});
    CHECK(cab2.bindings(Kind::Joystick, control("brake")) == Names{"-axis1 @ Logitech G29 Driving Force Racing Wheel #2"});
    CHECK(cab2.bindings(Kind::Joystick, control("item")) == Names{"button0 @ Logitech G29 Driving Force Racing Wheel #2"});
    CHECK(cab2.bindings(Kind::Joystick, control("profile_overlay")) == Names{"button4 @ Logitech G29 Driving Force Racing Wheel #2"});

    REQUIRE_MESSAGE(cab1.save(&error), error);
    REQUIRE_MESSAGE(cab2.save(&error), error);
  }
  drain_events();

  // Reload both configs from disk and verify full input isolation.
  {
    HostInput reload1, reload2;
    REQUIRE_MESSAGE(reload1.load(path1.string(), &error), error);
    REQUIRE_MESSAGE(reload2.load(path2.string(), &error), error);
    REQUIRE_MESSAGE(reload1.init(&error), error);
    REQUIRE_MESSAGE(reload2.init(&error), error);
    CHECK(reload1.bindings(Kind::Joystick, control("steer")) == Names{"axis0 @ Logitech G29 Driving Force Racing Wheel #1"});
    CHECK(reload2.bindings(Kind::Joystick, control("steer")) == Names{"axis0 @ Logitech G29 Driving Force Racing Wheel #2"});

    VirtualWheel w1(kWheel);
    VirtualWheel w2(kWheel);
    REQUIRE(w1.joystick);
    REQUIRE(w2.joystick);
    w1.set_axis(0, 0);
    w1.set_axis(1, 32767);
    w1.set_axis(2, 32767);
    w2.set_axis(0, 0);
    w2.set_axis(1, 32767);
    w2.set_axis(2, 32767);
    pump_all({&reload1, &reload2});
    CHECK(reload1.take_profiler_actions() == 0);
    CHECK(reload2.take_profiler_actions() == 0);

    // Drive wheel #1 only: cabinet 1 responds, cabinet 2 stays idle.
    w1.set_axis(0, 26000);
    w1.set_axis(2, -32768);
    w1.set_button(0, true);
    w1.set_button(4, true);
    pump_all({&reload1, &reload2});
    triforce::Controls c1 = reload1.poll();
    triforce::Controls c2 = reload2.poll();
    CHECK(c1.steering > 0.75f);
    CHECK(c1.gas == doctest::Approx(1.0f));
    CHECK(c1.brake == doctest::Approx(0.0f));
    CHECK(c1.item);
    CHECK(reload1.take_profiler_actions() == HostInput::kProfilerOverlay);
    CHECK(c2.steering == doctest::Approx(0.0f));
    CHECK(c2.gas == doctest::Approx(0.0f));
    CHECK(c2.brake == doctest::Approx(0.0f));
    CHECK_FALSE(c2.item);
    CHECK(reload2.take_profiler_actions() == 0);

    // Release wheel #1, drive wheel #2 only: cabinet 2 responds, cabinet 1 stays idle.
    w1.set_axis(0, 0);
    w1.set_axis(2, 32767);
    w1.set_button(0, false);
    w1.set_button(4, false);
    w2.set_axis(0, -26000);
    w2.set_axis(1, -32768);
    w2.set_button(0, true);
    w2.set_button(4, true);
    pump_all({&reload1, &reload2});
    c1 = reload1.poll();
    c2 = reload2.poll();
    CHECK(c1.steering == doctest::Approx(0.0f));
    CHECK(c1.gas == doctest::Approx(0.0f));
    CHECK(c1.brake == doctest::Approx(0.0f));
    CHECK_FALSE(c1.item);
    CHECK(reload1.take_profiler_actions() == 0);
    CHECK(c2.steering < -0.75f);
    CHECK(c2.gas == doctest::Approx(0.0f));
    CHECK(c2.brake == doctest::Approx(1.0f));
    CHECK(c2.item);
    CHECK(reload2.take_profiler_actions() == HostInput::kProfilerOverlay);
  }
  drain_events();

  // Rebinding over an unnumbered single-wheel binding narrows it to #1 without dropping #2.
  const fs::path upgrade_path = temp_file("dual-upgrade.toml");
  std::ofstream(upgrade_path) << "[joystick]\nsteer = [\"axis0 @ Logitech G29 Driving Force Racing Wheel\"]\n";
  HostInput upgraded;
  REQUIRE_MESSAGE(upgraded.load(upgrade_path.string(), &error), error);
  REQUIRE_MESSAGE(upgraded.init(&error), error);
  drain_events();
  VirtualWheel u1(kWheel);
  VirtualWheel u2(kWheel);
  REQUIRE(u1.joystick);
  REQUIRE(u2.joystick);
  u1.set_axis(0, 0);
  u2.set_axis(0, 0);
  pump(upgraded);
  upgraded.start_capture(Kind::Joystick, control("steer"));
  u1.set_axis(0, 24000);
  pump(upgraded);
  CHECK_FALSE(upgraded.capturing());
  CHECK(upgraded.bindings(Kind::Joystick, control("steer")) == Names{"axis0 @ Logitech G29 Driving Force Racing Wheel #1"});
  upgraded.start_capture(Kind::Joystick, control("steer"));
  u2.set_axis(0, 24000);
  pump(upgraded);
  CHECK_FALSE(upgraded.capturing());
  CHECK(upgraded.bindings(Kind::Joystick, control("steer")) ==
        Names{"axis0 @ Logitech G29 Driving Force Racing Wheel #1", "axis0 @ Logitech G29 Driving Force Racing Wheel #2"});
}

TEST_CASE("single wheel compatibility, literal #N names, and disconnects") {
  const fs::path single_path = temp_file("compat-single.toml");
  const fs::path cab1_path = temp_file("compat-cab1.toml");
  const fs::path cab2_path = temp_file("compat-cab2.toml");
  const fs::path legacy_path = temp_file("compat-legacy.toml");
  const char* no_kb = "[keyboard]\nsteer_left = []\nsteer_right = []\n";
  std::ofstream(single_path) << no_kb << "[joystick]\nsteer = []\n";
  std::ofstream(cab1_path) << no_kb << "[joystick]\nsteer = [\"axis0 @ Logitech G29 #1\"]\n";
  std::ofstream(cab2_path) << no_kb << "[joystick]\nsteer = [\"axis0 @ Logitech G29 #2\"]\n";
  std::ofstream(legacy_path) << no_kb << "[joystick]\nsteer = [\"axis0 @ Logitech G29\"]\n";

  HostInput single, cab1, cab2, legacy;
  std::string error;
  REQUIRE_MESSAGE(single.load(single_path.string(), &error), error);
  REQUIRE_MESSAGE(cab1.load(cab1_path.string(), &error), error);
  REQUIRE_MESSAGE(cab2.load(cab2_path.string(), &error), error);
  REQUIRE_MESSAGE(legacy.load(legacy_path.string(), &error), error);
  if (!single.init(&error)) {
    MESSAGE("no joystick support here: " << error);
    return;
  }
  REQUIRE_MESSAGE(cab1.init(&error), error);
  REQUIRE_MESSAGE(cab2.init(&error), error);
  REQUIRE_MESSAGE(legacy.init(&error), error);
  drain_events();

  // Single wheel: capture stays unnumbered, #1 matches, #2 does not hijack, legacy matches.
  std::optional<VirtualWheel> w1, w2;
  w1.emplace("Logitech G29");
  REQUIRE(w1->joystick);
  w1->set_axis(0, 0);
  pump_all({&single, &cab1, &cab2, &legacy});

  single.start_capture(Kind::Joystick, control("steer"));
  w1->set_axis(0, 26000);
  pump_all({&single, &cab1, &cab2, &legacy});
  CHECK_FALSE(single.capturing());
  CHECK(single.bindings(Kind::Joystick, control("steer")) == Names{"axis0 @ Logitech G29"});
  CHECK(cab1.poll().steering > 0.75f);
  CHECK(cab2.poll().steering == doctest::Approx(0.0f));
  CHECK(legacy.poll().steering > 0.75f);

  // Plug in wheel #2: legacy still matches both, #1 and #2 separate cleanly.
  w1->set_axis(0, 0);
  w2.emplace("Logitech G29");
  REQUIRE(w2->joystick);
  w2->set_axis(0, -26000);
  pump_all({&single, &cab1, &cab2, &legacy});
  CHECK(cab1.poll().steering == doctest::Approx(0.0f));
  CHECK(cab2.poll().steering < -0.75f);
  CHECK(legacy.poll().steering < -0.75f);

  // Disconnecting wheel #2 leaves wheel #1 working on cab1, while cab2 stays idle.
  w2.reset();
  w1->set_axis(0, 26000);
  pump_all({&single, &cab1, &cab2, &legacy});
  CHECK(cab1.poll().steering > 0.75f);
  CHECK(cab2.poll().steering == doctest::Approx(0.0f));

  // Reconnect wheel #2, then disconnect wheel #1: no crash and cab2 does not match sole remaining wheel.
  w1->set_axis(0, 0);
  w2.emplace("Logitech G29");
  REQUIRE(w2->joystick);
  w2->set_axis(0, -26000);
  pump_all({&single, &cab1, &cab2, &legacy});
  w1.reset();
  pump_all({&single, &cab1, &cab2, &legacy});
  CHECK(cab1.poll().steering < -0.75f);
  CHECK(cab2.poll().steering == doctest::Approx(0.0f));
  w2.reset();
  pump_all({&single, &cab1, &cab2, &legacy});

  // A device whose literal hardware name ends in " #2" works both alone and duplicated.
  const fs::path odd_path = temp_file("compat-odd.toml");
  std::ofstream(odd_path) << no_kb << "[joystick]\nsteer = []\n";
  HostInput odd1, odd2;
  REQUIRE_MESSAGE(odd1.load(odd_path.string(), &error), error);
  REQUIRE_MESSAGE(odd2.load(odd_path.string(), &error), error);
  REQUIRE_MESSAGE(odd1.init(&error), error);
  REQUIRE_MESSAGE(odd2.init(&error), error);
  drain_events();

  VirtualWheel box1("Odd Box #2");
  REQUIRE(box1.joystick);
  box1.set_axis(0, 0);
  pump_all({&odd1, &odd2});
  odd1.start_capture(Kind::Joystick, control("steer"));
  box1.set_axis(0, 26000);
  pump_all({&odd1, &odd2});
  CHECK_FALSE(odd1.capturing());
  CHECK(odd1.bindings(Kind::Joystick, control("steer")) == Names{"axis0 @ Odd Box #2"});
  CHECK(odd1.poll().steering > 0.75f);

  // Add a second "Odd Box #2": disambiguated as "Odd Box #2 #1" and "Odd Box #2 #2".
  box1.set_axis(0, 0);
  VirtualWheel box2("Odd Box #2");
  REQUIRE(box2.joystick);
  box2.set_axis(0, 0);
  pump_all({&odd1, &odd2});

  odd1.start_capture(Kind::Joystick, control("steer"));
  box1.set_axis(0, 26000);
  pump_all({&odd1, &odd2});
  CHECK_FALSE(odd1.capturing());
  CHECK(odd1.bindings(Kind::Joystick, control("steer")) == Names{"axis0 @ Odd Box #2 #1"});

  odd2.start_capture(Kind::Joystick, control("steer"));
  box2.set_axis(0, -26000);
  pump_all({&odd1, &odd2});
  CHECK_FALSE(odd2.capturing());
  CHECK(odd2.bindings(Kind::Joystick, control("steer")) == Names{"axis0 @ Odd Box #2 #2"});
  CHECK(odd1.poll().steering > 0.75f);
  CHECK(odd2.poll().steering < -0.75f);
}

TEST_CASE("force feedback targets only bound wheels (issue #78)") {
  const fs::path default_path = temp_file("ffb-default.toml");
  const fs::path pedals_path = temp_file("ffb-pedals.toml");
  const fs::path cab1_path = temp_file("ffb-cab1.toml");
  const fs::path cab2_path = temp_file("ffb-cab2.toml");
  const fs::path named_no_steer_path = temp_file("ffb-named-no-steer.toml");
  const fs::path empty_joy_path = temp_file("ffb-empty-joy.toml");

  std::ofstream(pedals_path) << "[joystick]\nsteer = [\"axis0\"]\ngas = [\"-axis2 @ Test Pedals\"]\n";
  std::ofstream(cab1_path) << "[joystick]\nsteer = [\"axis0 @ Logitech G29 #1\"]\n";
  std::ofstream(cab2_path) << "[joystick]\nsteer = [\"axis0 @ Logitech G29 #2\"]\n";
  std::ofstream(named_no_steer_path) << "[joystick]\nsteer = []\ngas = [\"-axis2 @ Logitech G29 #1\"]\n";
  std::ofstream(empty_joy_path)
      << "[joystick]\nsteer = []\nsteer_left = []\nsteer_right = []\ngas = []\nbrake = []\n"
         "item = []\ncancel = []\nstart = []\ncoin = []\ntest = []\nservice = []\npause = []\nprofile_overlay = []\n";

  HostInput def, with_pedals, cab1, cab2, named_no_steer, empty_joy;
  std::string error;
  REQUIRE_MESSAGE(def.load(default_path.string(), &error), error);
  REQUIRE_MESSAGE(with_pedals.load(pedals_path.string(), &error), error);
  REQUIRE_MESSAGE(cab1.load(cab1_path.string(), &error), error);
  REQUIRE_MESSAGE(cab2.load(cab2_path.string(), &error), error);
  REQUIRE_MESSAGE(named_no_steer.load(named_no_steer_path.string(), &error), error);
  REQUIRE_MESSAGE(empty_joy.load(empty_joy_path.string(), &error), error);
  if (!def.init(&error)) {
    MESSAGE("no joystick support here: " << error);
    return;
  }
  REQUIRE_MESSAGE(with_pedals.init(&error), error);
  REQUIRE_MESSAGE(cab1.init(&error), error);
  REQUIRE_MESSAGE(cab2.init(&error), error);
  REQUIRE_MESSAGE(named_no_steer.init(&error), error);
  REQUIRE_MESSAGE(empty_joy.init(&error), error);
  drain_events();

  // Single wheel + separate non-wheel pedals: FFB targets only the wheel.
  std::optional<VirtualWheel> w1, w2;
  std::optional<VirtualPedals> pedals;
  w1.emplace("Logitech G29");
  pedals.emplace("Test Pedals");
  REQUIRE(w1->joystick);
  REQUIRE(pedals->joystick);
  pump_all({&def, &with_pedals, &cab1, &cab2, &named_no_steer, &empty_joy});

  CHECK(def.force_feedback_devices() == Names{"Logitech G29"});
  CHECK(with_pedals.force_feedback_devices() == Names{"Logitech G29"});
  CHECK(cab1.force_feedback_devices() == Names{"Logitech G29"});
  CHECK(cab2.force_feedback_devices().empty());
  CHECK(named_no_steer.force_feedback_devices() == Names{"Logitech G29"});
  CHECK(empty_joy.force_feedback_devices().empty());

  // Attach a second identical wheel: each cabinet targets only its own wheel.
  w2.emplace("Logitech G29");
  REQUIRE(w2->joystick);
  w1->set_axis(0, 0);
  w1->set_axis(2, 32767);
  w2->set_axis(0, 0);
  w2->set_axis(2, 32767);
  pump_all({&def, &with_pedals, &cab1, &cab2, &named_no_steer, &empty_joy});

  CHECK(def.force_feedback_devices() == Names{"Logitech G29 #1", "Logitech G29 #2"});
  CHECK(with_pedals.force_feedback_devices() == Names{"Logitech G29 #1", "Logitech G29 #2"});
  CHECK(cab1.force_feedback_devices() == Names{"Logitech G29 #1"});
  CHECK(cab2.force_feedback_devices() == Names{"Logitech G29 #2"});
  CHECK(named_no_steer.force_feedback_devices() == Names{"Logitech G29 #1"});
  CHECK(empty_joy.force_feedback_devices().empty());

  // Exercise output updates across targeted and untargeted devices.
  triforce::Outputs out;
  out.centering = 0x4000;
  out.friction = 0x2000;
  out.roll = 0x9000;
  cab1.set_outputs(out);
  cab2.set_outputs(out);
  cab1.set_force_feedback(0.75f);
  cab2.set_force_feedback(0.5f);

  // Changing bindings via capture, removal, and restore_defaults updates FFB targets immediately.
  def.start_capture(Kind::Joystick, control("steer"));
  w1->set_axis(0, 26000);
  pump_all({&def, &with_pedals, &cab1, &cab2, &named_no_steer, &empty_joy});
  CHECK_FALSE(def.capturing());
  CHECK(def.force_feedback_devices() == Names{"Logitech G29 #1"});

  def.remove_binding(Kind::Joystick, control("steer"), 0);
  // No steer axis and only unnamed defaults (item/cancel/start): legacy fallback targets connected joysticks.
  CHECK(def.force_feedback_devices() == Names{"Logitech G29 #1", "Logitech G29 #2", "Test Pedals"});

  def.start_capture(Kind::Joystick, control("gas"));
  w2->set_axis(2, -32768);
  pump_all({&def, &with_pedals, &cab1, &cab2, &named_no_steer, &empty_joy});
  CHECK_FALSE(def.capturing());
  CHECK(def.force_feedback_devices() == Names{"Logitech G29 #2"});

  def.restore_defaults();
  CHECK(def.force_feedback_devices() == Names{"Logitech G29 #1", "Logitech G29 #2"});

  // Disconnecting wheel #2 updates FFB targets cleanly.
  w2.reset();
  pump_all({&def, &with_pedals, &cab1, &cab2, &named_no_steer, &empty_joy});
  CHECK(cab1.force_feedback_devices() == Names{"Logitech G29"});
  CHECK(cab2.force_feedback_devices().empty());
}
