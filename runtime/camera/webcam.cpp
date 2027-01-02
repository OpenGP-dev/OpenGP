// SPDX-License-Identifier: GPL-3.0-or-later

#include "camera/webcam.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <tuple>

#include "camera/exposure.h"

#if defined(__ARM_NEON) && (defined(__aarch64__) || defined(_M_ARM64))
#include <arm_neon.h>
#define OPENGP_WEBCAM_NEON 1
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#endif

namespace camera {

namespace {

// How long the webcam stays on after the game's last request for a picture.
// While the game shows the pictures it asks for one every few frames.
constexpr auto kStayOn = std::chrono::seconds(5);

bool start_sdl_camera() { return SDL_WasInit(SDL_INIT_CAMERA) || SDL_InitSubSystem(SDL_INIT_CAMERA); }

// The webcam's smallest mode that still holds 320x240 (less to convert),
// preferring 4:3 and at least 15 frames a second.
bool choose_mode(SDL_CameraID id, SDL_CameraSpec* chosen) {
  int count = 0;
  SDL_CameraSpec** specs = SDL_GetCameraSupportedFormats(id, &count);
  if (!specs) return false;
  auto score = [](const SDL_CameraSpec& s) {
    const long long area = static_cast<long long>(s.width) * s.height;
    const bool big_enough = s.width >= kWidth && s.height >= kHeight;
    const bool four_by_three = s.width * 3 == s.height * 4;
    const bool fast_enough = s.framerate_denominator > 0 && s.framerate_numerator >= 15 * s.framerate_denominator;
    // Big enough first, then fast enough, then the smallest, then 4:3.
    return std::make_tuple(big_enough ? 0 : 1, fast_enough ? 0 : 1, big_enough ? area : -area, four_by_three ? 0 : 1);
  };
  const SDL_CameraSpec* best = nullptr;
  for (int i = 0; i < count; ++i)
    if (!best || score(*specs[i]) < score(*best)) best = specs[i];
  if (best) *chosen = *best;
  SDL_free(specs);
  return best != nullptr;
}

// Crops `frame` (RGB24) to 4:3 around its centre and scales it to 320x240,
// averaging the pixels each output pixel covers.
void crop_and_scale(const SDL_Surface* frame, u8* out) {
  const int w = frame->w, h = frame->h;
  int cw = w, ch = h;
  if (w * 3 > h * 4) cw = h * 4 / 3;
  else ch = w * 3 / 4;
  const int x0 = (w - cw) / 2, y0 = (h - ch) / 2;
  const auto* pixels = static_cast<const u8*>(frame->pixels);
  for (int oy = 0; oy < kHeight; ++oy) {
    const int sy0 = y0 + oy * ch / kHeight, sy1 = std::max(sy0 + 1, y0 + (oy + 1) * ch / kHeight);
    for (int ox = 0; ox < kWidth; ++ox) {
      const int sx0 = x0 + ox * cw / kWidth, sx1 = std::max(sx0 + 1, x0 + (ox + 1) * cw / kWidth);
      unsigned sum[3] = {0, 0, 0};
      for (int sy = sy0; sy < sy1; ++sy) {
        const u8* p = pixels + static_cast<std::size_t>(sy) * frame->pitch + static_cast<std::size_t>(sx0) * 3;
        for (int sx = sx0; sx < sx1; ++sx, p += 3) sum[0] += p[0], sum[1] += p[1], sum[2] += p[2];
      }
      const unsigned n = static_cast<unsigned>((sy1 - sy0) * (sx1 - sx0));
      u8* o = out + (static_cast<std::size_t>(oy) * kWidth + ox) * 3;
      for (int c = 0; c < 3; ++c) o[c] = static_cast<u8>(sum[c] / n);
    }
  }
}

struct YuvMatrix {
  int y_off;
  int cy, crv, cgu, cgv, cbu;
};

// Fixed-point (Q16) YUV->RGB matrices matching SDL's BT.601 and BT.709 spaces.
bool yuv_matrix(SDL_Colorspace cs, YuvMatrix* m) {
  if (cs == SDL_COLORSPACE_UNKNOWN) cs = SDL_COLORSPACE_YUV_DEFAULT;
  const bool full = SDL_ISCOLORSPACE_FULL_RANGE(cs);
  if (SDL_ISCOLORSPACE_MATRIX_BT601(cs)) {
    *m = full ? YuvMatrix{0, 65536, 91881, -22554, -46802, 116130}
              : YuvMatrix{16, 76309, 104597, -25675, -53279, 132201};
    return true;
  }
  if (SDL_ISCOLORSPACE_MATRIX_BT709(cs)) {
    *m = full ? YuvMatrix{0, 65536, 103206, -12276, -30679, 121609}
              : YuvMatrix{16, 76309, 117489, -13975, -34925, 138438};
    return true;
  }
  return false;
}

// Direct 4:3 centre-crop + 2x2-tap anti-aliased scale + YUV->RGB for NV12 / NV21
// (2-plane 4:2:0: Y plane followed by interleaved UV/VU plane).
// Runs in O(320x240) constant work independent of camera resolution (exact 2x2
// box filter at 640x480 and 1:1 at 320x240; 4-tap symmetric supersampling at
// 720p/1080p/4K).
void crop_and_scale_nv12(const SDL_Surface* frame, u8* out, const YuvMatrix& m, bool swap_uv) {
  const int w = frame->w, h = frame->h;
  int cw = w, ch = h;
  if (w * 3 > h * 4) cw = h * 4 / 3;
  else ch = w * 3 / 4;
  const int x0 = (w - cw) / 2, y0 = (h - ch) / 2;

  int sx_a[kWidth], sx_b[kWidth], ux_a[kWidth], ux_b[kWidth];
  for (int ox = 0; ox < kWidth; ++ox) {
    const int sx0 = x0 + ox * cw / kWidth;
    const int sx1 = std::max(sx0 + 1, x0 + (ox + 1) * cw / kWidth);
    const int span = sx1 - sx0;
    sx_a[ox] = sx0 + (span >> 2);
    sx_b[ox] = sx0 + ((span * 3) >> 2);
    ux_a[ox] = (sx_a[ox] >> 1) * 2;
    ux_b[ox] = (sx_b[ox] >> 1) * 2;
  }

  const auto* y_plane = static_cast<const u8*>(frame->pixels);
  const std::size_t pitch = static_cast<std::size_t>(frame->pitch);
  const u8* uv_plane = y_plane + pitch * static_cast<std::size_t>(h);
  const int u_off = swap_uv ? 1 : 0, v_off = swap_uv ? 0 : 1;
  const int y_off_q2 = m.y_off << 2;

#ifdef OPENGP_WEBCAM_NEON
  const int32x4_t v_yoff = vdupq_n_s32(y_off_q2);
  const int32x4_t v_128 = vdupq_n_s32(128 << 2);
  const int32x4_t v_cy = vdupq_n_s32(m.cy);
  const int32x4_t v_crv = vdupq_n_s32(m.crv);
  const int32x4_t v_cgu = vdupq_n_s32(m.cgu);
  const int32x4_t v_cgv = vdupq_n_s32(m.cgv);
  const int32x4_t v_cbu = vdupq_n_s32(m.cbu);
  const int32x4_t v_half = vdupq_n_s32(1 << 17);
#endif

  for (int oy = 0; oy < kHeight; ++oy) {
    const int sy0 = y0 + oy * ch / kHeight;
    const int sy1 = std::max(sy0 + 1, y0 + (oy + 1) * ch / kHeight);
    const int span_y = sy1 - sy0;
    const int sya = sy0 + (span_y >> 2);
    const int syb = sy0 + ((span_y * 3) >> 2);
    const u8* ya = y_plane + static_cast<std::size_t>(sya) * pitch;
    const u8* yb = y_plane + static_cast<std::size_t>(syb) * pitch;
    const u8* uva = uv_plane + static_cast<std::size_t>(sya >> 1) * pitch;
    const u8* uvb = uv_plane + static_cast<std::size_t>(syb >> 1) * pitch;
    u8* dst = out + static_cast<std::size_t>(oy) * kWidth * 3;
#ifdef OPENGP_WEBCAM_NEON
    for (int ox = 0; ox < kWidth; ox += 8, dst += 24) {
      int32_t yv[8], uv[8], vv[8];
      for (int i = 0; i < 8; ++i) {
        const int xa = sx_a[ox + i], xb = sx_b[ox + i];
        const int ua = ux_a[ox + i], ub = ux_b[ox + i];
        yv[i] = int(ya[xa]) + ya[xb] + yb[xa] + yb[xb];
        uv[i] = int(uva[ua + u_off]) + uva[ub + u_off] + uvb[ua + u_off] + uvb[ub + u_off];
        vv[i] = int(uva[ua + v_off]) + uva[ub + v_off] + uvb[ua + v_off] + uvb[ub + v_off];
      }
      auto conv4 = [&](int off, int16x4_t& r16, int16x4_t& g16, int16x4_t& b16) {
        const int32x4_t y4 = vsubq_s32(vld1q_s32(yv + off), v_yoff);
        const int32x4_t u4 = vsubq_s32(vld1q_s32(uv + off), v_128);
        const int32x4_t v4 = vsubq_s32(vld1q_s32(vv + off), v_128);
        const int32x4_t c = vmlaq_s32(v_half, v_cy, y4);
        r16 = vmovn_s32(vshrq_n_s32(vmlaq_s32(c, v_crv, v4), 18));
        g16 = vmovn_s32(vshrq_n_s32(vmlaq_s32(vmlaq_s32(c, v_cgu, u4), v_cgv, v4), 18));
        b16 = vmovn_s32(vshrq_n_s32(vmlaq_s32(c, v_cbu, u4), 18));
      };
      int16x4_t r0, g0, b0, r1, g1, b1;
      conv4(0, r0, g0, b0);
      conv4(4, r1, g1, b1);
      uint8x8x3_t rgb;
      rgb.val[0] = vqmovun_s16(vcombine_s16(r0, r1));
      rgb.val[1] = vqmovun_s16(vcombine_s16(g0, g1));
      rgb.val[2] = vqmovun_s16(vcombine_s16(b0, b1));
      vst3_u8(dst, rgb);
    }
#else
    for (int ox = 0; ox < kWidth; ++ox, dst += 3) {
      const int xa = sx_a[ox], xb = sx_b[ox];
      const int ua = ux_a[ox], ub = ux_b[ox];
      const int y4 = int(ya[xa]) + ya[xb] + yb[xa] + yb[xb] - y_off_q2;
      const int u4 = int(uva[ua + u_off]) + uva[ub + u_off] + uvb[ua + u_off] + uvb[ub + u_off] - (128 << 2);
      const int v4 = int(uva[ua + v_off]) + uva[ub + v_off] + uvb[ua + v_off] + uvb[ub + v_off] - (128 << 2);
      const int c = m.cy * y4 + (1 << 17);
      dst[0] = static_cast<u8>(std::clamp((c + m.crv * v4) >> 18, 0, 255));
      dst[1] = static_cast<u8>(std::clamp((c + m.cgu * u4 + m.cgv * v4) >> 18, 0, 255));
      dst[2] = static_cast<u8>(std::clamp((c + m.cbu * u4) >> 18, 0, 255));
    }
#endif
  }
}

// Direct 4:3 centre-crop + 2x2-tap anti-aliased scale + YUV->RGB for packed
// 4:2:2 formats (YUY2, UYVY, YVYU: 4 bytes per 2 horizontal pixels).
template <int Y0, int Y1, int U, int V>
void crop_and_scale_packed422(const SDL_Surface* frame, u8* out, const YuvMatrix& m) {
  const int w = frame->w, h = frame->h;
  int cw = w, ch = h;
  if (w * 3 > h * 4) cw = h * 4 / 3;
  else ch = w * 3 / 4;
  const int x0 = (w - cw) / 2, y0 = (h - ch) / 2;

  int yx_a[kWidth], yx_b[kWidth], mp_a[kWidth], mp_b[kWidth];
  for (int ox = 0; ox < kWidth; ++ox) {
    const int sx0 = x0 + ox * cw / kWidth;
    const int sx1 = std::max(sx0 + 1, x0 + (ox + 1) * cw / kWidth);
    const int span = sx1 - sx0;
    const int sxa = sx0 + (span >> 2);
    const int sxb = sx0 + ((span * 3) >> 2);
    mp_a[ox] = (sxa >> 1) * 4;
    mp_b[ox] = (sxb >> 1) * 4;
    yx_a[ox] = mp_a[ox] + ((sxa & 1) ? Y1 : Y0);
    yx_b[ox] = mp_b[ox] + ((sxb & 1) ? Y1 : Y0);
  }

  const auto* pixels = static_cast<const u8*>(frame->pixels);
  const std::size_t pitch = static_cast<std::size_t>(frame->pitch);
  const int y_off_q2 = m.y_off << 2;

#ifdef OPENGP_WEBCAM_NEON
  const int32x4_t v_yoff = vdupq_n_s32(y_off_q2);
  const int32x4_t v_128 = vdupq_n_s32(128 << 2);
  const int32x4_t v_cy = vdupq_n_s32(m.cy);
  const int32x4_t v_crv = vdupq_n_s32(m.crv);
  const int32x4_t v_cgu = vdupq_n_s32(m.cgu);
  const int32x4_t v_cgv = vdupq_n_s32(m.cgv);
  const int32x4_t v_cbu = vdupq_n_s32(m.cbu);
  const int32x4_t v_half = vdupq_n_s32(1 << 17);
#endif

  for (int oy = 0; oy < kHeight; ++oy) {
    const int sy0 = y0 + oy * ch / kHeight;
    const int sy1 = std::max(sy0 + 1, y0 + (oy + 1) * ch / kHeight);
    const int span_y = sy1 - sy0;
    const int sya = sy0 + (span_y >> 2);
    const int syb = sy0 + ((span_y * 3) >> 2);
    const u8* ra = pixels + static_cast<std::size_t>(sya) * pitch;
    const u8* rb = pixels + static_cast<std::size_t>(syb) * pitch;
    u8* dst = out + static_cast<std::size_t>(oy) * kWidth * 3;
#ifdef OPENGP_WEBCAM_NEON
    for (int ox = 0; ox < kWidth; ox += 8, dst += 24) {
      int32_t yv[8], uv[8], vv[8];
      for (int i = 0; i < 8; ++i) {
        const int ya_i = yx_a[ox + i], yb_i = yx_b[ox + i];
        const int ma = mp_a[ox + i], mb = mp_b[ox + i];
        yv[i] = int(ra[ya_i]) + ra[yb_i] + rb[ya_i] + rb[yb_i];
        uv[i] = int(ra[ma + U]) + ra[mb + U] + rb[ma + U] + rb[mb + U];
        vv[i] = int(ra[ma + V]) + ra[mb + V] + rb[ma + V] + rb[mb + V];
      }
      auto conv4 = [&](int off, int16x4_t& r16, int16x4_t& g16, int16x4_t& b16) {
        const int32x4_t y4 = vsubq_s32(vld1q_s32(yv + off), v_yoff);
        const int32x4_t u4 = vsubq_s32(vld1q_s32(uv + off), v_128);
        const int32x4_t v4 = vsubq_s32(vld1q_s32(vv + off), v_128);
        const int32x4_t c = vmlaq_s32(v_half, v_cy, y4);
        r16 = vmovn_s32(vshrq_n_s32(vmlaq_s32(c, v_crv, v4), 18));
        g16 = vmovn_s32(vshrq_n_s32(vmlaq_s32(vmlaq_s32(c, v_cgu, u4), v_cgv, v4), 18));
        b16 = vmovn_s32(vshrq_n_s32(vmlaq_s32(c, v_cbu, u4), 18));
      };
      int16x4_t r0, g0, b0, r1, g1, b1;
      conv4(0, r0, g0, b0);
      conv4(4, r1, g1, b1);
      uint8x8x3_t rgb;
      rgb.val[0] = vqmovun_s16(vcombine_s16(r0, r1));
      rgb.val[1] = vqmovun_s16(vcombine_s16(g0, g1));
      rgb.val[2] = vqmovun_s16(vcombine_s16(b0, b1));
      vst3_u8(dst, rgb);
    }
#else
    for (int ox = 0; ox < kWidth; ++ox, dst += 3) {
      const int ya_i = yx_a[ox], yb_i = yx_b[ox];
      const int ma = mp_a[ox], mb = mp_b[ox];
      const int y4 = int(ra[ya_i]) + ra[yb_i] + rb[ya_i] + rb[yb_i] - y_off_q2;
      const int u4 = int(ra[ma + U]) + ra[mb + U] + rb[ma + U] + rb[mb + U] - (128 << 2);
      const int v4 = int(ra[ma + V]) + ra[mb + V] + rb[ma + V] + rb[mb + V] - (128 << 2);
      const int c = m.cy * y4 + (1 << 17);
      dst[0] = static_cast<u8>(std::clamp((c + m.crv * v4) >> 18, 0, 255));
      dst[1] = static_cast<u8>(std::clamp((c + m.cgu * u4 + m.cgv * v4) >> 18, 0, 255));
      dst[2] = static_cast<u8>(std::clamp((c + m.cbu * u4) >> 18, 0, 255));
    }
#endif
  }
}

// The webcam called `name`, or the first one if there is none of that name;
// 0 if there are no webcams.
SDL_CameraID find(const std::string& name) {
  int count = 0;
  SDL_CameraID* ids = SDL_GetCameras(&count);
  SDL_CameraID id = 0;
  for (int i = 0; ids && i < count && !id; ++i)
    if (const char* n = SDL_GetCameraName(ids[i]); n && name == n) id = ids[i];
  if (!id && ids && count > 0) id = ids[0];
  SDL_free(ids);
  return id;
}

}  // namespace

Webcam::~Webcam() {
  {
    std::lock_guard lock(mutex_);
    stop_ = true;
  }
  wake_.notify_all();
  if (thread_.joinable()) thread_.join();
}

std::vector<std::string> Webcam::names() {
  std::vector<std::string> names;
  if (!start_sdl_camera()) return names;
  int count = 0;
  if (SDL_CameraID* ids = SDL_GetCameras(&count)) {
    for (int i = 0; i < count; ++i)
      if (const char* n = SDL_GetCameraName(ids[i])) names.emplace_back(n);
    SDL_free(ids);
  }
  return names;
}

bool Webcam::choose(const std::string& name, std::string* error) {
  if (!start_sdl_camera()) {
    *error = std::string("no camera support: ") + SDL_GetError();
    return false;
  }
  const SDL_CameraID id = find(name);
  if (!id) {
    *error = "no webcam found";
    return false;
  }
  const char* n = SDL_GetCameraName(id);
  name_ = n ? n : "webcam";
  thread_ = std::thread([this] { run(); });
  return true;
}

bool Webcam::picture(u8* rgb) {
  std::lock_guard lock(mutex_);
  // The game's start-up check asks for one picture, and a grey one does:
  // the webcam stays off until the game asks again (a photo, the test menu).
  if (!asked_before_) {
    asked_before_ = true;
    return false;
  }
  asked_ = std::chrono::steady_clock::now();
  if (!on_) {
    on_ = true;
    wake_.notify_one();
  }
  if (latest_.size() != kPictureSize) return false;
  std::memcpy(rgb, latest_.data(), kPictureSize);
  return true;
}

bool Webcam::convert_frame(SDL_Surface* frame, u8* out) {
  if (!frame || !out || frame->w <= 0 || frame->h <= 0) return false;
  const auto fmt = frame->format;
  const bool fast_candidate =
      fmt == SDL_PIXELFORMAT_RGB24 || fmt == SDL_PIXELFORMAT_NV12 || fmt == SDL_PIXELFORMAT_NV21 ||
      fmt == SDL_PIXELFORMAT_YUY2 || fmt == SDL_PIXELFORMAT_UYVY || fmt == SDL_PIXELFORMAT_YVYU;
  if (fast_candidate) {
    YuvMatrix m{};
    const bool is_rgb24 = fmt == SDL_PIXELFORMAT_RGB24;
    const bool need_lock = SDL_MUSTLOCK(frame);
    if (is_rgb24 || yuv_matrix(SDL_GetSurfaceColorspace(frame), &m)) {
      if (!need_lock || SDL_LockSurface(frame)) {
        bool handled = false;
        if (frame->pixels) {
          if (is_rgb24 && frame->pitch >= frame->w * 3) {
            crop_and_scale(frame, out);
            handled = true;
          } else if ((fmt == SDL_PIXELFORMAT_NV12 || fmt == SDL_PIXELFORMAT_NV21) &&
                     frame->w >= 2 && frame->h >= 2 && (frame->w & 1) == 0 && (frame->h & 1) == 0 &&
                     frame->pitch >= frame->w) {
            crop_and_scale_nv12(frame, out, m, fmt == SDL_PIXELFORMAT_NV21);
            handled = true;
          } else if ((fmt == SDL_PIXELFORMAT_YUY2 || fmt == SDL_PIXELFORMAT_UYVY || fmt == SDL_PIXELFORMAT_YVYU) &&
                     frame->w >= 2 && (frame->w & 1) == 0 && frame->pitch >= frame->w * 2) {
            if (fmt == SDL_PIXELFORMAT_YUY2) crop_and_scale_packed422<0, 2, 1, 3>(frame, out, m);
            else if (fmt == SDL_PIXELFORMAT_UYVY) crop_and_scale_packed422<1, 3, 0, 2>(frame, out, m);
            else crop_and_scale_packed422<0, 2, 3, 1>(frame, out, m);
            handled = true;
          }
        }
        if (need_lock) SDL_UnlockSurface(frame);
        if (handled) return true;
      }
    }
  }
  SDL_Surface* converted = SDL_ConvertSurface(frame, SDL_PIXELFORMAT_RGB24);
  if (!converted) return false;
  crop_and_scale(converted, out);
  SDL_DestroySurface(converted);
  return true;
}

// Opens the webcam, found by its name again (it may have been plugged in
// again since), or says why it can't.
SDL_Camera* Webcam::open() {
  const SDL_CameraID id = find(name_);
  SDL_CameraSpec spec{};
  SDL_Camera* camera = id ? SDL_OpenCamera(id, choose_mode(id, &spec) ? &spec : nullptr) : nullptr;
  if (!camera)
    std::fprintf(stderr, "[camera] %s: %s, so there are no pictures\n", name_.c_str(),
                 id ? SDL_GetError() : "not found");
  return camera;
}

void Webcam::run() {
#ifdef _WIN32
  // SDL opens a webcam through Media Foundation, which needs COM on this thread.
  const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
#endif
  std::vector<u8> picture(kPictureSize);
  bool denied = false;
  for (;;) {
    {
      std::unique_lock lock(mutex_);
      wake_.wait(lock, [this] { return stop_ || on_; });
      if (stop_) break;
    }
    SDL_Camera* camera = denied ? nullptr : open();
    bool first = true;
    Warmup warmup;
    warmup.start();
    AutoGain gain;
    for (;;) {
      {
        std::lock_guard lock(mutex_);
        if (stop_) break;
        if (std::chrono::steady_clock::now() - asked_ >= kStayOn) {
          on_ = false;
          latest_.clear();  // not to show the next player this one's picture
          break;
        }
      }
      // -1 denied, 0 not decided yet, 1 allowed (an int before SDL 3.4).
      const int permission = camera ? static_cast<int>(SDL_GetCameraPermissionState(camera)) : 0;
      if (permission < 0) {
        std::fprintf(stderr, "[camera] %s: access was denied, so there are no pictures\n", name_.c_str());
        denied = true;
        SDL_CloseCamera(camera);
        camera = nullptr;
      }
      SDL_Surface* frame = permission > 0 ? SDL_AcquireCameraFrame(camera, nullptr) : nullptr;
      if (!frame) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        continue;
      }
      const int w = frame->w, h = frame->h;
      const bool ok = convert_frame(frame, picture.data());
      SDL_ReleaseCameraFrame(camera, frame);
      if (!ok) continue;
      // Not while its exposure settles, and brightened in a dim room
      // (exposure.h).
      const double mean = mean_brightness(picture.data(), kPictureSize / 3);
      if (!warmup.frame(mean, Warmup::Clock::now())) continue;
      gain.apply(picture.data(), kPictureSize / 3, mean);
      {
        std::lock_guard lock(mutex_);
        latest_ = picture;
      }
      if (first) std::fprintf(stderr, "[camera] %s: on, %dx%d\n", name_.c_str(), w, h);
      first = false;
    }
    if (camera) {
      SDL_CloseCamera(camera);
      std::fprintf(stderr, "[camera] %s: off\n", name_.c_str());
    }
  }
#ifdef _WIN32
  if (com) CoUninitialize();
#endif
}

}  // namespace camera
