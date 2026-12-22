// SPDX-License-Identifier: GPL-3.0-or-later
//
// Slow PC mode's pacing (games/common/catch_up.h), with a clock of its own:
// how many retraces a run of frames takes, and which frames are left out.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <algorithm>
#include <vector>

#include "catch_up.h"

namespace {

using catch_up::Pace;
using gekko::u32;
using gekko::u64;

constexpr u64 kFrame = Pace::kFrame;
constexpr u64 ms(double t) { return static_cast<u64>(t * 40500.0); }

// The machine: a retrace every kFrame, at an odd offset.
struct Machine {
  static constexpr u64 kFirst = 12345;
  Pace pace;
  u64 now = kFirst + 5 * kFrame + 100;
  u32 scene = 0x2B;
  bool left_out = false;  // the frame about to run
  std::vector<bool> skipped;

  static u64 next_retrace(u64 t) { return t < kFirst ? kFirst : kFirst + ((t - kFirst) / kFrame + 1) * kFrame; }

  void frame(u64 drawn_ticks, u64 left_out_ticks) {
    skipped.push_back(left_out);
    now += left_out ? left_out_ticks : drawn_ticks;
    const Pace::Next next = pace.frame_ended(now, scene, next_retrace);
    if (next.wait) now = next_retrace(now);
    left_out = next.skip;
  }
  // Runs frames; returns the retraces they took, per frame.
  double run(int count, u64 drawn_ticks, u64 left_out_ticks) {
    const u64 start = now;
    for (int i = 0; i < count; ++i) frame(drawn_ticks, left_out_ticks);
    return static_cast<double>(now - start) / static_cast<double>(kFrame) / count;
  }
  int left_out_count() const { return static_cast<int>(std::count(skipped.begin(), skipped.end(), true)); }
  bool two_in_a_row() const {
    for (std::size_t i = 1; i < skipped.size(); ++i)
      if (skipped[i] && skipped[i - 1]) return true;
    return false;
  }
};

}  // namespace

TEST_CASE("a fast PC draws every frame and waits for every retrace") {
  Machine m;
  m.run(1, ms(5), ms(2));
  CHECK(m.run(600, ms(5), ms(2)) == doctest::Approx(1.0).epsilon(1e-6));
  CHECK(m.run(600, ms(16.6), ms(2)) == doctest::Approx(1.0).epsilon(1e-6));
  CHECK(m.left_out_count() == 0);
}

TEST_CASE("frames a little too long keep the game's speed, with some left out") {
  for (const double drawn : {17.0, 20.0, 25.0}) {
    CAPTURE(drawn);
    Machine m;
    m.run(1, ms(drawn), ms(6));
    CHECK(m.run(6000, ms(drawn), ms(6)) == doctest::Approx(1.0).epsilon(0.002));
    CHECK(m.left_out_count() > 0);
    CHECK(m.left_out_count() <= 3000);
    CHECK(!m.two_in_a_row());
  }
}

TEST_CASE("a PC too slow even so runs as fast as it can") {
  Machine m;
  m.run(1, ms(40), ms(10));
  // Every other frame left out: 50 ms for two.
  CHECK(m.run(6000, ms(40), ms(10)) == doctest::Approx(ms(25) / static_cast<double>(kFrame)).epsilon(0.01));
  CHECK(!m.two_in_a_row());
  // Once it isn't, the game makes up for three frames at most.
  const u64 start = m.now;
  for (int i = 0; i < 100; ++i) m.frame(ms(5), ms(2));
  const double retraces = static_cast<double>(m.now - start) / static_cast<double>(kFrame);
  CHECK(retraces >= 100 - Pace::kMostBehind - 1);
  CHECK(retraces <= 100);
}

TEST_CASE("a late frame is made up for, a loading screen isn't") {
  Machine m;
  m.run(20, ms(8), ms(3));
  const u64 start = m.now;
  m.frame(ms(45), ms(45));  // 2.7 frames
  m.run(20, ms(8), ms(3));
  CHECK(m.now - start == 21 * kFrame);
  CHECK(m.left_out_count() > 0);

  Machine loading;
  loading.run(20, ms(8), ms(3));
  loading.frame(ms(1500), ms(1500));
  const u64 loaded = loading.now;
  loading.run(20, ms(8), ms(3));
  CHECK(loading.now - loaded == 20 * kFrame);
  CHECK(loading.left_out_count() == 0);
}

TEST_CASE("a scene's first frames are always drawn") {
  Machine m;
  m.run(100, ms(25), ms(6));
  m.scene = 0x2C;
  m.skipped.clear();
  m.left_out = false;
  m.run(Pace::kAlwaysDrawn, ms(25), ms(6));
  CHECK(m.left_out_count() == 0);
  m.run(2, ms(25), ms(6));
  CHECK(m.left_out_count() == 1);

  // The same after a stall.
  m.frame(ms(500), ms(500));
  m.skipped.clear();
  m.run(Pace::kAlwaysDrawn, ms(25), ms(6));
  CHECK(m.left_out_count() == 0);
}

TEST_CASE("without retraces the game waits as it does without the mode") {
  Pace pace;
  for (u64 now = 1; now < 100 * kFrame; now += 2 * kFrame) {
    const Pace::Next next = pace.frame_ended(now, 0, [](u64) { return u64{0}; });
    CHECK(next.wait);
    CHECK(!next.skip);
  }
}

TEST_CASE("switched off and on, it starts afresh") {
  Machine m;
  m.run(50, ms(25), ms(6));
  m.pace.reset();
  m.left_out = false;
  m.now += 1000 * kFrame;
  m.skipped.clear();
  m.run(Pace::kAlwaysDrawn, ms(25), ms(6));
  CHECK(m.left_out_count() == 0);
}
