// SPDX-License-Identifier: GPL-3.0-or-later
//
// Scripted input: parsing and timing.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <cmath>
#include <random>
#include <string>
#include <vector>

#include "input/menu_chord.h"
#include "input/script.h"

using input::Script;
using triforce::Controls;

namespace {

Controls at(const Script& s, gekko::u64 frame) {
  Controls c;
  s.apply(frame, c);
  return c;
}

// The analog controls on the scripts' 0-255 scale.
int steer(const Controls& c) { return static_cast<int>(std::lround(128.0f + c.steering * 127.0f)); }
int pedal(float v) { return static_cast<int>(std::lround(v * 255.0f)); }

}  // namespace

TEST_CASE("buttons are held for the default duration") {
  Script s;
  std::string error;
  REQUIRE(s.parse("600 coin", &error));
  CHECK_FALSE(at(s, 599).coin);
  CHECK(at(s, 600).coin);
  CHECK(at(s, 600 + Script::kDefaultDuration - 1).coin);
  CHECK_FALSE(at(s, 600 + Script::kDefaultDuration).coin);
  CHECK(s.end() == 600 + Script::kDefaultDuration);
}

TEST_CASE("ranges, relative times and analog values") {
  Script s;
  std::string error;
  REQUIRE(s.parse("100 start; +50 item\n+0-20 gas=255 steer=0x10, brake=7  # comment\n1000-2000 steer=200", &error));
  CHECK(at(s, 100).start);
  CHECK(at(s, 150).item);
  CHECK(pedal(at(s, 150).gas) == 255);
  CHECK(steer(at(s, 169)) == 0x10);
  CHECK(pedal(at(s, 169).brake) == 7);
  CHECK(pedal(at(s, 170).gas) == 0);
  CHECK(steer(at(s, 170)) == 0x80);
  CHECK(steer(at(s, 1999)) == 200);
  CHECK(steer(at(s, 2000)) == 0x80);
  CHECK(at(s, 170).steering == 0.0f);  // straight ahead exactly
}

TEST_CASE("later events win for analog values; buttons combine") {
  Script s;
  std::string error;
  REQUIRE(s.parse("0-100 gas=10 item; 50-60 gas=20 start", &error));
  CHECK(pedal(at(s, 55).gas) == 20);
  CHECK(at(s, 55).item);
  CHECK(at(s, 55).start);
  CHECK(pedal(at(s, 70).gas) == 10);
}

TEST_CASE("the player's controls show through") {
  Script s;
  std::string error;
  REQUIRE(s.parse("10 coin", &error));
  Controls c;
  c.gas = 0.5f;
  c.item = true;
  s.apply(10, c);
  CHECK(c.coin);
  CHECK(c.item);
  CHECK(c.gas == 0.5f);
}

TEST_CASE("errors leave the script unchanged") {
  Script s;
  std::string error;
  REQUIRE(s.parse("10 coin", &error));
  CHECK_FALSE(s.parse("20 start; 30 jump", &error));
  CHECK(error.find("jump") != std::string::npos);
  CHECK_FALSE(s.parse("x coin", &error));
  CHECK_FALSE(s.parse("40", &error));
  CHECK_FALSE(s.parse("50-40 coin", &error));
  CHECK_FALSE(s.parse("50 gas=256", &error));
  CHECK_FALSE(at(s, 20).start);
  CHECK(s.end() == 10 + Script::kDefaultDuration);
}

// ---- Back + Start opens the menu ----

namespace {

using input::MenuChord;
using namespace std::chrono_literals;

struct ChordRun {
  MenuChord chord;
  MenuChord::Clock::time_point now{};
  Controls poll(bool back, bool start, bool coin, bool start_control) {
    Controls c;
    c.coin = coin;
    c.start = start_control;
    chord.filter(back != start, back && start, now, &c);
    now += 16ms;
    return c;
  }
};

}  // namespace

TEST_CASE("Back then Start opens the menu without a coin") {
  ChordRun r;
  CHECK_FALSE(r.poll(true, false, true, false).coin);  // Back: the coin is held back
  CHECK_FALSE(r.poll(true, false, true, false).coin);
  const Controls both = r.poll(true, true, true, true);  // the chord
  CHECK_FALSE(both.coin);
  CHECK_FALSE(both.start);
  CHECK_FALSE(r.poll(false, true, false, true).start);  // still nothing until all released
  CHECK_FALSE(r.poll(false, false, false, false).coin);
  CHECK_FALSE(r.poll(false, false, false, false).coin);  // no replay of the held-back coin
}

TEST_CASE("a quick tap of Back still inserts a coin") {
  ChordRun r;
  CHECK_FALSE(r.poll(true, false, true, false).coin);
  CHECK(r.poll(false, false, false, false).coin);  // replayed
  CHECK(r.poll(false, false, false, false).coin);
  CHECK(r.poll(false, false, false, false).coin);
  CHECK_FALSE(r.poll(false, false, false, false).coin);
}

TEST_CASE("holding Back alone reaches the game after the wait") {
  ChordRun r;
  bool seen = false;
  for (int i = 0; i < 12; ++i) seen |= r.poll(true, false, true, false).coin;
  CHECK(seen);
  CHECK(r.poll(true, false, true, false).coin);  // and stays down while held
}

TEST_CASE("other controls are never held back") {
  ChordRun r;
  Controls c;
  c.item = true;
  c.gas = 0.8f;
  r.chord.filter(true, false, r.now, &c);
  CHECK(c.item);
  CHECK(c.gas == 0.8f);
}

TEST_CASE("out-of-order overlapping events preserve insertion-order override and relative base") {
  Script s;
  std::string error;
  // Event 1 starts earlier than Event 0, but was parsed later so it must win for gas.
  REQUIRE(s.parse("100-200 gas=10 item; 50-250 gas=20 steer=200", &error));
  CHECK(pedal(at(s, 150).gas) == 20);
  CHECK(steer(at(s, 150)) == 200);
  CHECK(at(s, 150).item);
  CHECK(pedal(at(s, 75).gas) == 20);
  CHECK_FALSE(at(s, 75).item);
  CHECK(pedal(at(s, 220).gas) == 20);

  // gas=0 explicitly overrides a previous gas=20, and a subsequent parse() uses
  // the last-inserted event's begin (50) as its relative base.
  REQUIRE(s.parse("+10-20 gas=0 start", &error));
  CHECK(at(s, 60).start);
  CHECK(pedal(at(s, 60).gas) == 0);
  CHECK(at(s, 79).start);
  CHECK(pedal(at(s, 79).gas) == 0);
  CHECK_FALSE(at(s, 80).start);
  CHECK(pedal(at(s, 80).gas) == 20);
}

TEST_CASE("indexed Script::apply matches naive linear scan on random overlapping scripts") {
  struct RefEvent {
    gekko::u64 begin, end;
    Controls buttons{};
    std::optional<gekko::u8> steering, gas, brake;
  };
  std::mt19937 rng(12345);
  std::vector<RefEvent> ref;
  std::string text;
  for (int i = 0; i < 400; ++i) {
    const gekko::u64 b = rng() % 500;
    const gekko::u64 len = 1 + (rng() % 80);
    RefEvent e;
    e.begin = b;
    e.end = b + len;
    text += std::to_string(b) + "-" + std::to_string(e.end);
    if (rng() % 3 == 0) { e.buttons.coin = true; text += " coin"; }
    if (rng() % 4 == 0) { e.buttons.start = true; text += " start"; }
    if (rng() % 3 == 0) { e.buttons.item = true; text += " item"; }
    if (rng() % 2 == 0) { e.gas = static_cast<gekko::u8>(rng() % 256); text += " gas=" + std::to_string(*e.gas); }
    if (rng() % 2 == 0) { e.steering = static_cast<gekko::u8>(rng() % 256); text += " steer=" + std::to_string(*e.steering); }
    if (rng() % 4 == 0) { e.brake = static_cast<gekko::u8>(rng() % 256); text += " brake=" + std::to_string(*e.brake); }
    if (!e.buttons.coin && !e.buttons.start && !e.buttons.item && !e.gas && !e.steering && !e.brake) {
      e.buttons.cancel = true;
      text += " cancel";
    }
    text += '\n';
    ref.push_back(e);
  }
  Script s;
  std::string error;
  REQUIRE(s.parse(text, &error));

  auto ref_at = [&](gekko::u64 frame) {
    Controls c;
    c.gas = 0.25f;
    c.steering = -0.25f;
    c.service = true;
    for (const RefEvent& e : ref) {
      if (frame < e.begin || frame >= e.end) continue;
      c.coin |= e.buttons.coin;
      c.start |= e.buttons.start;
      c.item |= e.buttons.item;
      c.cancel |= e.buttons.cancel;
      c.test |= e.buttons.test;
      c.service |= e.buttons.service;
      if (e.steering) c.steering = std::clamp((static_cast<float>(*e.steering) - 128.0f) / 127.0f, -1.0f, 1.0f);
      if (e.gas) c.gas = static_cast<float>(*e.gas) / 255.0f;
      if (e.brake) c.brake = static_cast<float>(*e.brake) / 255.0f;
    }
    return c;
  };
  auto check_frame = [&](gekko::u64 frame) {
    Controls got;
    got.gas = 0.25f;
    got.steering = -0.25f;
    got.service = true;
    s.apply(frame, got);
    const Controls want = ref_at(frame);
    CHECK(got.coin == want.coin);
    CHECK(got.start == want.start);
    CHECK(got.item == want.item);
    CHECK(got.cancel == want.cancel);
    CHECK(got.test == want.test);
    CHECK(got.service == want.service);
    CHECK(got.steering == want.steering);
    CHECK(got.gas == want.gas);
    CHECK(got.brake == want.brake);
  };

  // Monotonic forward, reversed rewind, and random seeks.
  const gekko::u64 limit = s.end() + 10;
  for (gekko::u64 f = 0; f <= limit; ++f) check_frame(f);
  for (gekko::u64 f = limit; f-- > 0;) check_frame(f);
  for (int i = 0; i < 500; ++i) check_frame(rng() % (limit + 50));
}

TEST_CASE("100k-event script handles monotonic, rewound, and random queries") {
  constexpr int kEvents = 100000;
  std::string text;
  text.reserve(kEvents * 24);
  for (int i = 0; i < kEvents; ++i) {
    const gekko::u64 b = static_cast<gekko::u64>(i) * 4;
    text += std::to_string(b) + "-" + std::to_string(b + 3) + " gas=" + std::to_string(i & 255) + "\n";
  }
  Script s;
  std::string error;
  REQUIRE(s.parse(text, &error));
  CHECK(s.end() == static_cast<gekko::u64>(kEvents - 1) * 4 + 3);

  // Move preserves index.
  Script moved = std::move(s);
  for (int i : {0, 1, 50000, 99999, 12345, 0, 77777}) {
    const gekko::u64 b = static_cast<gekko::u64>(i) * 4;
    CHECK(pedal(at(moved, b).gas) == (i & 255));
    CHECK(pedal(at(moved, b + 2).gas) == (i & 255));
    CHECK(pedal(at(moved, b + 3).gas) == 0);
  }
}
