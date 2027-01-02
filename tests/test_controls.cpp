// SPDX-License-Identifier: GPL-3.0-or-later
//
// The player's controls (runtime/input/host.h): reading user/controls.toml,
// changing bindings as the menu does, and writing the file back.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <SDL3/SDL.h>

#include <clocale>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <sstream>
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

namespace {

// Switches LC_NUMERIC to a comma-decimal locale for the scope and restores it on exit.
struct CommaLocaleGuard {
  std::string previous;
  std::string active;

  CommaLocaleGuard() {
    if (const char* current = std::setlocale(LC_NUMERIC, nullptr)) previous = current;
    static constexpr const char* kCandidates[] = {
        "pt_BR.UTF-8", "de_DE.UTF-8", "fr_FR.UTF-8", "es_ES.UTF-8", "it_IT.UTF-8", "nl_NL.UTF-8",
        "de_DE",       "fr_FR",       "pt-BR",       "de-DE",       "fr-FR",
    };
    for (const char* name : kCandidates) {
      if (std::setlocale(LC_NUMERIC, name) != nullptr) {
        const std::lconv* conv = std::localeconv();
        if (conv && conv->decimal_point && std::string(conv->decimal_point) == ",") {
          active = name;
          return;
        }
      }
    }
    if (!previous.empty()) std::setlocale(LC_NUMERIC, previous.c_str());
  }

  ~CommaLocaleGuard() {
    if (!previous.empty()) std::setlocale(LC_NUMERIC, previous.c_str());
  }

  CommaLocaleGuard(const CommaLocaleGuard&) = delete;
  CommaLocaleGuard& operator=(const CommaLocaleGuard&) = delete;
};

}  // namespace

TEST_CASE("saved numeric settings avoid negative zero and match fixed-point rounding") {
  const fs::path path = temp_file("numbers.toml");
  HostInput in;
  std::string error;
  REQUIRE_MESSAGE(in.load(path.string(), &error), error);

  in.set_deadzone(Kind::Gamepad, -0.0f);
  in.set_deadzone(Kind::Joystick, 0.126f);
  in.set_steer_speed(3.554f);
  in.set_force_feedback(-0.0f);
  in.set_wheel_rotation(540.4f);
  in.set_wheel_range(270.6f);
  REQUIRE_MESSAGE(in.save(&error), error);

  std::ifstream f(path);
  const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  CHECK(text.find("-0.00") == std::string::npos);
  CHECK(text.find("-0\n") == std::string::npos);
  CHECK(text.find("\ndeadzone = 0.00\n") != std::string::npos);
  CHECK(text.find("\ndeadzone = 0.13\n") != std::string::npos);
  CHECK(text.find("\nspeed = 3.55\n") != std::string::npos);
  CHECK(text.find("\nrotation = 540\n") != std::string::npos);
  CHECK(text.find("\nrange = 271\n") != std::string::npos);
  CHECK(text.find("\nstrength = 0.00\n") != std::string::npos);

  HostInput again;
  error.clear();
  REQUIRE_MESSAGE(again.load(path.string(), &error), error);
  CHECK(error.empty());
  CHECK(again.deadzone(Kind::Gamepad) == doctest::Approx(0.0f));
  CHECK(again.deadzone(Kind::Joystick) == doctest::Approx(0.13f));
  CHECK(again.steer_speed() == doctest::Approx(3.55f));
  CHECK(again.force_feedback() == doctest::Approx(0.0f));
  CHECK(again.wheel_rotation() == doctest::Approx(540.0f));
  CHECK(again.wheel_range() == doctest::Approx(271.0f));
}

TEST_CASE("saving and loading controls stays valid under a decimal-comma locale (issue #89)") {
  CommaLocaleGuard locale;
  if (locale.active.empty()) {
    MESSAGE("no comma-decimal locale installed on this host; skipping");
    return;
  }
  CHECK(std::string(std::localeconv()->decimal_point) == ",");

  const fs::path path = temp_file("comma-locale.toml");
  fs::remove(fs::path(path.string() + ".bad"));
  HostInput in;
  std::string error;
  REQUIRE_MESSAGE(in.load(path.string(), &error), error);

  in.set_deadzone(Kind::Gamepad, 0.34f);
  in.set_deadzone(Kind::Joystick, 0.05f);
  in.set_steer_speed(3.75f);
  in.set_force_feedback(1.25f);
  in.set_wheel_rotation(1080.0f);
  in.set_wheel_range(270.0f);
  REQUIRE_MESSAGE(in.save(&error), error);

  std::ifstream f(path);
  const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  CHECK(text.find("\ndeadzone = 0.34\n") != std::string::npos);
  CHECK(text.find("\ndeadzone = 0.05\n") != std::string::npos);
  CHECK(text.find("\nspeed = 3.75\n") != std::string::npos);
  CHECK(text.find("\nrotation = 1080\n") != std::string::npos);
  CHECK(text.find("\nrange = 270\n") != std::string::npos);
  CHECK(text.find("\nstrength = 1.25\n") != std::string::npos);

  std::istringstream lines(text);
  for (std::string line; std::getline(lines, line);) {
    if (line.rfind("deadzone =", 0) == 0 || line.rfind("speed =", 0) == 0 || line.rfind("rotation =", 0) == 0 ||
        line.rfind("range =", 0) == 0 || line.rfind("strength =", 0) == 0) {
      CHECK_MESSAGE(line.find(',') == std::string::npos, line);
    }
  }

  HostInput again;
  error.clear();
  REQUIRE_MESSAGE(again.load(path.string(), &error), error);
  CHECK(error.empty());
  CHECK_FALSE(fs::exists(fs::path(path.string() + ".bad")));
  CHECK(again.deadzone(Kind::Gamepad) == doctest::Approx(0.34f));
  CHECK(again.deadzone(Kind::Joystick) == doctest::Approx(0.05f));
  CHECK(again.steer_speed() == doctest::Approx(3.75f));
  CHECK(again.force_feedback() == doctest::Approx(1.25f));
  CHECK(again.wheel_rotation() == doctest::Approx(1080.0f));
  CHECK(again.wheel_range() == doctest::Approx(270.0f));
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

void pump(HostInput& in) {
  SDL_UpdateJoysticks();
  SDL_Event e;
  while (SDL_PollEvent(&e)) {
    if (in.capturing() && in.capture_event(e)) continue;
    in.handle_event(e);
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
