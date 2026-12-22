// SPDX-License-Identifier: GPL-3.0-or-later
//
// Slow PC mode; see catch_up.h.
//
// A frame of either game (MainGameLoop, and the few loops of their own) is
//   Frame_Begin; the scene's drawing; Frame_PostDraw_BackupBuffer; the
//   scene's update; Frame_PostDrawOverlay; Frame_UpdatePerFrameState
// and Frame_PostDrawOverlay, the same code in both, ends it:
//   GXDrawDone; ZProbe_SampleAll; HSD_VICopyXFBAsync; HSD_VIDrawDoneXFBAll;
//   VIWaitForRetrace; GXInvalidateTexAll
// Scenes also call it while they change, to show what is drawn before they
// load. Every other wait for a retrace (a full set of frame buffers, the
// device check, the versus race's freezes) is left alone.

#include "catch_up.h"

#include "ppc/memory.h"
#include "ppc_addresses.h"
#include "ppc_recomp_shared.h"

namespace catch_up {

namespace {

app::CatchUp g_setup;
Pace g_pace;

// Only the game's main thread runs the frames.
bool g_skip_next = false;     // leave the next frame's video out
bool g_skipped = false;       // ... and this one's
// The last copy of a picture (HSD_VICopyEFB2XFBPtr's parameters), and the
// retrace after it, which frees the other frame buffer.
gekko::u32 g_vi_status = 0, g_frame_buffer = 0;
gekko::u64 g_buffer_free = 0;
bool g_copied_over = false;  // this frame's copy went over the last one

bool on() { return g_setup.on && g_setup.on(); }

}  // namespace

void set(const app::CatchUp& setup) { g_setup = setup; }

}  // namespace catch_up

namespace guest {

using namespace catch_up;

PPC_FUNC(Frame_Begin) {
  // Off again too, if the last frame was left out and never came to its end:
  // the picture would stay as it is for good.
  if (g_skipped || g_skip_next) g_setup.skip_video(g_skip_next);
  g_skipped = g_skip_next;
  g_skip_next = false;
  __imp__Frame_Begin(ctx, base);
}

// The end of the scene's drawing, with the whole picture copied to a texture
// (which stays the last frame's). The update after it may draw a texture just
// once (GP 2's photo), so it is drawn even now.
PPC_FUNC(Frame_PostDraw_BackupBuffer) {
  __imp__Frame_PostDraw_BackupBuffer(ctx, base);
  if (g_skipped) g_setup.skip_video(false);
}

PPC_FUNC(Frame_PostDrawOverlay) {
  if (g_skipped) g_setup.skip_video(true);
  __imp__Frame_PostDrawOverlay(ctx, base);
  if (g_skipped) g_setup.skip_video(false);
  g_skipped = false;
}

// The copy of the picture to a frame buffer. The games have two, and after a
// copy the other is free only once a retrace has shown it, which
// HSD_VICopyXFBAsync waits for. A late frame has had its retrace already, so
// the one after it would wait here for a second one and never get back in
// time. With the mode on, a copy that would wait goes over the last one
// instead (OpenGP shows every copy, not what is in the frame buffers). So
// does one without a picture, for the clear that comes with a copy (the next
// frame's background): the front end leaves out the copy itself.
PPC_FUNC(HSD_VICopyEFB2XFBPtr) {
  g_vi_status = ctx.gpr[3];
  g_frame_buffer = ctx.gpr[4];
  __imp__HSD_VICopyEFB2XFBPtr(ctx, base);
}

PPC_FUNC(HSD_VICopyXFBAsync) {
  const bool frame_end = ctx.lr == addr::Frame_PostDrawOverlay + 0xA8;
  const bool pacing = frame_end && on();
  g_copied_over = frame_end && g_vi_status && (g_skipped || (pacing && g_setup.now() < g_buffer_free));
  if (g_copied_over) {
    ctx.gpr[5] = ctx.gpr[3];  // the render pass
    ctx.gpr[3] = g_vi_status;
    ctx.gpr[4] = g_frame_buffer;
    __imp__HSD_VICopyEFB2XFBPtr(ctx, base);
    return;
  }
  __imp__HSD_VICopyXFBAsync(ctx, base);
  g_buffer_free = pacing ? g_setup.next_retrace(g_setup.now()) : 0;
}

// Hands the frame buffer the copy went to over to the display.
PPC_FUNC(HSD_VIDrawDoneXFBAll) {
  if (g_copied_over && ctx.lr == addr::Frame_PostDrawOverlay + 0xAC) return;
  __imp__HSD_VIDrawDoneXFBAll(ctx, base);
}

PPC_FUNC(VIWaitForRetrace) {
  if (ctx.lr == addr::Frame_PostDrawOverlay + 0xB0) {
    if (on()) {
      const gekko::u32 scene = ppc::load_be<gekko::u32>(base + addr::g_currentSceneState);
      const Pace::Next next = g_pace.frame_ended(g_setup.now(), scene, g_setup.next_retrace);
      g_skip_next = next.skip;
      if (!next.wait) return;
    } else {
      g_pace.reset();
      g_skip_next = false;
    }
  }
  __imp__VIWaitForRetrace(ctx, base);
}

}  // namespace guest
