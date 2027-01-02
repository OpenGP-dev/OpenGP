// SPDX-License-Identifier: GPL-3.0-or-later
//
// The sound output's queue (runtime/audio/host.h), on SDL's dummy audio
// driver, which plays in real time without a sound card.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <SDL3/SDL.h>

#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "audio/host.h"
#include "audio/wav.h"

namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

// Pushes 5 ms bursts in real time for `duration`, as the game does.
void play(audio::HostOutput& out, std::chrono::milliseconds duration) {
  constexpr gekko::u32 kRate = 32000, kFrames = kRate / 200;
  const std::vector<gekko::s16> burst(kFrames * 2, 0);
  const auto end = Clock::now() + duration;
  auto next = Clock::now();
  while (Clock::now() < end) {
    out.push(burst.data(), kFrames, kRate);
    next += 5ms;
    std::this_thread::sleep_until(next);
  }
}

bool open(audio::HostOutput& out) {
  SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy");
  std::string error;
  if (!out.init(0.0f, &error)) {
    MESSAGE("no dummy audio driver: " << error);
    return false;
  }
  return true;
}

// The controller lets the queue sit up to 60 ms above the target before it
// drops samples (kResyncMs in host.cpp), and a busy machine (a shared CI
// runner) can keep it there for a while, so that is the bound to check: a
// queue still holding the 400 ms stall would be far above it.
constexpr double kSlackMs = 60.0;

}  // namespace

TEST_CASE("after the device stalls, the sound catches up at once instead of running late") {
  audio::HostOutput out;
  if (!open(out)) return;
  play(out, 500ms);
  const double target = out.target_ms();
  CHECK(target >= 30.0);
  CHECK(out.queue_ms() < target + kSlackMs);

  // The device stops taking samples for a while (as while the system
  // switches to another device): the queue fills up.
  out.set_paused(true);
  play(out, 400ms);
  out.set_paused(false);
  // Within a second it is back near the target (the old controller, at 0.5%
  // faster, took about 20 seconds).
  play(out, 1000ms);
  CHECK(out.resyncs() >= 1);
  CHECK(out.queue_ms() < target + kSlackMs);
}

namespace {

gekko::u16 get_le16(const gekko::u8* p) { return static_cast<gekko::u16>(p[0] | (gekko::u16{p[1]} << 8)); }

gekko::u32 get_le32(const gekko::u8* p) {
  return gekko::u32{get_le16(p)} | (gekko::u32{get_le16(p + 2)} << 16);
}

std::vector<gekko::u8> read_all_bytes(const std::filesystem::path& p) {
  std::ifstream ifs(p, std::ios::binary);
  return std::vector<gekko::u8>((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

}  // namespace

TEST_CASE("WavWriter buffers writes, flushes periodically and on close, and emits exact PCM WAV") {
  const auto path = std::filesystem::temp_directory_path() / "opengp_test_wav_writer.wav";
  std::error_code ec;
  std::filesystem::remove(path, ec);

  // 1. Empty open + close produces a valid 44-byte WAV header.
  {
    audio::WavWriter wav;
    REQUIRE(wav.open(path.string()));
    wav.close();
    const auto bytes = read_all_bytes(path);
    REQUIRE(bytes.size() == 44);
    CHECK(std::memcmp(bytes.data(), "RIFF", 4) == 0);
    CHECK(get_le32(bytes.data() + 4) == 36);
    CHECK(std::memcmp(bytes.data() + 8, "WAVEfmt ", 8) == 0);
    CHECK(get_le16(bytes.data() + 20) == 1);      // PCM
    CHECK(get_le16(bytes.data() + 22) == 2);      // stereo
    CHECK(get_le32(bytes.data() + 24) == 32000);  // default rate
    CHECK(get_le32(bytes.data() + 40) == 0);      // data_bytes
  }

  // 2. 250 x 5 ms bursts (40,000 frames = 1.25 s at 32 kHz): periodic ~1 s flush
  // updates the header on disk before close(), and close() flushes the tail.
  {
    constexpr gekko::u32 kRate = 32000;
    constexpr gekko::u32 kFramesPerBuf = 160;
    constexpr gekko::u32 kBuffers = 250;
    constexpr gekko::u32 kTotalFrames = kFramesPerBuf * kBuffers;
    std::vector<gekko::s16> expected(kTotalFrames * 2);
    for (gekko::u32 i = 0; i < kTotalFrames; ++i) {
      expected[2 * i + 0] = static_cast<gekko::s16>((i * 251) - 16384);
      expected[2 * i + 1] = static_cast<gekko::s16>(16384 - (i * 199));
    }

    audio::WavWriter wav;
    REQUIRE(wav.open(path.string()));
    for (gekko::u32 b = 0; b < kBuffers; ++b) {
      wav.write(expected.data() + b * kFramesPerBuf * 2, kFramesPerBuf, kRate);
    }

    // Before close(): the periodic 1 s flush must have written >= 32,000 frames and updated header.
    const auto mid_bytes = read_all_bytes(path);
    REQUIRE(mid_bytes.size() >= 44 + 32000 * 4);
    const gekko::u32 mid_data_bytes = get_le32(mid_bytes.data() + 40);
    CHECK(mid_data_bytes >= 32000 * 4);
    CHECK(mid_bytes.size() == 44 + mid_data_bytes);

    // Explicit flush() flushes the remaining buffered tail before close().
    wav.flush();
    const auto flushed_bytes = read_all_bytes(path);
    REQUIRE(flushed_bytes.size() == 44 + kTotalFrames * 4);
    CHECK(get_le32(flushed_bytes.data() + 40) == kTotalFrames * 4);

    wav.close();
    const auto final_bytes = read_all_bytes(path);
    REQUIRE(final_bytes.size() == 44 + kTotalFrames * 4);
    CHECK(std::memcmp(final_bytes.data(), "RIFF", 4) == 0);
    CHECK(get_le32(final_bytes.data() + 4) == 36 + kTotalFrames * 4);
    CHECK(std::memcmp(final_bytes.data() + 8, "WAVEfmt ", 8) == 0);
    CHECK(get_le32(final_bytes.data() + 16) == 16);
    CHECK(get_le16(final_bytes.data() + 20) == 1);
    CHECK(get_le16(final_bytes.data() + 22) == 2);
    CHECK(get_le32(final_bytes.data() + 24) == kRate);
    CHECK(get_le32(final_bytes.data() + 28) == kRate * 4);
    CHECK(get_le16(final_bytes.data() + 32) == 4);
    CHECK(get_le16(final_bytes.data() + 34) == 16);
    CHECK(std::memcmp(final_bytes.data() + 36, "data", 4) == 0);
    CHECK(get_le32(final_bytes.data() + 40) == kTotalFrames * 4);
    for (gekko::u32 i = 0; i < kTotalFrames * 2; ++i) {
      const gekko::s16 sample = static_cast<gekko::s16>(get_le16(final_bytes.data() + 44 + i * 2));
      REQUIRE(sample == expected[i]);
    }
  }

  // 3. 48 kHz sample rate header check.
  {
    const gekko::s16 stereo[8] = {-32768, 32767, -1, 0, 1234, -5678, 42, -42};
    {
      audio::WavWriter wav;
      REQUIRE(wav.open(path.string()));
      wav.write(stereo, 4, 48000);
    }  // destructor closes & flushes
    const auto bytes = read_all_bytes(path);
    REQUIRE(bytes.size() == 44 + 16);
    CHECK(get_le32(bytes.data() + 24) == 48000);
    CHECK(get_le32(bytes.data() + 28) == 48000 * 4);
    CHECK(get_le32(bytes.data() + 40) == 16);
    for (int i = 0; i < 8; ++i) CHECK(static_cast<gekko::s16>(get_le16(bytes.data() + 44 + i * 2)) == stereo[i]);
  }

  std::filesystem::remove(path, ec);
}
