// SPDX-License-Identifier: GPL-3.0-or-later
//
// The renderer, off screen, on the GPU API it picks (or the one
// OPENGP_GPU_DRIVER names): a frame with an EFB clear, textured TEV draws
// with and without a depth test (and with an early one), colour and depth
// peeks, and a copy to the XFB, which is captured. It creates every shader and
// checks that each backend's resource bindings and vertex inputs match them.
//
// Without a GPU device (CI's Linux runners have none) it is skipped: exit
// code 77.

#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest.h>

#include <SDL3/SDL.h>

#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>

#include "gx/frame.h"
#include "video/renderer.h"

namespace {

using gekko::u32;
using gekko::u8;

bool g_skipped = false;

constexpr u32 kTexture = 1, kXfb = 2;
constexpr u32 kWidth = gx::kEfbWidth, kHeight = gx::kEfbHeight;

// RGBA8, red in the lowest byte. A 2x2 texture: red, green / blue, white with
// alpha 0x80.
constexpr u32 kTexels[4] = {0xFF0000FF, 0xFF00FF00, 0xFFFF0000, 0x80FFFFFF};
constexpr u32 kClearColor = 0x44332211;
constexpr float kClearZ = 0.25f, kFrontZ = 0.125f;

// Pipeline keys (gx::PipelineKey): colour and alpha writes; a GX LESS depth
// test; depth writes; the depth test before the alpha test.
constexpr u32 kWrite = 1u << 15 | 1u << 16;
constexpr u32 kDepthLess = 1u << 17 | 1u << 18;
constexpr u32 kDepthWrite = 1u << 21;
constexpr u32 kEarlyZ = 1u << 22;

// One TEV stage whose colour and alpha are texture map 0's, at texture
// coordinate 0 (scaled so that s and t run across the texture).
gx::PixelUniforms texture_stage() {
  gx::PixelUniforms u{};
  u.misc[0] = 1;  // genmode: one texture coordinate, one stage
  // Colour: a, b, c zero (15), d the texture's colour (8), clamped.
  u.stages[0][0] = 8u | 15u << 4 | 15u << 8 | 15u << 12 | 1u << 19;
  // Alpha: a, b, c zero (7), d the texture's alpha (4), clamped.
  u.stages[0][1] = 4u << 4 | 7u << 7 | 7u << 10 | 7u << 13 | 1u << 19;
  u.orders[0][0] = 1u << 6 | 7u << 7;  // map 0 and coordinate 0, enabled; no rasterised colour
  u.orders[0][1] = 0u | 1u << 2;       // swap table 0: red, green
  u.orders[1][1] = 2u | 3u << 2;       // blue, alpha
  u.texsize[0][0] = u.texsize[0][1] = 2;
  u.tcscale[0][0] = u.tcscale[0][1] = 2;
  return u;
}

gx::DrawState draw_state(u32 pipeline) {
  gx::DrawState s{};
  s.pipeline.bits = pipeline;
  s.textures[0].texture = kTexture;  // mode 0: clamped, nearest
  s.scissor[2] = static_cast<gekko::s32>(kWidth);
  s.scissor[3] = static_cast<gekko::s32>(kHeight);
  return s;
}

// Draws the whole texture over a rectangle of the EFB (in its pixels) at depth z.
void quad(gx::Frame& f, u32 state, float x0, float y0, float x1, float y1, float z) {
  const u32 first = static_cast<u32>(f.vertices.size());
  const float corners[4][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};
  for (const auto& [s, t] : corners) {
    gx::Vertex v{};
    v.pos[0] = (x0 + (x1 - x0) * s) / (kWidth / 2.0f) - 1.0f;  // +y up
    v.pos[1] = 1.0f - (y0 + (y1 - y0) * t) / (kHeight / 2.0f);
    v.pos[2] = z;
    v.pos[3] = 1.0f;
    v.tex[0][0] = s;
    v.tex[0][1] = t;
    v.tex[0][2] = 1.0f;
    f.vertices.push_back(v);
  }
  const u32 first_index = static_cast<u32>(f.indices.size());
  for (u32 i : {0u, 1u, 2u, 2u, 1u, 3u}) f.indices.push_back(first + i);
  f.draws.push_back({state, first_index, 6});
  f.commands.push_back({gx::Command::Type::Draw, static_cast<u32>(f.draws.size() - 1)});
}

std::unique_ptr<gx::Frame> make_frame(const std::shared_ptr<gx::EfbReadback>& color,
                                      const std::shared_ptr<gx::EfbReadback>& depth) {
  auto f = std::make_unique<gx::Frame>();
  f->texels.resize(sizeof(kTexels));
  std::memcpy(f->texels.data(), kTexels, sizeof(kTexels));
  f->uploads.push_back({kTexture, 2, 2, 1, 0});
  f->uniforms.push_back(texture_stage());
  f->states = {draw_state(kWrite), draw_state(kWrite | kDepthLess),
               draw_state(kWrite | kDepthLess | kDepthWrite | kEarlyZ)};

  f->clears.push_back({0, 0, kWidth, kHeight, true, true, true, kClearColor, kClearZ});
  f->commands.push_back({gx::Command::Type::Clear, 0});
  quad(*f, 0, 0, 0, 320, 528, 0.5f);         // the left half, with no depth test
  quad(*f, 1, 320, 0, 640, 528, 0.5f);       // the right half, behind the clear: not drawn
  quad(*f, 2, 320, 264, 640, 528, kFrontZ);  // its bottom half, in front: drawn, with its depth

  f->readbacks = {color, depth};
  f->commands.push_back({gx::Command::Type::Readback, 0});
  f->commands.push_back({gx::Command::Type::Readback, 1});

  gx::CopyCmd copy{};
  copy.dest = kXfb;
  copy.src_width = copy.width = kWidth;
  copy.src_height = copy.height = kHeight;
  copy.format = gx::CopyFormat::XFB;
  copy.gamma = 1.0f;
  copy.filter[1] = 64;  // the row itself, unfiltered
  f->copies.push_back(copy);
  f->commands.push_back({gx::Command::Type::Copy, 0});
  f->xfb = kXfb;
  f->xfb_width = kWidth;
  f->xfb_height = kHeight;
  return f;
}

// What the EFB holds at (x, y), in EFB pixels.
u32 expected_color(u32 x, u32 y) {
  if (x < 320) return kTexels[(y >= 264 ? 2 : 0) + (x >= 160 ? 1 : 0)];
  if (y < 264) return kClearColor;
  return kTexels[(y >= 396 ? 2 : 0) + (x >= 480 ? 1 : 0)];
}

u32 expected_depth(u32 x, u32 y) {
  return static_cast<u32>((x >= 320 && y >= 264 ? kFrontZ : kClearZ) * 16777216.0f);
}

// The middle of each area the frame draws differently.
constexpr u32 kPoints[][2] = {{80, 132},  {240, 132}, {80, 396},  {240, 396}, {480, 132},
                              {400, 330}, {560, 330}, {400, 462}, {560, 462}};

class ScopedEnv {
 public:
  ScopedEnv(const char* name, const char* value) : name_(name) {
    if (const char* old = std::getenv(name)) {
      had_old_ = true;
      old_ = old;
    }
    set(value);
  }
  ~ScopedEnv() {
    if (had_old_) set(old_.c_str());
    else unset();
  }
  ScopedEnv(const ScopedEnv&) = delete;
  ScopedEnv& operator=(const ScopedEnv&) = delete;

 private:
  void set(const char* value) {
#ifdef _WIN32
    _putenv_s(name_, value);
#else
    ::setenv(name_, value, 1);
#endif
  }
  void unset() {
#ifdef _WIN32
    _putenv_s(name_, "");
#else
    ::unsetenv(name_);
#endif
  }

  const char* name_;
  bool had_old_ = false;
  std::string old_;
};

}  // namespace

TEST_CASE("a frame renders the same on every GPU API") {
  if (!SDL_Init(SDL_INIT_VIDEO)) {
    MESSAGE("skipped: no video (" << SDL_GetError() << ")");
    g_skipped = true;
    return;
  }
  {
    video::Renderer renderer;
    std::string error;
    if (!renderer.init(nullptr, 1, &error)) {
      // No device is no GPU (skipped); anything after that is a failure.
      const bool no_device = error.starts_with("could not create a GPU device");
      if (no_device) {
        MESSAGE("skipped: " << error);
        g_skipped = true;
      } else {
        FAIL(error);
      }
    } else {
      MESSAGE("GPU API: " << std::string(renderer.driver()));
      for (u32 scale : {1u, 2u}) {
        CAPTURE(scale);
        renderer.set_scale(scale);
        auto color = std::make_shared<gx::EfbReadback>(false, true);
        auto depth = std::make_shared<gx::EfbReadback>(true, true);
        const auto frame = make_frame(color, depth);
        video::Image image;
        renderer.render(*frame, &image, false);

        REQUIRE(color->ready());
        REQUIRE(depth->ready());
        REQUIRE(color->pixels.size() == std::size_t{kWidth} * kHeight);
        REQUIRE(depth->pixels.size() == std::size_t{kWidth} * kHeight);
        REQUIRE(image.width == kWidth * scale);
        REQUIRE(image.height == kHeight * scale);
        for (const auto& [x, y] : kPoints) {
          CAPTURE(x);
          CAPTURE(y);
          const u32 want = expected_color(x, y);
          CHECK(color->pixels[y * kWidth + x] == want);
          // Depth goes through the rasteriser: allow for rounding.
          const long long z = depth->pixels[y * kWidth + x], want_z = expected_depth(x, y);
          CHECK(std::llabs(z - want_z) <= 2);
          // The XFB copy and the capture make alpha opaque.
          const u8* p = &image.rgba[(std::size_t{y} * scale * image.width + x * scale) * 4];
          u32 got;
          std::memcpy(&got, p, 4);
          CHECK(got == (want | 0xFF000000u));
        }
      }
    }
  }
  SDL_Quit();
}

TEST_CASE("the preferred GPU API is tried first, and the others after it") {
  if (!SDL_Init(SDL_INIT_VIDEO)) {
    MESSAGE("skipped: no video (" << SDL_GetError() << ")");
    g_skipped = true;
    return;
  }
  std::string default_driver;
  {
    video::Renderer renderer;
    std::string error;
    if (renderer.init(nullptr, 1, &error)) {
      default_driver = renderer.driver();
    } else if (error.starts_with("could not create a GPU device")) {
      MESSAGE("skipped: " << error);
      g_skipped = true;
    } else {
      FAIL(error);
    }
  }
  if (!default_driver.empty()) {
    // Whichever API is preferred, the game draws: one that can't be used here
    // gives way to the others.
    for (const video::Renderer::Backend& backend : video::Renderer::backends()) {
      CAPTURE(backend.name);
      video::Renderer renderer;
      std::string error;
      REQUIRE_MESSAGE(renderer.init(nullptr, 1, &error, backend.name), error);
      MESSAGE("preferring " << std::string(backend.name) << ": " << std::string(renderer.driver()));
      // The preferred API, or if it can't be used, the one used without a
      // preference (the first that works).
      const std::string driver = renderer.driver();
      CHECK((driver == backend.name || driver == default_driver));
    }
    // A name this build doesn't have is no preference.
    video::Renderer renderer;
    std::string error;
    REQUIRE_MESSAGE(renderer.init(nullptr, 1, &error, "opengl"), error);
    CHECK(std::string(renderer.driver()) == default_driver);
  }
  SDL_Quit();
}

TEST_CASE("Metal precompiled metallib matches MSL fallback pixel-for-pixel") {
  if (!video::Renderer::has_precompiled_metallib()) return;
  if (!SDL_Init(SDL_INIT_VIDEO)) {
    MESSAGE("skipped: no video (" << SDL_GetError() << ")");
    g_skipped = true;
    return;
  }
  {
    video::Renderer metallib_renderer;
    std::string error;
    {
      ScopedEnv use_metallib("OPENGP_METAL_MSL", "0");
      if (!metallib_renderer.init(nullptr, 1, &error, "metal")) {
        if (error.starts_with("could not create a GPU device")) {
          MESSAGE("skipped: " << error);
          g_skipped = true;
        } else {
          FAIL(error);
        }
      }
    }
    if (std::string_view(metallib_renderer.driver()) == "metal") {
      REQUIRE(metallib_renderer.shader_format() == SDL_GPU_SHADERFORMAT_METALLIB);

      video::Renderer msl_renderer;
      {
        ScopedEnv force_msl("OPENGP_METAL_MSL", "1");
        REQUIRE_MESSAGE(msl_renderer.init(nullptr, 1, &error, "metal"), error);
      }
      REQUIRE(std::string_view(msl_renderer.driver()) == "metal");
      REQUIRE(msl_renderer.shader_format() == SDL_GPU_SHADERFORMAT_MSL);

      for (u32 scale : {1u, 2u}) {
        CAPTURE(scale);
        metallib_renderer.set_scale(scale);
        msl_renderer.set_scale(scale);

        auto mlib_color = std::make_shared<gx::EfbReadback>(false, true);
        auto mlib_depth = std::make_shared<gx::EfbReadback>(true, true);
        const auto mlib_frame = make_frame(mlib_color, mlib_depth);
        video::Image mlib_image;
        metallib_renderer.render(*mlib_frame, &mlib_image, false);

        auto msl_color = std::make_shared<gx::EfbReadback>(false, true);
        auto msl_depth = std::make_shared<gx::EfbReadback>(true, true);
        const auto msl_frame = make_frame(msl_color, msl_depth);
        video::Image msl_image;
        msl_renderer.render(*msl_frame, &msl_image, false);

        REQUIRE(mlib_color->ready());
        REQUIRE(msl_color->ready());
        REQUIRE(mlib_depth->ready());
        REQUIRE(msl_depth->ready());
        CHECK(mlib_color->pixels == msl_color->pixels);
        CHECK(mlib_depth->pixels == msl_depth->pixels);
        CHECK(mlib_image.width == msl_image.width);
        CHECK(mlib_image.height == msl_image.height);
        CHECK(mlib_image.rgba == msl_image.rgba);
      }
    }
  }
  SDL_Quit();
}

int main(int argc, char** argv) {
  doctest::Context context(argc, argv);
  const int result = context.run();
  if (context.shouldExit()) return result;
  return result == 0 && g_skipped ? 77 : result;
}
