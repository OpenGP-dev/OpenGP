// SPDX-License-Identifier: GPL-3.0-or-later
//
// Slow PC mode ([video] slow_pc_mode): the game keeps its speed on a PC that
// is too slow to draw all of its frames.
//
// The games do one step of their logic a frame, and end each frame by waiting
// for the display's next retrace (Frame_PostDrawOverlay's VIWaitForRetrace).
// A frame that takes a little longer than a retrace then waits for the one
// after it, so the whole game runs at half speed. With the mode on:
//
// - A frame that ends late doesn't wait: it costs only the time it took.
// - When the game is more than half a frame behind, the next frame is left
//   out of the picture: the game runs all of it, but the front end draws and
//   copies nothing (gx::Frontend::set_skipping), so the last picture stays.
//   Never two in a row: at least 30 pictures a second at full speed.
//
// Frames are only ever ended early, never made longer, and each still counts
// as one, for the game and for OpenGP (input scripts, screenshots).
//
// Not while cabinets are linked: they keep each other in step (link_pace.h).
// The approach is ArnaldoPinto's, from #80.
#pragma once

#include "app/launcher.h"
#include "gekko/types.h"

namespace catch_up {

// Set before the game runs.
void set(const app::CatchUp& setup);

// Decides, at the end of each frame, whether the game waits for a retrace and
// whether the next frame's video is left out. Times are time-base ticks,
// which follow the machine's clock rate and stop while it is paused.
class Pace {
 public:
  // From one retrace to the next (hw::ViDevice::kTicksPerFrame / 2).
  static constexpr gekko::u64 kFrame = 675675;
  // The game makes up for this many frames at most: what it has lost beyond
  // that stays lost, so it never runs fast for longer than a moment.
  static constexpr int kMostBehind = 3;
  // A frame longer than this is a loading screen, not a slow PC: the game
  // goes on from there as if nothing had happened.
  static constexpr int kStall = 6;
  // The first frames of a scene, and after a stall, are always drawn: they
  // hold what the scene draws or copies only once.
  static constexpr int kAlwaysDrawn = 10;

  struct Next {
    bool wait = true;   // wait for the next retrace, as the game does
    bool skip = false;  // leave the next frame's video out
  };

  // A frame of `scene` (any number that changes with the game's scene) has
  // ended at `now`, before its wait. `next_retrace(time)` is the first retrace
  // after `time`, or 0 if there is none.
  template <class NextRetrace>
  Next frame_ended(gekko::u64 now, gekko::u32 scene, NextRetrace&& next_retrace) {
    const bool restart = !due_ || now < started_ || now - started_ > kStall * kFrame;
    // The frame that ends here changed the scene, or loaded: the next is the first.
    if (restart || scene != scene_) drawn_ = 0;
    else if (drawn_ < kAlwaysDrawn) ++drawn_;
    scene_ = scene;

    Next next;
    if (restart || now < due_) {
      started_ = next_retrace(now);
      due_ = started_ ? next_retrace(started_) : 0;
    } else {
      next.wait = false;
      started_ = now;
      do {
        due_ = next_retrace(due_);
      } while (due_ && due_ + (kMostBehind - 1) * kFrame < now);
      // Behind by more than half a frame: the next has less than half of one
      // left until its retrace.
      next.skip = due_ && now + kFrame / 2 > due_ && !skipped_ && drawn_ >= kAlwaysDrawn;
    }
    skipped_ = next.skip;
    return next;
  }

  // The next frame is the first (the mode was off).
  void reset() { *this = Pace(); }

 private:
  gekko::u64 started_ = 0;  // when the frame started: at the end of the last one's wait
  gekko::u64 due_ = 0;      // the retrace it ends at, if it is on time; 0 at first
  gekko::u32 scene_ = 0;
  int drawn_ = 0;  // frames since a restart or a new scene, up to kAlwaysDrawn
  bool skipped_ = false;
};

}  // namespace catch_up
