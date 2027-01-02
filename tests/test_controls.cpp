// SPDX-License-Identifier: GPL-3.0-or-later
//
// The player's controls (runtime/input/host.h): reading user/controls.toml,
// changing bindings as the menu does, and writing the file back.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <SDL3/SDL.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <vector>

#include "app/main_loop_pacing.h"
#include "disc/disc.h"
#include "input/host.h"
#include "machine.h"
#include "test_chd.h"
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

TEST_CASE("HostInput keyboard flat cache stays in sync across load, capture, remove, restore, and set_outputs") {
  const fs::path path = temp_file("keyboard-cache.toml");
  std::ofstream(path) << "[keyboard]\n"
                         "steer_left = [\"A\", \"Left\", \"Q\"]\n"
                         "steer_right = [\"D\", \"Right\", \"E\"]\n"
                         "gas = []\n"
                         "brake = [\"S\"]\n"
                         "item = [\"Space\", \"J\", \"K\"]\n"
                         "pause = [\"P\"]\n"
                         "profile_overlay = [\"F7\"]\n";
  HostInput in;
  std::string error;
  REQUIRE_MESSAGE(in.load(path.string(), &error), error);

  // Keyboard-only poll and set_outputs with no connected devices must work
  // cleanly with zero pressed keys and empty bindings.
  triforce::Controls c = in.poll();
  CHECK(c.steering == doctest::Approx(0.0f));
  CHECK(c.gas == doctest::Approx(0.0f));
  CHECK(c.brake == doctest::Approx(0.0f));
  CHECK_FALSE(c.item);
  CHECK_FALSE(in.take_pause_press());
  CHECK(in.take_profiler_actions() == 0);

  // Pause & profiler key events still fire even while keyboard poll uses the flat cache.
  SDL_Event key_ev{};
  key_ev.type = SDL_EVENT_KEY_DOWN;
  key_ev.key.scancode = SDL_SCANCODE_P;
  in.handle_event(key_ev);
  CHECK(in.take_pause_press());
  CHECK_FALSE(in.take_pause_press());
  key_ev.key.scancode = SDL_SCANCODE_F7;
  in.handle_event(key_ev);
  CHECK(in.take_profiler_actions() == HostInput::kProfilerOverlay);

  // set_outputs with no devices connected is a safe fast path.
  triforce::Outputs out{};
  out.centering = 0x4000;
  out.friction = 0x2000;
  out.roll = 0x9000;
  in.set_outputs(out);

  // Mutating keyboard bindings via capture, removal, and restore_defaults
  // must keep the flat keyboard cache valid and crash-free on poll().
  in.start_capture(Kind::Keyboard, control("gas"));
  SDL_Event e{};
  e.type = SDL_EVENT_KEY_DOWN;
  e.key.scancode = SDL_SCANCODE_W;
  CHECK(in.capture_event(e));
  CHECK(in.bindings(Kind::Keyboard, control("gas")) == Names{"W"});
  c = in.poll();
  CHECK(c.gas == doctest::Approx(0.0f));

  in.remove_binding(Kind::Keyboard, control("gas"), 0);
  CHECK(in.bindings(Kind::Keyboard, control("gas")).empty());
  c = in.poll();
  CHECK(c.gas == doctest::Approx(0.0f));

  in.restore_defaults();
  CHECK(in.bindings(Kind::Keyboard, control("gas")) == Names{"Up", "W"});
  c = in.poll();
  CHECK(c.gas == doctest::Approx(0.0f));
}

namespace {

// Builds a minimal GameCube disc image with a valid 14-instruction apploader
// and a tiny main.dol so Machine::open_disc + Machine::boot_opened can boot it
// end-to-end without any game files.
std::vector<gekko::u8> make_bootable_test_disc(const char game_id[6]) {
  using opengp_test::chd_detail::put_be32;
  std::vector<gekko::u8> img(0x4000, 0);
  for (int i = 0; i < 6; ++i) img[i] = static_cast<gekko::u8>(game_id[i]);
  put_be32(img, 0x1C, disc::GC_MAGIC);
  put_be32(img, 0x420, 0x3000);      // main.dol offset
  put_be32(img, 0x444, 0x01800000);  // bi2.bin simulated RAM size: 24 MiB

  // Tiny DOL at 0x3000 with one 0x40-byte text section.
  put_be32(img, 0x3000 + 0x00, 0x100);
  put_be32(img, 0x3000 + 0x90, 0x40);
  for (std::size_t i = 0; i < 0x40; ++i) img[0x3100 + i] = static_cast<gekko::u8>(0xA0 + i);

  // Apploader header at 0x2440, code at 0x2460 -> loaded at 0x81200000.
  put_be32(img, 0x2440 + 0x10, 0x81200000);  // entry
  put_be32(img, 0x2440 + 0x14, 0x40);        // size
  put_be32(img, 0x2440 + 0x18, 0);           // trailer

  const gekko::u32 code[] = {
      0x3CC08120u,  // lis r6, 0x8120
      0x60C60024u,  // ori r6, r6, 0x0024
      0x90C30000u,  // stw r6, 0(r3)  (init = 0x81200024)
      0x38C60004u,  // addi r6, r6, 4
      0x90C40000u,  // stw r6, 0(r4)  (main = 0x81200028)
      0x38C60008u,  // addi r6, r6, 8
      0x90C50000u,  // stw r6, 0(r5)  (close = 0x81200030)
      0x4E800020u,  // blr
      0x60000000u,  // nop
      0x4E800020u,  // init @ 0x24: blr
      0x38600000u,  // main @ 0x28: li r3, 0
      0x4E800020u,  //              blr
      0x3C608000u,  // close @ 0x30: lis r3, 0x8000
      0x60633100u,  //               ori r3, r3, 0x3100
      0x4E800020u,  //               blr
  };
  for (std::size_t i = 0; i < std::size(code); ++i) put_be32(img, 0x2460 + i * 4, code[i]);
  return img;
}

}  // namespace

TEST_CASE("Machine::open_disc and boot_opened reuse one open disc handle on ISO and CHD") {
  const fs::path dir = opengp_test::temp_dir("machine-open-disc");
  const fs::path iso_path = dir / "bootable.iso";
  const fs::path chd_path = dir / "bootable.chd";
  const fs::path user_dir = dir / "user";
  const std::vector<gekko::u8> image = make_bootable_test_disc("RELSAB");
  REQUIRE(opengp_test::write_file(iso_path, image));
  REQUIRE(opengp_test::write_file(chd_path, opengp_test::make_chd(image, 4096, "DVD ")));

  // Calling boot_opened() before open_disc() fails cleanly.
  {
    opengp::Machine m;
    os::BootResult boot{};
    std::string error;
    CHECK_FALSE(m.boot_opened(&boot, &error));
    CHECK(error.find("no disc image open") != std::string::npos);

    // Failed open_disc() leaves disc closed so a later open_disc() can succeed.
    CHECK_FALSE(m.open_disc((dir / "does-not-exist.iso").string(), &error));
    CHECK_FALSE(m.disc().is_open());
  }

  // Verify single-open flow on both plain ISO and CHD:
  // open_disc -> inspect raw game_id & dol_sha1 -> set_game_id -> boot_opened.
  for (const fs::path& path : {iso_path, chd_path}) {
    opengp::Machine m;
    m.set_user_dir(user_dir.string());
    std::string error;
    REQUIRE_MESSAGE(m.open_disc(path.string(), &error), error);
    CHECK(m.disc().is_open());
    CHECK(m.disc().is_chd() == (path == chd_path));
    CHECK(m.disc().game_id() == "RELSAB");
    const std::string sha = disc::dol_sha1(m.disc());
    CHECK(sha.size() == 40);

    // A second open_disc() on an already-open Machine is refused.
    std::string dup_error;
    CHECK_FALSE(m.open_disc(path.string(), &dup_error));
    CHECK(dup_error.find("already open") != std::string::npos);

    m.set_game_id("GGPE02");
    os::BootResult boot{};
    REQUIRE_MESSAGE(m.boot_opened(&boot, &error), error);
    CHECK(boot.entry_point == 0x80003100u);
    CHECK(m.disc().game_id() == "GGPE02");
    CHECK(m.entry_point() == 0x80003100u);
  }

  // Legacy Machine::boot(path, ...) remains intact and produces the same result.
  {
    opengp::Machine m;
    m.set_user_dir(user_dir.string());
    m.set_game_id("GGPE02");
    os::BootResult boot{};
    std::string error;
    REQUIRE_MESSAGE(m.boot(chd_path.string(), &boot, &error), error);
    CHECK(boot.entry_point == 0x80003100u);
    CHECK(m.disc().game_id() == "GGPE02");
  }

  fs::remove_all(dir);
}

TEST_CASE("MainLoopPacing adapts wakeup, headless polling, housekeeping, and idle pause redraws") {
  using app::MainLoopPacing;
  using Ms = MainLoopPacing::Milliseconds;
  const MainLoopPacing::TimePoint t0 = MainLoopPacing::Clock::now();

  MainLoopPacing p;
  p.reset(t0);

  // Headless mode: 50 ms wait, event polling throttled to 100 ms, never redraws menu.
  MainLoopPacing::State headless{};
  headless.windowed = false;
  CHECK(p.pop_timeout_ms(headless, t0, t0) == MainLoopPacing::kHeadlessPopTimeoutMs);
  CHECK(p.should_poll_events(false, t0));
  CHECK_FALSE(p.should_poll_events(false, t0 + Ms(50)));
  CHECK(p.should_poll_events(false, t0 + Ms(100)));
  CHECK_FALSE(p.should_redraw(headless, t0 + Ms(500), t0));

  // Windowed unpaused gameplay: 16 ms timeout, always polls events, 100 ms stall redraw.
  MainLoopPacing::State gameplay{};
  gameplay.windowed = true;
  gameplay.paused = false;
  gameplay.menu_visible = true;
  CHECK(p.pop_timeout_ms(gameplay, t0, t0) == MainLoopPacing::kUnpausedPopTimeoutMs);
  CHECK(p.should_poll_events(true, t0 + Ms(5)));
  CHECK(p.redraw_interval(gameplay, t0) == Ms(100));
  CHECK_FALSE(p.should_redraw(gameplay, t0 + Ms(50), t0));
  CHECK(p.should_redraw(gameplay, t0 + Ms(100), t0));

  // Housekeeping: immediate on frame, event, or forced; throttled to 100 ms on empty ticks.
  CHECK(p.should_run_housekeeping(true, false, false, t0));
  CHECK_FALSE(p.should_run_housekeeping(false, false, false, t0 + Ms(40)));
  CHECK(p.should_run_housekeeping(false, true, false, t0 + Ms(40)));
  CHECK_FALSE(p.should_run_housekeeping(false, false, false, t0 + Ms(100)));
  CHECK(p.should_run_housekeeping(false, false, true, t0 + Ms(100)));
  CHECK(p.should_run_housekeeping(false, false, false, t0 + Ms(200)));

  // Paused with visible menu: 16 ms active for 500 ms after UI activity, then 250 ms idle.
  MainLoopPacing::State paused{};
  paused.windowed = true;
  paused.paused = true;
  paused.menu_visible = true;
  p.on_ui_activity(t0);
  CHECK(p.ui_active(paused, t0 + Ms(100)));
  CHECK(p.redraw_interval(paused, t0 + Ms(100)) == Ms(16));
  // 5 ms since last present -> sleeps remaining 11 ms (caps high-rate mouse to 60 Hz).
  CHECK(p.pop_timeout_ms(paused, t0 + Ms(5), t0) == 11);
  // >= 16 ms since last present -> immediate redraw with 0 ms wait.
  CHECK(p.pop_timeout_ms(paused, t0 + Ms(20), t0) == 0);
  CHECK(p.should_redraw(paused, t0 + Ms(20), t0));

  // At 500 ms idle: backs off to 250 ms (4 Hz) redraw and 50 ms pop timeout.
  const auto idle = t0 + Ms(500);
  CHECK_FALSE(p.ui_active(paused, idle));
  CHECK(p.redraw_interval(paused, idle) == Ms(250));
  CHECK(p.pop_timeout_ms(paused, idle, idle) == MainLoopPacing::kPausedIdlePopTimeoutMs);
  CHECK_FALSE(p.should_redraw(paused, idle + Ms(50), idle));
  CHECK_FALSE(p.should_redraw(paused, idle + Ms(200), idle));
  CHECK(p.should_redraw(paused, idle + Ms(250), idle));

  // Instant wakeup back to 16 ms (0 ms wait if >= 16 ms elapsed) on any event.
  MainLoopPacing::State with_event = paused;
  with_event.had_events = true;
  CHECK(p.ui_active(with_event, idle + Ms(100)));
  CHECK(p.redraw_interval(with_event, idle + Ms(100)) == Ms(16));
  CHECK(p.pop_timeout_ms(with_event, idle + Ms(100), idle) == 0);
  CHECK(p.should_redraw(with_event, idle + Ms(100), idle));

  // Notice keeps paused redraws at 60 Hz until the notice expires, then backs off.
  p.on_notice(idle + Ms(100), Ms(3000));
  CHECK(p.ui_active(paused, idle + Ms(2000)));
  CHECK(p.redraw_interval(paused, idle + Ms(2000)) == Ms(16));
  CHECK_FALSE(p.ui_active(paused, idle + Ms(3200)));
  CHECK(p.redraw_interval(paused, idle + Ms(3200)) == Ms(250));

  // Overlay, input capture, and link discovery each keep paused redraws at 60 Hz.
  MainLoopPacing::State overlay = paused;
  overlay.overlay = true;
  CHECK(p.redraw_interval(overlay, idle + Ms(4000)) == Ms(16));
  MainLoopPacing::State capture = paused;
  capture.capturing = true;
  CHECK(p.redraw_interval(capture, idle + Ms(4000)) == Ms(16));
  MainLoopPacing::State linking = paused;
  linking.link_discovering = true;
  CHECK(p.redraw_interval(linking, idle + Ms(4000)) == Ms(16));
}
