// SPDX-License-Identifier: GPL-3.0-or-later
//
// Scripted input: the cabinet controls to hold during given frames, for
// driving the game without a player (tests, screenshots, benchmarks).
//
// A script is a list of events separated by ';' or newlines. Each event is a
// time followed by what to hold then:
//
//   600 coin                 coin at frame 600 (held for 10 frames)
//   +60 start                start, 60 frames after the previous event
//   1000-4000 gas=255 steer=100
//   +0-3000 item             a range relative to the previous event
//   # comment
//
// Frames are displayed frames (copies to the XFB). Buttons: coin, start,
// item, cancel, test, service. Analog values: steer (0-255, 128 = centre),
// gas, brake (0-255). Events that overlap are combined; later ones win for
// analog values.
#pragma once

#include <atomic>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "triforce/io_ports.h"

namespace input {

using namespace gekko;

class Script {
 public:
  static constexpr u64 kDefaultDuration = 10;

  // Parses `text` and appends its events. Returns false (with `error`) on a
  // syntax error, leaving the script unchanged.
  bool parse(std::string_view text, std::string* error);

  bool empty() const { return events_.empty(); }
  // The frame after the last event ends.
  u64 end() const { return max_end_; }

  // Applies the events active at `frame` on top of `controls`.
  void apply(u64 frame, triforce::Controls& controls) const;

 private:
  struct Event {
    u64 begin = 0, end = 0;  // [begin, end)
    triforce::Controls buttons{};  // only the buttons are used
    std::optional<u8> steering, gas, brake;
  };
  // Net overlay of all events active across a maximal constant interval
  // [seg_starts_[i], seg_starts_[i + 1)).
  struct SegmentState {
    float steering = 0.0f;
    float gas = 0.0f;
    float brake = 0.0f;
    u8 buttons = 0;      // bits 0..5: coin, start, item, cancel, test, service
    u8 analog_mask = 0;  // bit 0: steering, bit 1: gas, bit 2: brake

    bool operator==(const SegmentState&) const = default;
  };
  // Copyable/movable relaxed atomic cursor so const apply() stays thread-safe.
  struct Hint {
    std::atomic<std::size_t> value{0};
    Hint() = default;
    Hint(const Hint& o) : value(o.value.load(std::memory_order_relaxed)) {}
    Hint& operator=(const Hint& o) {
      value.store(o.value.load(std::memory_order_relaxed), std::memory_order_relaxed);
      return *this;
    }
    Hint(Hint&& o) noexcept : value(o.value.load(std::memory_order_relaxed)) {}
    Hint& operator=(Hint&& o) noexcept {
      value.store(o.value.load(std::memory_order_relaxed), std::memory_order_relaxed);
      return *this;
    }
  };

  void rebuild_index();

  std::vector<Event> events_;
  std::vector<u64> seg_starts_;
  std::vector<SegmentState> seg_states_;
  u64 max_end_ = 0;
  mutable Hint hint_;
};

}  // namespace input
