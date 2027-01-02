// SPDX-License-Identifier: GPL-3.0-or-later

#include "audio/wav.h"

#include <bit>
#include <cstring>

#include "os/utf8.h"

namespace audio {

namespace {

void put16(u8* p, u32 v) {
  p[0] = static_cast<u8>(v);
  p[1] = static_cast<u8>(v >> 8);
}

void put32(u8* p, u32 v) {
  put16(p, v);
  put16(p + 2, v >> 16);
}

}  // namespace

bool WavWriter::open(const std::string& path) {
  close();
  file_ = os::fopen_utf8(path, "wb");
  rate_ = 0;
  frames_ = 0;
  flushed_frames_ = 0;
  header_dirty_ = false;
  buffer_.clear();
  if (file_) {
    // Reserve ~1 s at 48 kHz stereo so write() avoids reallocating on the timer thread.
    buffer_.reserve(192 * 1024);
    write_header(false);
    std::fflush(file_);
  }
  return file_ != nullptr;
}

void WavWriter::flush() {
  if (!file_) return;
  if (!buffer_.empty()) {
    std::fwrite(buffer_.data(), 1, buffer_.size(), file_);
    buffer_.clear();
  }
  if (header_dirty_) {
    write_header(true);
    std::fflush(file_);
    flushed_frames_ = frames_;
    header_dirty_ = false;
  }
}

void WavWriter::close() {
  if (!file_) return;
  flush();
  std::fclose(file_);
  file_ = nullptr;
}

void WavWriter::write(const s16* samples, u32 frames, u32 rate) {
  if (!file_) return;
  if (!rate_ && rate) {
    rate_ = rate;
    header_dirty_ = true;
  }
  if (frames == 0) return;

  // Little-endian on disk.
  const size_t bytes = static_cast<size_t>(frames) * 4;
  if constexpr (std::endian::native == std::endian::little) {
    const auto* src = reinterpret_cast<const u8*>(samples);
    buffer_.insert(buffer_.end(), src, src + bytes);
  } else {
    const size_t old_size = buffer_.size();
    buffer_.resize(old_size + bytes);
    u8* dst = buffer_.data() + old_size;
    for (u32 i = 0; i < frames * 2; ++i) put16(dst + i * 2, static_cast<u16>(samples[i]));
  }
  frames_ += frames;
  header_dirty_ = true;

  // Flush buffered samples and update the WAV header about once per second so
  // the timer thread avoids per-buffer fseek/flush syscalls while still
  // keeping the file valid if the process terminates via _Exit().
  const u32 flush_frames = rate_ ? rate_ : 32000;
  if (frames_ - flushed_frames_ >= flush_frames) flush();
}

void WavWriter::write_header(bool seek_back) {
  const u32 data_bytes = frames_ * 4;
  const u32 sample_rate = rate_ ? rate_ : 32000;
  u8 h[44] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' '};
  put32(h + 4, 36 + data_bytes);
  put32(h + 16, 16);  // fmt chunk size
  put16(h + 20, 1);   // PCM
  put16(h + 22, 2);   // channels
  put32(h + 24, sample_rate);
  put32(h + 28, sample_rate * 4);
  put16(h + 32, 4);   // block align
  put16(h + 34, 16);  // bits per sample
  h[36] = 'd', h[37] = 'a', h[38] = 't', h[39] = 'a';
  put32(h + 40, data_bytes);
  if (seek_back) std::fseek(file_, 0, SEEK_SET);
  std::fwrite(h, 1, sizeof(h), file_);
  if (seek_back) std::fseek(file_, 0, SEEK_END);
}

}  // namespace audio
