// SPDX-License-Identifier: GPL-3.0-or-later

#include "input/force_feedback.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace input {

namespace {

enum { kSpring, kFriction, kTorque, kEffectCount };

// Each effect's name in the log, and the feature a device must have for it.
constexpr struct {
  const char* name;
  Uint32 feature;
} kEffects[kEffectCount] = {
    {"spring", SDL_HAPTIC_SPRING}, {"friction", SDL_HAPTIC_FRICTION}, {"torque", SDL_HAPTIC_CONSTANT}};

SDL_HapticEffect condition_effect(Uint16 type, float amount) {
  SDL_HapticEffect e{};
  e.condition.type = type;
  e.condition.direction.type = SDL_HAPTIC_STEERING_AXIS;
  e.condition.length = SDL_HAPTIC_INFINITY;
  const auto coeff = static_cast<Sint16>(amount * 32767.0f);
  e.condition.right_sat[0] = e.condition.left_sat[0] = 0xFFFF;
  e.condition.right_coeff[0] = e.condition.left_coeff[0] = coeff;
  return e;
}

SDL_HapticEffect constant_effect(float level) {
  SDL_HapticEffect e{};
  e.constant.type = SDL_HAPTIC_CONSTANT;
  e.constant.direction.type = SDL_HAPTIC_STEERING_AXIS;
  e.constant.length = SDL_HAPTIC_INFINITY;
  e.constant.level = static_cast<Sint16>(level * 32767.0f);
  return e;
}

// Effect `i` at an amount.
SDL_HapticEffect effect_at(int i, float amount) {
  return i == kTorque ? constant_effect(amount) : condition_effect(static_cast<Uint16>(kEffects[i].feature), amount);
}

}  // namespace

// The game's forces: centering and friction are 0..0x7FFF; roll is a signed
// push on the wheel, 0x8000 +/- 0x7FFF (the road's buzz, bumps and hits), or 0
// when off.
Forces wheel_forces(const triforce::Outputs& outputs, float strength) {
  Forces forces;
  forces.centering = std::clamp(outputs.centering / 32767.0f * strength, 0.0f, 1.0f);
  forces.friction = std::clamp(outputs.friction / 32767.0f * strength, 0.0f, 1.0f);
  forces.roll = outputs.roll ? std::clamp((outputs.roll - 0x8000) / 32767.0f * strength, -1.0f, 1.0f) : 0.0f;
  return forces;
}

void rumble(SDL_Gamepad* gamepad, float roll) {
  // The road's buzz is too faint to feel; bumps and hits are not.
  const auto amount = static_cast<Uint16>(std::clamp(std::fabs(roll) * 2.0f, 0.0f, 1.0f) * 65535.0f);
  SDL_RumbleGamepad(gamepad, amount, amount / 2, amount ? 250 : 0);
}

// The effects are meant to play until stopped, but SDL can't ask DirectInput
// for that: it turns SDL_HAPTIC_INFINITY into an end about 71 minutes away
// (the length in microseconds, in 32 bits), which a wheel's driver may handle
// in its own way. So they also repeat without end, and keep() starts again
// any that stops (issue #24: a G29's forces stopped about 20 seconds into
// each race).
void ForceFeedback::open(SDL_Joystick* joystick) {
  haptic_ = SDL_OpenHapticFromJoystick(joystick);
  if (!haptic_) return;
  const Uint32 features = SDL_GetHapticFeatures(haptic_);
  if (features & SDL_HAPTIC_AUTOCENTER) SDL_SetHapticAutocenter(haptic_, 0);
  if (features & SDL_HAPTIC_GAIN) SDL_SetHapticGain(haptic_, 100);
  status_ = features & SDL_HAPTIC_STATUS;
  std::string started;
  for (int i = 0; i < kEffectCount; ++i) {
    if (!(features & kEffects[i].feature)) continue;
    const SDL_HapticEffect effect = effect_at(i, 0.0f);
    const int id = SDL_CreateHapticEffect(haptic_, &effect);
    if (id < 0) continue;
    SDL_RunHapticEffect(haptic_, id, SDL_HAPTIC_INFINITY);
    effects_[i].id = id;
    started += std::string(" ") + kEffects[i].name;
  }
  if (!started.empty()) std::fprintf(stderr, "[input] force feedback:%s\n", started.c_str());
}

void ForceFeedback::close() {
  if (haptic_) SDL_CloseHaptic(haptic_);
  haptic_ = nullptr;
}

bool ForceFeedback::play(const Forces& forces) {
  if (!haptic_ || std::none_of(effects_.begin(), effects_.end(), [](const Effect& e) { return e.id >= 0; })) return false;
  // Only what changed: the road's roll changes most frames, the spring and
  // friction seldom, and each update is a report to the wheel.
  const float amounts[kEffectCount] = {forces.centering, forces.friction, forces.roll};
  for (int i = 0; i < kEffectCount; ++i) {
    Effect& e = effects_[i];
    if (e.id < 0 || amounts[i] == e.sent) continue;
    update(i, effect_at(i, amounts[i]));
    e.sent = amounts[i];
  }
  return true;
}

// Starts again an effect that has stopped: one that ran out, or that stopped
// when another program took the device. The first time each one stops is
// logged (each time with OPENGP_LOG_FFB=1). A device that never says its
// effects are playing isn't asked any more.
void ForceFeedback::keep(std::chrono::steady_clock::time_point now) {
  if (!haptic_ || !status_ || now - checked_ < std::chrono::seconds(1)) return;
  checked_ = now;
  static const bool log_all = std::getenv("OPENGP_LOG_FFB") != nullptr;
  for (int i = 0; i < kEffectCount; ++i) {
    Effect& e = effects_[i];
    if (e.id < 0) continue;
    if (SDL_GetHapticEffectStatus(haptic_, e.id)) {
      e.stopped = 0;
      continue;
    }
    if (++e.stopped > 3) {
      std::fprintf(stderr, "[input] force feedback: the %s effect never says it is playing; no longer checked\n",
                   kEffects[i].name);
      status_ = false;
      return;
    }
    const bool ran = SDL_RunHapticEffect(haptic_, e.id, SDL_HAPTIC_INFINITY);
    if (++e.restarts == 1 || log_all) {
      std::fprintf(stderr, "[input] force feedback: the %s effect had stopped (%u time%s); %s\n", kEffects[i].name,
                   e.restarts, e.restarts == 1 ? "" : "s",
                   ran ? "started it again" : (std::string("could not start it again: ") + SDL_GetError()).c_str());
    }
  }
}

void ForceFeedback::update(int i, const SDL_HapticEffect& effect) {
  Effect& e = effects_[i];
  if (SDL_UpdateHapticEffect(haptic_, e.id, &effect) || e.failed) return;
  e.failed = true;
  std::fprintf(stderr, "[input] force feedback: the %s effect could not be changed: %s\n", kEffects[i].name,
               SDL_GetError());
}

void ForceFeedback::stop() {
  if (haptic_) SDL_StopHapticEffects(haptic_);
  for (Effect& e : effects_) e.sent = -2.0f;
}

}  // namespace input
