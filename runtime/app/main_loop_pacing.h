// SPDX-License-Identifier: GPL-3.0-or-later
//
// Adaptive main-loop wakeup, event polling, housekeeping, and idle-paused
// redraw policy for launcher.cpp. Kept header-only and free of SDL/GPU
// dependencies so every transition can be unit-tested deterministically.
#pragma once

#include <algorithm>
#include <chrono>

namespace app {

struct MainLoopPacing {
  using Clock = std::chrono::steady_clock;
  using TimePoint = Clock::time_point;
  using Milliseconds = std::chrono::milliseconds;

  // FrameQueue::pop(timeout_ms) wait timeouts.
  static constexpr int kHeadlessPopTimeoutMs = 50;
  static constexpr int kUnpausedPopTimeoutMs = 16;
  static constexpr int kPausedActivePopTimeoutMs = 16;
  static constexpr int kPausedIdlePopTimeoutMs = 50;

  // Redraw intervals when the game has not produced a new frame.
  static constexpr Milliseconds kPausedActiveRedraw{16};
  static constexpr Milliseconds kPausedIdleRedraw{250};
  static constexpr Milliseconds kUnpausedRedraw{100};

  // Keep a paused menu at 60 Hz for this long after UI activity (events,
  // pause/menu transitions, notices), then back off to 4 Hz while idle.
  static constexpr Milliseconds kUiIdleTimeout{500};

  // Throttle intervals on empty (no-frame, no-event) ticks.
  static constexpr Milliseconds kHousekeepingInterval{100};
  static constexpr Milliseconds kHeadlessEventPollInterval{100};

  struct State {
    bool windowed = true;
    bool paused = false;
    bool menu_visible = false;
    bool capturing = false;
    bool overlay = false;
    bool link_discovering = false;
    bool had_events = false;
  };

  TimePoint last_ui_activity{};
  TimePoint notice_until{};
  TimePoint next_housekeeping{};
  TimePoint next_headless_poll{};

  void reset(TimePoint now) {
    last_ui_activity = now;
    notice_until = TimePoint{};
    next_housekeeping = now;
    next_headless_poll = now;
  }

  void on_ui_activity(TimePoint now) { last_ui_activity = now; }

  void on_notice(TimePoint now, Milliseconds duration) {
    on_ui_activity(now);
    const TimePoint until = now + duration;
    if (until > notice_until) notice_until = until;
  }

  bool should_poll_events(bool windowed, TimePoint now) {
    if (windowed) return true;
    if (now < next_headless_poll) return false;
    next_headless_poll = now + kHeadlessEventPollInterval;
    return true;
  }

  // Always run housekeeping immediately on frame arrival, input/window events,
  // or explicit state transitions; throttle empty timeout ticks to 100 ms.
  bool should_run_housekeeping(bool had_frame, bool had_events, bool forced, TimePoint now) {
    if (had_frame || had_events || forced || now >= next_housekeeping) {
      next_housekeeping = now + kHousekeepingInterval;
      return true;
    }
    return false;
  }

  bool ui_active(const State& s, TimePoint now) const {
    if (s.had_events || s.capturing || s.overlay || s.link_discovering) return true;
    if (now < notice_until) return true;
    return now - last_ui_activity < kUiIdleTimeout;
  }

  Milliseconds redraw_interval(const State& s, TimePoint now) const {
    if (!s.paused) return kUnpausedRedraw;
    return ui_active(s, now) ? kPausedActiveRedraw : kPausedIdleRedraw;
  }

  int pop_timeout_ms(const State& s, TimePoint now, TimePoint last_present) const {
    if (!s.windowed) return kHeadlessPopTimeoutMs;
    if (!s.paused) return kUnpausedPopTimeoutMs;
    if (!s.menu_visible || !ui_active(s, now)) return kPausedIdlePopTimeoutMs;
    const auto elapsed = now - last_present;
    if (elapsed >= kPausedActiveRedraw) return 0;
    const auto rem_ms = std::chrono::ceil<Milliseconds>(kPausedActiveRedraw - elapsed).count();
    return static_cast<int>(std::clamp<long long>(rem_ms, 1, kPausedActivePopTimeoutMs));
  }

  bool should_redraw(const State& s, TimePoint now, TimePoint last_present) const {
    if (!s.menu_visible) return false;
    return now - last_present >= redraw_interval(s, now);
  }
};

}  // namespace app
