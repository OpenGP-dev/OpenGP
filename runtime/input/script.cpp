// SPDX-License-Identifier: GPL-3.0-or-later

#include "input/script.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <queue>

namespace input {

namespace {

std::string_view trim(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
  return s;
}

// Parses a whole token as a number (decimal, or hex with 0x).
bool parse_number(std::string_view s, u64* out) {
  int radix = 10;
  if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
    s.remove_prefix(2);
    radix = 16;
  }
  if (s.empty()) return false;
  const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), *out, radix);
  return ec == std::errc{} && end == s.data() + s.size();
}

}  // namespace

bool Script::parse(std::string_view text, std::string* error) {
  std::vector<Event> parsed;
  u64 previous = events_.empty() ? 0 : events_.back().begin;
  int line = 0;
  auto fail = [&](std::string_view event, const std::string& why) {
    if (error) *error = "input script, event " + std::to_string(line) + " (\"" + std::string(event) + "\"): " + why;
    return false;
  };

  while (!text.empty()) {
    const std::size_t split = text.find_first_of(";\n");
    std::string_view event = text.substr(0, split);
    text = split == std::string_view::npos ? std::string_view{} : text.substr(split + 1);
    ++line;
    if (const std::size_t hash = event.find('#'); hash != std::string_view::npos) event = event.substr(0, hash);
    event = trim(event);
    if (event.empty()) continue;

    // The time: FRAME, FRAME-END, +DELAY or +DELAY-LENGTH.
    const std::size_t space = event.find_first_of(" \t");
    std::string_view when = event.substr(0, space);
    std::string_view what = space == std::string_view::npos ? std::string_view{} : trim(event.substr(space));
    const bool relative = !when.empty() && when[0] == '+';
    if (relative) when.remove_prefix(1);
    const std::size_t dash = when.find('-');
    u64 begin = 0, end = 0;
    if (!parse_number(when.substr(0, dash), &begin)) return fail(event, "expected a frame number");
    if (relative) begin += previous;
    if (dash == std::string_view::npos) {
      end = begin + kDefaultDuration;
    } else {
      u64 second = 0;
      if (!parse_number(when.substr(dash + 1), &second)) return fail(event, "expected a frame number after '-'");
      end = relative ? begin + second : second;
      if (end <= begin) return fail(event, "the range is empty");
    }
    previous = begin;

    Event e;
    e.begin = begin;
    e.end = end;
    if (what.empty()) return fail(event, "nothing to press");
    while (!what.empty()) {
      const std::size_t next = what.find_first_of(" \t,");
      const std::string_view item = what.substr(0, next);
      what = next == std::string_view::npos ? std::string_view{} : trim(what.substr(next + 1));
      if (item.empty()) continue;
      const std::size_t eq = item.find('=');
      if (eq == std::string_view::npos) {
        if (item == "coin") e.buttons.coin = true;
        else if (item == "start") e.buttons.start = true;
        else if (item == "item") e.buttons.item = true;
        else if (item == "cancel") e.buttons.cancel = true;
        else if (item == "test") e.buttons.test = true;
        else if (item == "service") e.buttons.service = true;
        else return fail(event, "unknown button \"" + std::string(item) + "\"");
        continue;
      }
      const std::string_view name = item.substr(0, eq);
      u64 value = 0;
      if (!parse_number(item.substr(eq + 1), &value) || value > 255) {
        return fail(event, "\"" + std::string(name) + "\" needs a value from 0 to 255");
      }
      const u8 v = static_cast<u8>(value);
      if (name == "steer") e.steering = v;
      else if (name == "gas") e.gas = v;
      else if (name == "brake") e.brake = v;
      else return fail(event, "unknown control \"" + std::string(name) + "\"");
    }
    parsed.push_back(e);
  }
  if (!parsed.empty()) {
    events_.insert(events_.end(), parsed.begin(), parsed.end());
    rebuild_index();
  }
  return true;
}

void Script::rebuild_index() {
  seg_starts_.clear();
  seg_states_.clear();
  max_end_ = 0;
  hint_.value.store(0, std::memory_order_relaxed);
  if (events_.empty()) return;

  struct Endpoint {
    u64 frame;
    std::size_t index;
    bool is_start;
  };
  std::vector<Endpoint> endpoints;
  endpoints.reserve(events_.size() * 2);
  for (std::size_t i = 0; i < events_.size(); ++i) {
    if (events_[i].begin >= events_[i].end) continue;
    endpoints.push_back({events_[i].begin, i, true});
    endpoints.push_back({events_[i].end, i, false});
  }
  if (endpoints.empty()) return;
  std::sort(endpoints.begin(), endpoints.end(),
            [](const Endpoint& a, const Endpoint& b) { return a.frame < b.frame; });
  max_end_ = endpoints.back().frame;

  // Sweep line across all event boundaries, collapsing overlapping events
  // into disjoint constant segments while preserving insertion-order override
  // semantics (higher event index wins for analog values; buttons OR together).
  std::vector<u8> alive(events_.size(), 0);
  int btn_count[6] = {};
  std::priority_queue<std::size_t> steer_q, gas_q, brake_q;

  std::size_t pos = 0;
  const std::size_t total = endpoints.size();
  while (pos < total) {
    const u64 t = endpoints[pos].frame;
    while (pos < total && endpoints[pos].frame == t) {
      const Endpoint& ep = endpoints[pos++];
      const Event& e = events_[ep.index];
      const int delta = ep.is_start ? 1 : -1;
      alive[ep.index] = ep.is_start ? 1 : 0;
      if (e.buttons.coin) btn_count[0] += delta;
      if (e.buttons.start) btn_count[1] += delta;
      if (e.buttons.item) btn_count[2] += delta;
      if (e.buttons.cancel) btn_count[3] += delta;
      if (e.buttons.test) btn_count[4] += delta;
      if (e.buttons.service) btn_count[5] += delta;
      if (ep.is_start) {
        if (e.steering) steer_q.push(ep.index);
        if (e.gas) gas_q.push(ep.index);
        if (e.brake) brake_q.push(ep.index);
      }
    }
    if (t >= max_end_) break;

    while (!steer_q.empty() && !alive[steer_q.top()]) steer_q.pop();
    while (!gas_q.empty() && !alive[gas_q.top()]) gas_q.pop();
    while (!brake_q.empty() && !alive[brake_q.top()]) brake_q.pop();

    SegmentState st{};
    for (int b = 0; b < 6; ++b)
      if (btn_count[b] > 0) st.buttons |= static_cast<u8>(1u << b);
    // 0-255 as on the cabinet's 8-bit scale, 128 straight ahead.
    if (!steer_q.empty()) {
      st.analog_mask |= 1u;
      st.steering = std::clamp((static_cast<float>(*events_[steer_q.top()].steering) - 128.0f) / 127.0f, -1.0f, 1.0f);
    }
    if (!gas_q.empty()) {
      st.analog_mask |= 2u;
      st.gas = static_cast<float>(*events_[gas_q.top()].gas) / 255.0f;
    }
    if (!brake_q.empty()) {
      st.analog_mask |= 4u;
      st.brake = static_cast<float>(*events_[brake_q.top()].brake) / 255.0f;
    }
    if (!seg_states_.empty() && seg_states_.back() == st) continue;
    seg_starts_.push_back(t);
    seg_states_.push_back(st);
  }
}

void Script::apply(u64 frame, triforce::Controls& c) const {
  const std::size_t n = seg_starts_.size();
  if (n == 0 || frame < seg_starts_[0] || frame >= max_end_) return;

  std::size_t idx = hint_.value.load(std::memory_order_relaxed);
  if (!(idx < n && frame >= seg_starts_[idx] && (idx + 1 == n || frame < seg_starts_[idx + 1]))) {
    if (idx + 1 < n && frame >= seg_starts_[idx + 1] && (idx + 2 == n || frame < seg_starts_[idx + 2])) {
      ++idx;
    } else {
      const auto it = std::upper_bound(seg_starts_.begin(), seg_starts_.end(), frame);
      idx = static_cast<std::size_t>(it - seg_starts_.begin()) - 1;
    }
    hint_.value.store(idx, std::memory_order_relaxed);
  }

  const SegmentState& st = seg_states_[idx];
  if (const u8 b = st.buttons) {
    c.coin |= (b & 1u) != 0;
    c.start |= (b & 2u) != 0;
    c.item |= (b & 4u) != 0;
    c.cancel |= (b & 8u) != 0;
    c.test |= (b & 16u) != 0;
    c.service |= (b & 32u) != 0;
  }
  if (const u8 a = st.analog_mask) {
    if (a & 1u) c.steering = st.steering;
    if (a & 2u) c.gas = st.gas;
    if (a & 4u) c.brake = st.brake;
  }
}

}  // namespace input
