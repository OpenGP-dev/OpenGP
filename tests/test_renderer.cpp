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

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

#include "gx/frame.h"
#include "os/utf8.h"
#include "test_temp.h"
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
constexpr u32 kOpaqueDepth = kWrite | kDepthLess | kDepthWrite;
constexpr u32 kAlphaBlend = 1u | (4u << 1) | (5u << 4) | (4u << 7) | (5u << 10) | kWrite | kDepthLess;
constexpr u32 kAdditiveBlend = 1u | (4u << 1) | (1u << 4) | (4u << 7) | (1u << 10) | kWrite | kDepthLess;
constexpr u32 kEarlyZWrite = kWrite | kDepthLess | kDepthWrite | kEarlyZ;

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

// A frame using four distinct TEV pipeline keys (no clear command, so
// live_pipelines() equals the TEV pipeline count).
std::unique_ptr<gx::Frame> make_cache_frame() {
  auto f = std::make_unique<gx::Frame>();
  f->texels.resize(sizeof(kTexels));
  std::memcpy(f->texels.data(), kTexels, sizeof(kTexels));
  f->uploads.push_back({kTexture, 2, 2, 1, 0});
  f->uniforms.push_back(texture_stage());
  f->states = {draw_state(kOpaqueDepth), draw_state(kAlphaBlend), draw_state(kAdditiveBlend), draw_state(kEarlyZWrite)};

  quad(*f, 0, 0, 0, 320, 264, 0.5f);
  quad(*f, 1, 160, 132, 480, 396, 0.25f);
  quad(*f, 2, 320, 0, 640, 264, 0.25f);
  quad(*f, 3, 320, 264, 640, 528, kFrontZ);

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
}

bool init_headless(video::Renderer& renderer) {
  std::string error;
  if (renderer.init(nullptr, 1, &error)) return true;
  if (error.starts_with("could not create a GPU device")) {
    MESSAGE("skipped: " << error);
    g_skipped = true;
    return false;
  }
  FAIL(error);
  return false;
}

std::string read_file_text(const std::filesystem::path& path) {
  std::ifstream f(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

void write_file_text(const std::filesystem::path& path, const std::string& text) {
  std::ofstream f(path, std::ios::binary);
  f.write(text.data(), static_cast<std::streamsize>(text.size()));
}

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

TEST_CASE("pipeline cache: save, pre-warm and pixel-identical redraw") {
  if (!SDL_Init(SDL_INIT_VIDEO)) {
    MESSAGE("skipped: no video (" << SDL_GetError() << ")");
    g_skipped = true;
    return;
  }
  const std::filesystem::path cache_fs_path = opengp_test::temp_dir("pipeline_cache_roundtrip") / "nested" / "pipelines.cache";
  const std::string cache_path = os::utf8(cache_fs_path);
  const auto frame = make_cache_frame();
  video::Image cold_image;
  bool ok = false;
  {
    video::Renderer renderer;
    ok = init_headless(renderer);
    if (ok) {
      CHECK(renderer.live_pipelines() == 0);
      CHECK_FALSE(renderer.pipeline_cache_dirty());
      // Nothing created yet: save succeeds without creating a file.
      CHECK(renderer.save_pipeline_cache(cache_path));
      CHECK_FALSE(std::filesystem::exists(cache_fs_path));

      renderer.render(*frame, &cold_image, false);
      CHECK(renderer.live_pipelines() == 4);
      CHECK(renderer.pipeline_cache_dirty());
      REQUIRE(renderer.save_pipeline_cache(cache_path));
      CHECK_FALSE(renderer.pipeline_cache_dirty());
      REQUIRE(std::filesystem::exists(cache_fs_path));

      const std::string expected =
          "# OpenGP pipeline cache v1\n"
          "00078619\n"
          "00079659\n"
          "00278000\n"
          "00678000\n";
      CHECK(read_file_text(cache_fs_path) == expected);
    }
  }
  if (ok) {
    video::Renderer warmed;
    REQUIRE(init_headless(warmed));
    CHECK(warmed.live_pipelines() == 0);
    CHECK(warmed.load_pipeline_cache(cache_path) == 4);
    CHECK(warmed.live_pipelines() == 4);
    CHECK_FALSE(warmed.pipeline_cache_dirty());

    video::Image warm_image;
    warmed.render(*frame, &warm_image, false);
    CHECK(warmed.live_pipelines() == 4);
    CHECK_FALSE(warmed.pipeline_cache_dirty());
    REQUIRE(warm_image.width == cold_image.width);
    REQUIRE(warm_image.height == cold_image.height);
    CHECK(warm_image.rgba == cold_image.rgba);

    // A brand-new draw state marks the cache dirty and merges with warmed keys on save.
    auto extra = std::make_unique<gx::Frame>();
    extra->uniforms.push_back(texture_stage());
    extra->states = {draw_state(kWrite)};
    quad(*extra, 0, 0, 0, 64, 64, 0.5f);
    warmed.render(*extra, nullptr, false);
    CHECK(warmed.live_pipelines() == 5);
    CHECK(warmed.pipeline_cache_dirty());
    REQUIRE(warmed.save_pipeline_cache(cache_path));
    CHECK_FALSE(warmed.pipeline_cache_dirty());
    const std::string merged =
        "# OpenGP pipeline cache v1\n"
        "00018000\n"
        "00078619\n"
        "00079659\n"
        "00278000\n"
        "00678000\n";
    CHECK(read_file_text(cache_fs_path) == merged);
  }
  SDL_Quit();
}

TEST_CASE("pipeline cache: corrupt, unknown-version, invalid-mask, duplicate and missing files") {
  if (!SDL_Init(SDL_INIT_VIDEO)) {
    MESSAGE("skipped: no video (" << SDL_GetError() << ")");
    g_skipped = true;
    return;
  }
  const std::filesystem::path dir = opengp_test::temp_dir("pipeline_cache_malformed");
  {
    video::Renderer renderer;
    if (init_headless(renderer)) {
      // Missing file is normal on first run.
      CHECK(renderer.load_pipeline_cache(os::utf8(dir / "missing.cache")) == 0);
      CHECK(renderer.live_pipelines() == 0);
      CHECK_FALSE(renderer.pipeline_cache_dirty());

      // Empty file.
      const std::filesystem::path empty = dir / "empty.cache";
      write_file_text(empty, "");
      CHECK(renderer.load_pipeline_cache(os::utf8(empty)) == 0);
      CHECK(renderer.live_pipelines() == 0);

      // Unknown / future version header.
      const std::filesystem::path future = dir / "v2.cache";
      write_file_text(future, "# OpenGP pipeline cache v2\n00018000\n");
      CHECK(renderer.load_pipeline_cache(os::utf8(future)) == 0);
      CHECK(renderer.live_pipelines() == 0);

      // Truncated / garbage header.
      const std::filesystem::path corrupt = dir / "corrupt.cache";
      write_file_text(corrupt, std::string("# OpenGP pipe\0\xFF\x01\n00018000\n", 26));
      CHECK(renderer.load_pipeline_cache(os::utf8(corrupt)) == 0);
      CHECK(renderer.live_pipelines() == 0);

      // Valid v1 header mixed with invalid bitmasks, malformed lines, comments and duplicates.
      const std::filesystem::path mixed = dir / "mixed.cache";
      write_file_text(mixed,
                      "# OpenGP pipeline cache v1\r\n"
                      "\r\n"
                      "# comment line\n"
                      "  00018000  \r\n"
                      "18000\n"             // duplicate without leading zeros
                      "00018000\n"          // duplicate
                      "00800000\n"          // invalid: bit 23 set
                      "80000000\n"          // invalid: bit 31 set
                      "FFFFFFFF\n"          // invalid: upper bits set
                      "0x00278000\n"        // invalid: 0x prefix
                      "-1\n"                // invalid: sign
                      "+18000\n"            // invalid: sign
                      "ZZZZZZZZ\n"          // invalid: non-hex
                      "00278000 junk\n"     // invalid: trailing tokens
                      "000000001\n"         // invalid: >8 hex digits
                      "\t00079659\t\r\n"    // valid
                      "000b8000\n"          // valid lowercase hex (depth EQUAL)
                      "000B8000\n"          // duplicate in uppercase
                      "000F8000\n"          // valid uppercase hex (depth LEQUAL)
                      "00678000");          // valid without trailing newline
      CHECK(renderer.load_pipeline_cache(os::utf8(mixed)) == 5);
      CHECK(renderer.live_pipelines() == 5);
      CHECK_FALSE(renderer.pipeline_cache_dirty());

      // Loading the same file again deduplicates against already-warmed pipelines.
      CHECK(renderer.load_pipeline_cache(os::utf8(mixed)) == 0);
      CHECK(renderer.live_pipelines() == 5);
      CHECK_FALSE(renderer.pipeline_cache_dirty());
    }
  }
  SDL_Quit();
}

TEST_CASE("pipeline cache: no-op save when clean does not rewrite the file") {
  if (!SDL_Init(SDL_INIT_VIDEO)) {
    MESSAGE("skipped: no video (" << SDL_GetError() << ")");
    g_skipped = true;
    return;
  }
  const std::filesystem::path path = opengp_test::temp_dir("pipeline_cache_noop") / "pipelines.cache";
  const std::string original =
      "# OpenGP pipeline cache v1\n"
      "# keep-unchanged-marker\n"
      "00278000\n"
      "00678000\n";
  write_file_text(path, original);
  const auto backdated = std::filesystem::last_write_time(path) - std::chrono::seconds(60);
  std::filesystem::last_write_time(path, backdated);
  {
    video::Renderer renderer;
    if (init_headless(renderer)) {
      REQUIRE(renderer.load_pipeline_cache(os::utf8(path)) == 2);
      CHECK_FALSE(renderer.pipeline_cache_dirty());
      CHECK(renderer.save_pipeline_cache(os::utf8(path)));
      CHECK(std::filesystem::last_write_time(path) == backdated);
      CHECK(read_file_text(path) == original);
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
