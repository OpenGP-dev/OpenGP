// SPDX-License-Identifier: GPL-3.0-or-later
//
// Writes 16-bit stereo audio to a WAV file (for --audio-dump). Samples are
// buffered and flushed with an updated header about once per second and on
// close(), keeping the timer thread free of per-buffer seeks while still
// leaving a valid file if the process exits without calling close().
#pragma once

#include <cstdio>
#include <string>
#include <vector>

#include "gekko/types.h"

namespace audio {

using namespace gekko;

class WavWriter {
 public:
  WavWriter() = default;
  ~WavWriter() { close(); }
  WavWriter(const WavWriter&) = delete;
  WavWriter& operator=(const WavWriter&) = delete;

  bool open(const std::string& path);
  void flush();
  void close();
  // Interleaved left/right samples. The first call sets the file's rate.
  void write(const s16* samples, u32 frames, u32 rate);

 private:
  void write_header(bool seek_back);

  std::FILE* file_ = nullptr;
  u32 rate_ = 0;
  u32 frames_ = 0;
  u32 flushed_frames_ = 0;
  bool header_dirty_ = false;
  std::vector<u8> buffer_;
};

}  // namespace audio
