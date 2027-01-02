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

#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <string>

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

TEST_CASE("picture adjustments transform the captured XFB") {
  if (!SDL_Init(SDL_INIT_VIDEO)) {
    MESSAGE("skipped: no video (" << SDL_GetError() << ")");
    g_skipped = true;
    return;
  }
  {
    video::Renderer renderer;
    std::string error;
    if (!renderer.init(nullptr, 1, &error)) {
      const bool no_device = error.starts_with("could not create a GPU device");
      if (no_device) {
        MESSAGE("skipped: " << error);
        g_skipped = true;
      } else {
        FAIL(error);
      }
    } else {
      // Clamping finite values and ignoring NaN / infinities.
      renderer.set_picture({10.0f, -5.0f, 99.0f});
      CHECK(renderer.picture() == video::Picture{1.5f, 0.5f, 2.0f});
      renderer.set_picture({std::numeric_limits<float>::quiet_NaN(), 1.0f, std::numeric_limits<float>::infinity()});
      CHECK(renderer.picture() == video::Picture{1.5f, 1.0f, 2.0f});
      renderer.set_picture({});
      CHECK(renderer.picture() == video::Picture{1.0f, 1.0f, 1.0f});

      // 2x2 test texture: pure black, muted warm (180, 120, 100), dark grey (64), light grey (192).
      constexpr u32 kPictureTexels[4] = {0xFF000000u, 0xFF6478B4u, 0xFF404040u, 0xFFC0C0C0u};
      auto make_picture_frame = [&](bool upload) {
        auto f = std::make_unique<gx::Frame>();
        if (upload) {
          f->texels.resize(sizeof(kPictureTexels));
          std::memcpy(f->texels.data(), kPictureTexels, sizeof(kPictureTexels));
          f->uploads.push_back({kTexture, 2, 2, 1, 0});
        }
        f->uniforms.push_back(texture_stage());
        f->states = {draw_state(kWrite)};
        quad(*f, 0, 0, 0, static_cast<float>(kWidth), static_cast<float>(kHeight), 0.5f);
        gx::CopyCmd copy{};
        copy.dest = kXfb;
        copy.src_width = copy.width = kWidth;
        copy.src_height = copy.height = kHeight;
        copy.format = gx::CopyFormat::XFB;
        copy.gamma = 1.0f;
        copy.filter[1] = 64;
        f->copies.push_back(copy);
        f->commands.push_back({gx::Command::Type::Copy, 0});
        f->xfb = kXfb;
        f->xfb_width = kWidth;
        f->xfb_height = kHeight;
        return f;
      };
      auto render_with = [&](video::Picture p, bool upload) {
        renderer.set_picture(p);
        const auto frame = make_picture_frame(upload);
        video::Image image;
        renderer.render(*frame, &image, false);
        REQUIRE(image.width == kWidth);
        REQUIRE(image.height == kHeight);
        return image;
      };
      auto pixel = [](const video::Image& image, u32 x, u32 y) {
        const u8* p = &image.rgba[(std::size_t{y} * image.width + x) * 4];
        return std::array<int, 4>{p[0], p[1], p[2], p[3]};
      };
      auto rgba_u32 = [](const video::Image& image, u32 x, u32 y) {
        const u8* p = &image.rgba[(std::size_t{y} * image.width + x) * 4];
        u32 v;
        std::memcpy(&v, p, 4);
        return v;
      };

      // Quadrant centres for the 2x2 texture stretched over the EFB.
      constexpr u32 kBlackX = 160, kBlackY = 132;
      constexpr u32 kMutedX = 480, kMutedY = 132;
      constexpr u32 kDarkX = 160, kDarkY = 396;
      constexpr u32 kLightX = 480, kLightY = 396;

      // 1. Default Picture{1, 1, 1}: bit-exact match with EFB colours.
      {
        const video::Image img = render_with({1.0f, 1.0f, 1.0f}, true);
        CHECK(rgba_u32(img, kBlackX, kBlackY) == kPictureTexels[0]);
        CHECK(rgba_u32(img, kMutedX, kMutedY) == kPictureTexels[1]);
        CHECK(rgba_u32(img, kDarkX, kDarkY) == kPictureTexels[2]);
        CHECK(rgba_u32(img, kLightX, kLightY) == kPictureTexels[3]);
      }

      // 2. Brightness 0.5: pixels darken cleanly while pure black stays (0, 0, 0).
      {
        const video::Image img = render_with({0.5f, 1.0f, 1.0f}, false);
        CHECK(pixel(img, kBlackX, kBlackY) == std::array<int, 4>{0, 0, 0, 255});
        const auto muted = pixel(img, kMutedX, kMutedY);
        CHECK(std::abs(muted[0] - 90) <= 1);
        CHECK(std::abs(muted[1] - 60) <= 1);
        CHECK(std::abs(muted[2] - 50) <= 1);
        CHECK(muted[3] == 255);
        const auto light = pixel(img, kLightX, kLightY);
        CHECK(std::abs(light[0] - 96) <= 1);
        CHECK(light[0] == light[1]);
        CHECK(light[1] == light[2]);
      }

      // 3. Contrast 1.5: light pixels brighten and dark pixels darken around 0.5.
      {
        const video::Image img = render_with({1.0f, 1.5f, 1.0f}, false);
        const auto dark = pixel(img, kDarkX, kDarkY);
        const auto light = pixel(img, kLightX, kLightY);
        CHECK(dark[0] < 64);
        CHECK(std::abs(dark[0] - 32) <= 1);
        CHECK(light[0] > 192);
        CHECK(std::abs(light[0] - 224) <= 1);
        CHECK(pixel(img, kBlackX, kBlackY) == std::array<int, 4>{0, 0, 0, 255});
      }

      // 4. Vibrance 0.0: coloured pixel becomes exact Rec.709 grayscale.
      {
        const video::Image img = render_with({1.0f, 1.0f, 0.0f}, false);
        const auto gray = pixel(img, kMutedX, kMutedY);
        CHECK(gray[0] == gray[1]);
        CHECK(gray[1] == gray[2]);
        const int want_luma = static_cast<int>(std::lround(0.2126 * 180.0 + 0.7152 * 120.0 + 0.0722 * 100.0));
        CHECK(std::abs(gray[0] - want_luma) <= 1);
        CHECK(gray[3] == 255);
      }

      // 5. Vibrance 1.5: muted colour gains saturation while grayscale stays grayscale.
      {
        const video::Image img = render_with({1.0f, 1.0f, 1.5f}, false);
        const auto boosted = pixel(img, kMutedX, kMutedY);
        CHECK(boosted[0] - boosted[2] > 180 - 100);
        CHECK(std::abs(boosted[0] - 197) <= 1);
        CHECK(std::abs(boosted[1] - 116) <= 1);
        CHECK(std::abs(boosted[2] - 89) <= 1);
        const auto dark = pixel(img, kDarkX, kDarkY);
        const auto light = pixel(img, kLightX, kLightY);
        CHECK(dark[0] == dark[1]);
        CHECK(dark[1] == dark[2]);
        CHECK(std::abs(dark[0] - 64) <= 1);
        CHECK(light[0] == light[1]);
        CHECK(light[1] == light[2]);
        CHECK(std::abs(light[0] - 192) <= 1);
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
