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
#include <vector>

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

namespace {

using gekko::s32;
using gekko::u64;

u32 pack_cc(u32 a, u32 b, u32 c, u32 d, u32 bias = 0, u32 op = 0, u32 clamp = 1, u32 scale = 0, u32 dest = 0) {
  return d | (c << 4) | (b << 8) | (a << 12) | (bias << 16) | (op << 18) | (clamp << 19) | (scale << 20) | (dest << 22);
}

u32 pack_ac(u32 a, u32 b, u32 c, u32 d, u32 rswap = 0, u32 tswap = 0, u32 bias = 0, u32 op = 0, u32 clamp = 1,
            u32 scale = 0, u32 dest = 0) {
  return rswap | (tswap << 2) | (d << 4) | (c << 7) | (b << 10) | (a << 13) | (bias << 16) | (op << 18) |
         (clamp << 19) | (scale << 20) | (dest << 22);
}

gx::PixelUniforms base_uniforms(u32 stages, u32 texgens) {
  gx::PixelUniforms u{};
  u.misc[0] = (texgens & 0xFu) | ((stages - 1u) << 10);
  // Identity swap table 0 (R,G,B,A) and swapped table 1 (B,G,R,A).
  u.orders[0][1] = 0u | (1u << 2);
  u.orders[1][1] = 2u | (3u << 2);
  u.orders[2][1] = 2u | (1u << 2);
  u.orders[3][1] = 0u | (3u << 2);
  static constexpr s32 kFractions[8] = {255, 223, 191, 159, 128, 96, 64, 32};
  for (u32 i = 0; i < 8; ++i)
    for (u32 c = 0; c < 4; ++c) u.konst[i][c] = kFractions[i];
  const s32 kregs[4][4] = {{210, 140, 70, 190}, {60, 180, 240, 110}, {250, 90, 160, 230}, {45, 115, 185, 80}};
  for (u32 k = 0; k < 4; ++k) {
    for (u32 c = 0; c < 3; ++c) u.konst[12 + k][c] = kregs[k][c];
    for (u32 c = 0; c < 4; ++c)
      for (u32 j = 0; j < 4; ++j) u.konst[16 + c * 4 + k][j] = kregs[k][c];
  }
  const s32 cregs[4][4] = {{35, 95, 155, 215}, {120, 60, 200, 175}, {-30, 180, 90, 140}, {240, 40, 110, 50}};
  std::memcpy(u.colors, cregs, sizeof(cregs));
  for (u32 i = 0; i < 8; ++i) {
    u.texsize[i][0] = u.texsize[i][1] = 8;
    u.tcscale[i][0] = u.tcscale[i][1] = 8;
  }
  return u;
}

void add_gradient_quad(gx::Frame& f, u32 state, float z = 0.35f, float x0 = -1.0f, float y0 = -1.0f, float x1 = 1.0f,
                       float y1 = 1.0f, u32 const_col0 = 0u) {
  const u32 first = static_cast<u32>(f.vertices.size());
  const float pos[4][2] = {{x0, y1}, {x1, y1}, {x0, y0}, {x1, y0}};
  const float uv0[4][3] = {{0.0f, 0.0f, 1.0f}, {1.0f, 0.0f, 1.0f}, {0.0f, 1.0f, 1.0f}, {1.0f, 1.0f, 1.0f}};
  const float uv1[4][3] = {{0.5f, 0.0f, 1.0f}, {1.5f, 0.5f, 1.25f}, {0.0f, 1.0f, 0.8f}, {1.0f, 1.5f, 1.0f}};
  const u32 col0[4] = {0xFF2040E0u, 0xC080F040u, 0x80F06020u, 0x40A0B0C0u};
  const u32 col1[4] = {0xFF102030u, 0xFF405060u, 0xFF708090u, 0xFFA0B0C0u};
  for (u32 i = 0; i < 4; ++i) {
    gx::Vertex v{};
    v.pos[0] = pos[i][0];
    v.pos[1] = pos[i][1];
    v.pos[2] = z + static_cast<float>(i) * 0.05f;
    v.pos[3] = 1.0f;
    v.color[0] = const_col0 ? const_col0 : col0[i];
    v.color[1] = col1[i];
    for (u32 k = 0; k < 3; ++k) {
      v.tex[0][k] = uv0[i][k];
      v.tex[1][k] = uv1[i][k];
      v.tex[2][k] = uv0[3 - i][k];
      v.tex[3][k] = uv1[3 - i][k];
    }
    f.vertices.push_back(v);
  }
  const u32 first_index = static_cast<u32>(f.indices.size());
  for (u32 i : {0u, 1u, 2u, 2u, 1u, 3u}) f.indices.push_back(first + i);
  f.draws.push_back({state, first_index, 6});
  f.commands.push_back({gx::Command::Type::Draw, static_cast<u32>(f.draws.size() - 1)});
}

void upload_checker_textures(video::Renderer& r) {
  gx::Frame f;
  constexpr u32 sz = 8;
  f.texels.resize(sz * sz * 4 * 3);
  for (u32 t = 0; t < 3; ++t) {
    u8* dst = f.texels.data() + t * sz * sz * 4;
    for (u32 y = 0; y < sz; ++y) {
      for (u32 x = 0; x < sz; ++x) {
        u8* p = dst + (y * sz + x) * 4;
        p[0] = static_cast<u8>((x * 31 + y * 17 + t * 53) & 255);
        p[1] = static_cast<u8>((x * 13 + y * 29 + t * 97) & 255);
        p[2] = static_cast<u8>(((x ^ y) * 37 + t * 71) & 255);
        p[3] = static_cast<u8>((x * 23 + y * 19 + t * 43) & 255);
      }
    }
    f.uploads.push_back({10u + t, sz, sz, 1, std::size_t{t} * sz * sz * 4});
  }
  r.render(f, nullptr, false);
}

u32 max_channel_delta(const std::vector<u32>& a, const std::vector<u32>& b) {
  REQUIRE(a.size() == b.size());
  u32 worst = 0;
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (a[i] == b[i]) continue;
    for (u32 shift = 0; shift < 32; shift += 8) {
      const int ca = static_cast<int>((a[i] >> shift) & 0xFFu);
      const int cb = static_cast<int>((b[i] >> shift) & 0xFFu);
      worst = std::max(worst, static_cast<u32>(std::abs(ca - cb)));
    }
  }
  return worst;
}

std::vector<u32> render_tev_case(video::Renderer& r, const gx::PixelUniforms& u, u32 pipeline_bits) {
  gx::Frame f;
  f.uniforms.push_back(u);
  gx::DrawState s{};
  s.pipeline.bits = pipeline_bits;
  for (u32 m = 0; m < 3; ++m) {
    s.textures[m].texture = 10u + m;
    s.textures[m].mode0 = (m & 1u) ? 0x90u : 0x00u;  // mix nearest & linear
  }
  s.scissor[2] = static_cast<s32>(kWidth);
  s.scissor[3] = static_cast<s32>(kHeight);
  f.states.push_back(s);
  f.clears.push_back({0, 0, kWidth, kHeight, true, true, true, 0xCC335577u, 0.9f});
  f.commands.push_back({gx::Command::Type::Clear, 0});
  add_gradient_quad(f, 0, 0.35f);
  auto rb = std::make_shared<gx::EfbReadback>(false, true);
  f.readbacks.push_back(rb);
  f.commands.push_back({gx::Command::Type::Readback, 0});
  r.render(f, nullptr, false);
  REQUIRE(rb->ready());
  return rb->pixels;
}

void add_fog(gx::PixelUniforms& u, u32 fn, bool ortho, bool range) {
  u.misc[2] = (fn << 21) | (u32{ortho} << 20);
  u.misc[3] = u32{range} << 10;
  u.fog_color[0] = 175;
  u.fog_color[1] = 205;
  u.fog_color[2] = 235;
  u.fog_f[0] = ortho ? 1.5f : 0.6f;
  u.fog_f[1] = 0.15f;
  u.fog_f[2] = 0.0f;
  u.fog_f[3] = static_cast<float>(kWidth);
  u.fog_i[1] = 0x1000000;
  u.fog_i[3] = 0;
  for (int i = 0; i < 10; ++i) u.fog_range[i / 4][i % 4] = 1.0f + static_cast<float>(i) * 0.12f;
}

}  // namespace

TEST_CASE("specialized TEV fast paths are bit-exact against the general ubershader") {
  if (!SDL_Init(SDL_INIT_VIDEO)) {
    g_skipped = true;
    return;
  }
  {
    video::Renderer fast, ref;
    std::string error;
    if (!fast.init(nullptr, 1, &error)) {
      if (error.starts_with("could not create a GPU device")) {
        g_skipped = true;
      } else {
        FAIL(error);
      }
    } else {
      REQUIRE_MESSAGE(ref.init(nullptr, 1, &error), error);
      ref.set_force_ubershader(true);
      upload_checker_textures(fast);
      upload_checker_textures(ref);

      constexpr u32 kBlend = 1u | (4u << 1) | (5u << 4) | (4u << 7) | (5u << 10);
      constexpr u32 kOpaquePipe = kWrite | kDepthLess | kDepthWrite | kEarlyZ;
      constexpr u32 kBlendPipe = kWrite | kBlend;

      auto check_case = [&](const char* name, const gx::PixelUniforms& u, u32 pipe) {
        CAPTURE(name);
        const auto got = render_tev_case(fast, u, pipe);
        const auto want = render_tev_case(ref, u, pipe);
        CHECK(max_channel_delta(got, want) == 0);
      };

      // 1-stage Mod1: both operand orders, all 6 alpha modes, alpha test, fog, dst_alpha.
      for (u32 swap_bc = 0; swap_bc < 2; ++swap_bc) {
        for (u32 am = 0; am < 6; ++am) {
          auto u = base_uniforms(1, 1);
          u.orders[0][0] = 0u | (0u << 3) | (1u << 6) | (0u << 7);
          u.stages[0][0] = swap_bc ? pack_cc(15, 8, 10, 15) : pack_cc(15, 10, 8, 15);
          if (am == 0) u.stages[0][1] = pack_ac(7, 7, 7, 1);       // C0.a
          else if (am == 1) u.stages[0][1] = pack_ac(7, 7, 7, 5);  // ras.a
          else if (am == 2) u.stages[0][1] = pack_ac(7, 7, 7, 4);  // tex.a
          else if (am == 3) u.stages[0][1] = pack_ac(7, 1, 4, 7);  // C0.a * tex.a
          else if (am == 4) u.stages[0][1] = pack_ac(7, 5, 4, 7);  // ras.a * tex.a
          else u.stages[0][1] = pack_ac(7, 4, 5, 7);               // tex.a * ras.a
          check_case("Mod1 opaque", u, kOpaquePipe);
          if (am == 3) {
            u.misc[1] = (4u << 16) | (7u << 19) | (0u << 22);  // > ref0 AND ALWAYS
            u.alpha_ref[0] = 80;
            check_case("Mod1 alpha-test + blend", u, kBlendPipe);
            add_fog(u, 4, false, true);
            u.misc2[0] = 0x155;  // dst_alpha
            check_case("Mod1 alpha-test + exp fog + range + dst_alpha", u, kBlendPipe);
          }
        }
      }

      // 1-stage Fast1: PASSCLR (0 texgens), lerp with konst, unclamped negative C2.
      {
        auto u = base_uniforms(1, 0);
        u.orders[0][0] = 0u;  // ras0, tex disabled
        u.stages[0][0] = pack_cc(15, 15, 15, 10);
        u.stages[0][1] = pack_ac(7, 7, 7, 5);
        check_case("Fast1 passclr 0 texgens", u, kOpaquePipe);
      }
      {
        auto u = base_uniforms(1, 1);
        u.orders[0][0] = (1u << 6) | (0u << 7);
        u.orders[0][1] |= (12u << 4) | (16u << 9);
        u.stages[0][0] = pack_cc(10, 8, 14, 4, 0, 0, 0);  // unclamped with negative C1.r
        u.stages[0][1] = pack_ac(5, 4, 6, 7);
        add_fog(u, 5, true, false);
        check_case("Fast1 lerp + unclamped + ortho exp2 fog", u, kOpaquePipe);
      }

      // 2-stage Mod2 (MKGP2 #6 / #9 patterns, swapped tc, alpha test + fog).
      for (u32 a1 = 0; a1 < 3; ++a1) {
        auto u = base_uniforms(2, 2);
        u.orders[0][0] = (0u | (1u << 3) | (1u << 6) | (0u << 7)) | ((1u | (0u << 3) | (1u << 6) | (7u << 7)) << 12);
        u.stages[0][0] = pack_cc(15, 10, 8, 15);
        u.stages[0][1] = pack_ac(7, 1, 4, 7);
        u.stages[1][0] = pack_cc(15, 0, 8, 15);
        if (a1 == 0) u.stages[1][1] = pack_ac(7, 7, 7, 0);
        else if (a1 == 1) u.stages[1][1] = pack_ac(7, 0, 4, 7);
        else u.stages[1][1] = pack_ac(7, 4, 0, 7);
        check_case("Mod2 opaque", u, kOpaquePipe);
        u.misc[1] = (6u << 16) | (3u << 19) | (0u << 22);
        u.alpha_ref[0] = 20;
        u.alpha_ref[1] = 220;
        add_fog(u, 2, false, false);
        check_case("Mod2 alpha-test + linear fog + blend", u, kBlendPipe);
      }

      // 3-stage Lit3: all 3 modes (MKGP2 #4 env add, #5 specular, #11 lightmap) with and without fog.
      {
        // Mode 0 (MKGP2 #4)
        auto u = base_uniforms(3, 2);
        u.orders[0][0] = (0u | (1u << 3) | (1u << 6) | (7u << 7)) | ((0u | (0u << 3) | (0u << 6) | (0u << 7)) << 12);
        u.orders[1][0] = (1u | (0u << 3) | (1u << 6) | (0u << 7));
        u.orders[0][1] |= (4u << 4);
        u.stages[0][0] = pack_cc(2, 8, 14, 15);
        u.stages[0][1] = pack_ac(7, 7, 7, 7, 0, 0, 0, 0, 0);
        u.stages[1][0] = pack_cc(15, 15, 15, 0, 0, 0, 0);
        u.stages[1][1] = pack_ac(1, 7, 5, 7);
        u.stages[2][0] = pack_cc(15, 0, 10, 8);
        u.stages[2][1] = pack_ac(0, 4, 4, 7);
        check_case("Lit3 mode 0 (env add)", u, kOpaquePipe);
        add_fog(u, 6, false, false);
        check_case("Lit3 mode 0 + backward exp fog", u, kOpaquePipe);
      }
      {
        // Mode 1 (MKGP2 #5 specular with v_color1)
        auto u = base_uniforms(3, 1);
        u.orders[0][0] = (0u | (0u << 3) | (1u << 6) | (7u << 7)) | ((0u | (0u << 3) | (0u << 6) | (0u << 7)) << 12);
        u.orders[1][0] = (0u | (0u << 3) | (0u << 6) | (1u << 7));
        u.orders[0][1] |= (5u << 4);
        u.stages[0][0] = pack_cc(4, 8, 14, 15);
        u.stages[0][1] = pack_ac(7, 7, 7, 7, 0, 0, 0, 0, 0);
        u.stages[1][0] = pack_cc(15, 0, 10, 15);
        u.stages[1][1] = pack_ac(1, 7, 5, 7);
        u.stages[2][0] = pack_cc(15, 2, 10, 0);
        u.stages[2][1] = pack_ac(7, 7, 7, 0);
        check_case("Lit3 mode 1 (specular)", u, kOpaquePipe);
        add_fog(u, 7, false, true);
        check_case("Lit3 mode 1 + backward exp2 fog", u, kOpaquePipe);
      }
      {
        // Mode 2 (MKGP2 #11 lightmap)
        auto u = base_uniforms(3, 2);
        u.orders[0][0] = (0u | (1u << 3) | (1u << 6) | (7u << 7)) | ((0u | (0u << 3) | (0u << 6) | (0u << 7)) << 12);
        u.orders[1][0] = (1u | (0u << 3) | (1u << 6) | (0u << 7));
        u.orders[0][1] |= (3u << 4);
        u.stages[0][0] = pack_cc(2, 8, 14, 15);
        u.stages[0][1] = pack_ac(7, 7, 7, 7, 0, 0, 0, 0, 0);
        u.stages[1][0] = pack_cc(15, 0, 10, 15);
        u.stages[1][1] = pack_ac(7, 7, 7, 0, 0, 0, 0, 0, 0);
        u.stages[2][0] = pack_cc(15, 0, 8, 15);
        u.stages[2][1] = pack_ac(1, 7, 5, 7);
        check_case("Lit3 mode 2 (lightmap)", u, kOpaquePipe);
      }

      // General Fast3 + alpha test + blending + non-identity fallback + 3-texgen fallback.
      {
        auto u = base_uniforms(3, 2);
        u.orders[0][0] = (0u | (0u << 3) | (1u << 6) | (0u << 7)) | ((1u | (1u << 3) | (1u << 6) | (1u << 7)) << 12);
        u.orders[1][0] = (0u | (0u << 3) | (1u << 6) | (0u << 7));
        u.orders[0][1] |= (4u << 14) | (5u << 19);
        u.stages[0][0] = pack_cc(15, 8, 10, 15);
        u.stages[0][1] = pack_ac(7, 4, 5, 7);
        u.stages[1][0] = pack_cc(0, 8, 14, 15, 0, 0, 0);  // unclamped intermediate
        u.stages[1][1] = pack_ac(0, 4, 6, 7);
        u.stages[2][0] = pack_cc(15, 2, 9, 0);
        u.stages[2][1] = pack_ac(7, 7, 7, 0);
        u.misc[1] = (6u << 16) | (7u << 19) | (0u << 22);
        u.alpha_ref[0] = 60;
        check_case("Fast3 general + alpha-test + blend", u, kBlendPipe);
        // zcomploc (early-Z + alpha test) -> falls back to tev_frag_early with compact vertex buffer.
        check_case("Fallback zcomploc early-Z + alpha-test (compact VB)", u, kOpaquePipe);
      }
      {
        // Fallback: 3 texgens (full 120-byte vertex buffer) + non-identity swap + subtract op + compare.
        auto u = base_uniforms(2, 3);
        u.orders[0][0] = (0u | (0u << 3) | (1u << 6) | (0u << 7)) | ((2u | (2u << 3) | (1u << 6) | (0u << 7)) << 12);
        u.stages[0][0] = pack_cc(15, 8, 10, 15, 1, 1, 1, 1, 1);  // bias=1, op=sub, scale=2x, dest=C0
        u.stages[0][1] = pack_ac(7, 4, 5, 7, 1, 1);              // swap table 1
        u.stages[1][0] = pack_cc(2, 8, 10, 15, 3, 0, 1, 0, 0);   // compare mode
        u.stages[1][1] = pack_ac(7, 7, 7, 0);
        check_case("Fallback 3 texgens + swap + op/scale + compare", u, kOpaquePipe);
      }

      // Edge case: alpha == 1 passes alpha test (== 1) then becomes 0 in output/blending across fast paths.
      {
        auto render_alpha1 = [&](video::Renderer& r, const gx::PixelUniforms& u) {
          gx::Frame f;
          f.uniforms.push_back(u);
          gx::DrawState s{};
          s.pipeline.bits = kWrite;
          for (u32 m = 0; m < 3; ++m) s.textures[m].texture = 10u + m;
          s.scissor[2] = static_cast<s32>(kWidth);
          s.scissor[3] = static_cast<s32>(kHeight);
          f.states.push_back(s);
          f.clears.push_back({0, 0, kWidth, kHeight, true, true, true, 0xCC112233u, 0.9f});
          f.commands.push_back({gx::Command::Type::Clear, 0});
          add_gradient_quad(f, 0, 0.35f, -1.0f, -1.0f, 1.0f, 1.0f, 0x01806040u);
          auto rb = std::make_shared<gx::EfbReadback>(false, true);
          f.readbacks.push_back(rb);
          f.commands.push_back({gx::Command::Type::Readback, 0});
          r.render(f, nullptr, false);
          REQUIRE(rb->ready());
          return rb->pixels;
        };
        // Mod1 with alpha == 1 and alpha test (a == 1 AND ALWAYS)
        auto u1 = base_uniforms(1, 1);
        u1.orders[0][0] = (1u << 6) | (0u << 7);
        u1.stages[0][0] = pack_cc(15, 10, 8, 15);
        u1.stages[0][1] = pack_ac(7, 7, 7, 5);  // ras.a == 1
        u1.misc[1] = (2u << 16) | (7u << 19) | (0u << 22);  // == ref0 AND ALWAYS
        u1.alpha_ref[0] = 1;
        auto g1 = render_alpha1(fast, u1);
        auto w1 = render_alpha1(ref, u1);
        CHECK(max_channel_delta(g1, w1) == 0);
        CHECK((g1[200 * kWidth + 300] >> 24) == 0u);  // passed AT == 1, then zeroed to 0
        // Mod2 with alpha == 1 and alpha test (a == 1)
        auto u2 = base_uniforms(2, 2);
        u2.orders[0][0] = (0u | (0u << 3) | (1u << 6) | (0u << 7)) | ((1u | (1u << 3) | (1u << 6) | (7u << 7)) << 12);
        u2.stages[0][0] = pack_cc(15, 10, 8, 15);
        u2.stages[0][1] = pack_ac(7, 7, 7, 5);
        u2.stages[1][0] = pack_cc(15, 0, 8, 15);
        u2.stages[1][1] = pack_ac(7, 7, 7, 0);
        u2.misc[1] = (2u << 16) | (7u << 19) | (0u << 22);
        u2.alpha_ref[0] = 1;
        auto g2 = render_alpha1(fast, u2);
        auto w2 = render_alpha1(ref, u2);
        CHECK(max_channel_delta(g2, w2) == 0);
        CHECK((g2[200 * kWidth + 300] >> 24) == 0u);
        // Fast1 with alpha == 1 + dst_alpha == 0x100 (override alpha to 0!)
        auto u3 = base_uniforms(1, 0);
        u3.orders[0][0] = 0u;
        u3.stages[0][0] = pack_cc(15, 15, 15, 10);
        u3.stages[0][1] = pack_ac(7, 7, 7, 5);
        u3.misc2[0] = 0x100u;  // dst_alpha enabled with value 0
        check_case("Fast1 dst_alpha == 0x100 (override to 0)", u3, kOpaquePipe);
        u1.misc[1] = 0;
        u1.misc2[0] = 0x100u;
        check_case("Mod1 dst_alpha == 0x100 (override to 0)", u1, kOpaquePipe);
        u2.misc[1] = 0;
        u2.misc2[0] = 0x100u;
        check_case("Mod2 dst_alpha == 0x100 (override to 0)", u2, kOpaquePipe);
      }

      // Edge cases: non-contiguous texgen indices (tc >= num_texgens), indirect with compact VB,
      // out-of-range alpha_ref, and ALL 8 alpha compare ops x 4 logic ops.
      {
        // num_texgens == 2, stage references tc = 5 (clamps to uv[0] in both tev.frag and fast paths)
        auto u = base_uniforms(1, 2);
        u.orders[0][0] = (0u | (5u << 3) | (1u << 6) | (0u << 7));
        u.stages[0][0] = pack_cc(15, 10, 8, 15);
        u.stages[0][1] = pack_ac(7, 4, 5, 7);
        check_case("Mod1 non-contiguous tc=5 with num_texgens=2", u, kOpaquePipe);
        // Out-of-range alpha_ref (-5, 300) must fall through Mod1 -> Fast1 cleanly
        u.misc[1] = (4u << 16) | (1u << 19) | (0u << 22);
        u.alpha_ref[0] = -5;
        u.alpha_ref[1] = 300;
        check_case("Out-of-range alpha_ref fallback", u, kBlendPipe);
        // Indirect texturing with num_texgens == 2 (compact VB -> tev_vert_compact_full + tev.frag)
        auto ui = base_uniforms(1, 2);
        ui.orders[0][0] = (0u | (1u << 3) | (1u << 6) | (0u << 7));
        ui.stages[0][0] = pack_cc(15, 10, 8, 15);
        ui.stages[0][1] = pack_ac(7, 4, 5, 7);
        ui.stages[0][2] = 0u | (1u << 9);  // bt=0, mtx=1
        ui.stages[0][3] = 3u | (1u << 8);  // itc=3 (>= num_texgens -> clamps to 0), imap=1
        ui.indmtx[0][0] = 64;
        ui.indmtx[1][1] = 64;
        ui.indmtx[0][3] = 4;
        check_case("Indirect texturing with compact VB + itc >= num_texgens", ui, kOpaquePipe);
        // Always-fail (NEVER && NEVER) and always-pass (ALWAYS && ALWAYS) + XOR/XNOR alpha tests
        for (u32 c0 : {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u}) {
          auto ua = base_uniforms(1, 1);
          ua.orders[0][0] = (1u << 6) | (0u << 7);
          ua.stages[0][0] = pack_cc(15, 10, 8, 15);
          ua.stages[0][1] = pack_ac(7, 7, 7, 5);
          ua.misc[1] = (c0 << 16) | (((7u - c0) & 7u) << 19) | ((c0 & 3u) << 22);
          ua.alpha_ref[0] = 128;
          ua.alpha_ref[1] = 192;
          check_case("Alpha compare op matrix", ua, kBlendPipe);
        }
      }

      // Edge case: widescreen (efb_width = 854) + range-adjusted fog + mixed shader families
      // (Mod1, Mod2, Lit3, Fast1, Fast3, Full, Clear) in ONE render pass!
      {
        auto build_mixed_frame = [&](bool widescreen, bool force_3_texgens) {
          gx::Frame f;
          f.efb_width = widescreen ? 854u : kWidth;
          f.clears.push_back({0, 0, f.efb_width, kHeight, true, true, true, 0xFF102030u, 0.95f});
          f.commands.push_back({gx::Command::Type::Clear, 0});

          std::vector<gx::PixelUniforms> us;
          // 0: Mod1 + fog + range
          {
            auto u = base_uniforms(1, 1);
            u.orders[0][0] = (1u << 6) | (0u << 7);
            u.stages[0][0] = pack_cc(15, 10, 8, 15);
            u.stages[0][1] = pack_ac(7, 5, 4, 7);
            add_fog(u, 4, false, true);
            us.push_back(u);
          }
          // 1: Mod1 opaque (no fog, 1 uniform buffer)
          {
            auto u = base_uniforms(1, 1);
            u.orders[0][0] = (1u << 6) | (0u << 7);
            u.stages[0][0] = pack_cc(15, 8, 10, 15);
            u.stages[0][1] = pack_ac(7, 7, 7, 4);
            us.push_back(u);
          }
          // 2: Mod2 + fog + range (2 samplers, 2 uniform buffers)
          {
            auto u = base_uniforms(2, 2);
            u.orders[0][0] = (0u | (1u << 3) | (1u << 6) | (0u << 7)) | ((1u | (0u << 3) | (1u << 6) | (7u << 7)) << 12);
            u.stages[0][0] = pack_cc(15, 10, 8, 15);
            u.stages[0][1] = pack_ac(7, 1, 4, 7);
            u.stages[1][0] = pack_cc(15, 0, 8, 15);
            u.stages[1][1] = pack_ac(7, 0, 4, 7);
            add_fog(u, 5, false, true);
            us.push_back(u);
          }
          // 3: Lit3 + fog + range (2 samplers, 2 uniform buffers)
          {
            auto u = base_uniforms(3, 2);
            u.orders[0][0] = (0u | (1u << 3) | (1u << 6) | (7u << 7)) | ((0u | (0u << 3) | (0u << 6) | (0u << 7)) << 12);
            u.orders[1][0] = (1u | (0u << 3) | (1u << 6) | (0u << 7));
            u.orders[0][1] |= (4u << 4);
            u.stages[0][0] = pack_cc(2, 8, 14, 15);
            u.stages[0][1] = pack_ac(7, 7, 7, 7, 0, 0, 0, 0, 0);
            u.stages[1][0] = pack_cc(15, 15, 15, 0, 0, 0, 0);
            u.stages[1][1] = pack_ac(1, 7, 5, 7);
            u.stages[2][0] = pack_cc(15, 0, 10, 8);
            u.stages[2][1] = pack_ac(0, 4, 4, 7);
            add_fog(u, 6, false, true);
            us.push_back(u);
          }
          // 4: Full ubershader (8 samplers, 2 uniform buffers, optional 3 texgens forcing full VB)
          {
            auto u = base_uniforms(2, force_3_texgens ? 3u : 2u);
            u.orders[0][0] = (0u | (0u << 3) | (1u << 6) | (0u << 7)) |
                             (((force_3_texgens ? 2u : 1u) | ((force_3_texgens ? 2u : 1u) << 3) | (1u << 6) | (0u << 7)) << 12);
            u.stages[0][0] = pack_cc(15, 8, 10, 15, 1, 1, 1, 0, 1);  // dest=C0 -> Full
            u.stages[0][1] = pack_ac(7, 4, 5, 7, 1, 1);              // swap table 1 -> Full
            u.stages[1][0] = pack_cc(2, 8, 10, 15);
            u.stages[1][1] = pack_ac(7, 7, 7, 0);
            add_fog(u, 7, false, true);
            us.push_back(u);
          }
          // 5: Fast3 + fog + range after Full (switches 8 -> 2 samplers & back!)
          {
            auto u = base_uniforms(3, 2);
            u.orders[0][0] = (0u | (0u << 3) | (1u << 6) | (0u << 7)) | ((1u | (1u << 3) | (1u << 6) | (1u << 7)) << 12);
            u.orders[1][0] = (0u | (0u << 3) | (1u << 6) | (0u << 7));
            u.stages[0][0] = pack_cc(15, 8, 10, 15);
            u.stages[0][1] = pack_ac(7, 4, 5, 7);
            u.stages[1][0] = pack_cc(0, 8, 14, 15, 0, 0, 0);
            u.stages[1][1] = pack_ac(0, 4, 6, 7);
            u.stages[2][0] = pack_cc(15, 2, 9, 0);
            u.stages[2][1] = pack_ac(7, 7, 7, 0);
            add_fog(u, 2, true, true);
            us.push_back(u);
          }
          f.uniforms = us;
          const u32 tile_w = f.efb_width / 3u;
          const u32 tile_h = kHeight / 2u;
          for (u32 i = 0; i < us.size(); ++i) {
            gx::DrawState s{};
            s.pipeline.bits = (i & 1u) ? kBlendPipe : kOpaquePipe;
            s.uniforms = i;
            for (u32 m = 0; m < 3; ++m) {
              s.textures[m].texture = 10u + ((m + i) % 3u);
              s.textures[m].mode0 = (m & 1u) ? 0x90u : 0x00u;
            }
            const u32 col = i % 3u, row = i / 3u;
            s.scissor[0] = static_cast<s32>(col * tile_w);
            s.scissor[1] = static_cast<s32>(row * tile_h);
            s.scissor[2] = static_cast<s32>(tile_w);
            s.scissor[3] = static_cast<s32>(tile_h);
            f.states.push_back(s);
            const float x0 = -1.0f + 2.0f * static_cast<float>(col) / 3.0f;
            const float x1 = -1.0f + 2.0f * static_cast<float>(col + 1u) / 3.0f;
            const float y1 = 1.0f - static_cast<float>(row);
            const float y0 = y1 - 1.0f;
            add_gradient_quad(f, i, 0.25f + 0.05f * static_cast<float>(i), x0, y0, x1, y1);
          }
          auto rb = std::make_shared<gx::EfbReadback>(false, true);
          f.readbacks.push_back(rb);
          f.commands.push_back({gx::Command::Type::Readback, 0});
          return std::pair{std::move(f), rb};
        };

        for (bool wide : {false, true}) {
          for (bool three_tc : {false, true}) {
            auto [ff, rbf] = build_mixed_frame(wide, three_tc);
            auto [fr, rbr] = build_mixed_frame(wide, three_tc);
            fast.render(ff, nullptr, false);
            ref.render(fr, nullptr, false);
            REQUIRE(rbf->ready());
            REQUIRE(rbr->ready());
            CAPTURE(wide);
            CAPTURE(three_tc);
            CHECK(max_channel_delta(rbf->pixels, rbr->pixels) == 0);
          }
        }
        // Reset back to 640 EFB width before the fuzzer.
        gx::Frame reset_f;
        reset_f.efb_width = kWidth;
        fast.render(reset_f, nullptr, false);
        ref.render(reset_f, nullptr, false);
      }

      // Randomized TEV fuzzer: 240 deterministic random 1/2/3/4-stage states rendered as 30 tiled
      // 4x2 multi-draw frames (8 states per render pass), exercising shader/sampler/uniform transitions,
      // swap tables, compare modes, dest regs, indirect texturing, logic ops, all alpha-test & fog modes.
      u64 rng = 0x9E3779B97F4A7C15ull;
      auto next_u32 = [&]() -> u32 {
        rng ^= rng >> 12;
        rng ^= rng << 25;
        rng ^= rng >> 27;
        return static_cast<u32>((rng * 0x2545F4914F6CDD1Dull) >> 32);
      };
      constexpr u32 kFuzzFrames = 30;
      constexpr u32 kTilesPerFrame = 8;  // 4x2 grid => 240 randomized TEV states total
      for (u32 frame_idx = 0; frame_idx < kFuzzFrames; ++frame_idx) {
        gx::Frame ff;
        ff.efb_width = (frame_idx % 5u == 4u) ? 854u : kWidth;
        ff.clears.push_back({0, 0, ff.efb_width, kHeight, true, true, true, 0xCC335577u, 0.9f});
        ff.commands.push_back({gx::Command::Type::Clear, 0});
        // Every 4th frame keeps all 8 tiles <= 2 texgens (compact VB); others allow 3..4 texgens too.
        const bool compact_frame = (frame_idx % 4u) != 3u;
        const u32 tile_w = ff.efb_width / 4u;
        const u32 tile_h = kHeight / 2u;

        for (u32 tile = 0; tile < kTilesPerFrame; ++tile) {
          const u32 stages = (next_u32() % 10u == 0) ? 4u : (1u + (next_u32() % 3u));
          const u32 texgens = compact_frame ? (next_u32() % 3u) : (next_u32() % 5u);
          auto u = base_uniforms(stages, texgens);
          // Randomize initial TEV registers (including negative signed 11-bit values).
          for (u32 r = 0; r < 4; ++r)
            for (u32 c = 0; c < 4; ++c) u.colors[r][c] = static_cast<s32>(next_u32() % 512u) - 128;

          for (u32 s = 0; s < stages; ++s) {
            const u32 map = next_u32() % (texgens >= 3 ? 3u : 2u);
            const u32 tc = (next_u32() % 6u == 0) ? (2u + (next_u32() % 6u)) : (next_u32() % 3u);
            const u32 ten = next_u32() & 1u;
            const u32 ras = (next_u32() % 4u == 0) ? 7u : (next_u32() & 1u);
            const u32 ord = map | (tc << 3) | (ten << 6) | (ras << 7);
            u.orders[s >> 1][0] |= (s & 1u) ? (ord << 12) : ord;
            const u32 kc = next_u32() % 32u;
            const u32 ka = next_u32() % 32u;
            if ((s & 1u) == 0) u.orders[s >> 1][1] |= (kc << 4) | (ka << 9);
            else u.orders[s >> 1][1] |= (kc << 14) | (ka << 19);

            const u32 bias = (next_u32() % 10u == 0) ? (next_u32() % 4u) : 0u;  // includes bias==3 compare!
            const u32 op = (next_u32() % 10u == 0) ? 1u : 0u;
            const u32 sc = (next_u32() % 10u == 0) ? (next_u32() % 4u) : 0u;
            const u32 dest_c = (next_u32() % 12u == 0) ? (next_u32() & 3u) : 0u;
            const u32 dest_a = (next_u32() % 12u == 0) ? (next_u32() & 3u) : 0u;
            const u32 rswap = (next_u32() % 14u == 0) ? 1u : 0u;
            const u32 tswap = (next_u32() % 14u == 0) ? 1u : 0u;
            const u32 cl = next_u32() & 1u;
            u.stages[s][0] =
                pack_cc(next_u32() & 15u, next_u32() & 15u, next_u32() & 15u, next_u32() & 15u, bias, op, cl, sc, dest_c);
            u.stages[s][1] = pack_ac(next_u32() & 7u, next_u32() & 7u, next_u32() & 7u, next_u32() & 7u, rswap, tswap,
                                     bias, op, next_u32() & 1u, sc, dest_a);
            if (next_u32() % 24u == 0 && texgens > 0) {
              u.stages[s][2] = (1u << 9);  // indirect stage 0 with matrix 1
              u.stages[0][3] = (next_u32() % 4u) | ((next_u32() % 2u) << 8);
              u.indmtx[0][0] = 64;
              u.indmtx[1][1] = 64;
              u.indmtx[0][3] = 4;
            }
          }
          if ((next_u32() % 3u) == 0) {
            u.misc[1] = ((next_u32() & 7u) << 16) | ((next_u32() & 7u) << 19) | ((next_u32() & 3u) << 22);
            u.alpha_ref[0] = static_cast<s32>(next_u32() & 255u);
            u.alpha_ref[1] = static_cast<s32>(next_u32() & 255u);
          }
          if ((next_u32() % 3u) == 0) {
            const u32 fns[5] = {2, 4, 5, 6, 7};
            add_fog(u, fns[next_u32() % 5u], (next_u32() & 1u) != 0, (next_u32() & 1u) != 0);
          }
          if ((next_u32() % 4u) == 0) u.misc2[0] = 0x100u | (next_u32() & 255u);
          if ((next_u32() % 16u) == 0) {
            static constexpr u32 kLogicModes[4] = {0u, 10u, 12u, 15u};
            u.misc2[3] = 0x10u | kLogicModes[next_u32() & 3u];
          }
          ff.uniforms.push_back(u);

          gx::DrawState s{};
          s.pipeline.bits = (next_u32() & 1u) ? kBlendPipe : kOpaquePipe;
          s.uniforms = tile;
          for (u32 m = 0; m < 3; ++m) {
            s.textures[m].texture = 10u + ((m + tile) % 3u);
            s.textures[m].mode0 = ((m + frame_idx) & 1u) ? 0x90u : 0x00u;
          }
          const u32 col = tile % 4u, row = tile / 4u;
          s.scissor[0] = static_cast<s32>(col * tile_w);
          s.scissor[1] = static_cast<s32>(row * tile_h);
          s.scissor[2] = static_cast<s32>(tile_w);
          s.scissor[3] = static_cast<s32>(tile_h);
          ff.states.push_back(s);
          const float x0 = -1.0f + 0.5f * static_cast<float>(col);
          const float x1 = x0 + 0.5f;
          const float y1 = 1.0f - static_cast<float>(row);
          const float y0 = y1 - 1.0f;
          add_gradient_quad(ff, tile, 0.2f + 0.05f * static_cast<float>(tile), x0, y0, x1, y1);
        }

        gx::Frame fr = ff;
        auto rbf = std::make_shared<gx::EfbReadback>(false, true);
        auto rbr = std::make_shared<gx::EfbReadback>(false, true);
        ff.readbacks.push_back(rbf);
        ff.commands.push_back({gx::Command::Type::Readback, 0});
        fr.readbacks.push_back(rbr);
        fr.commands.push_back({gx::Command::Type::Readback, 0});
        fast.render(ff, nullptr, false);
        ref.render(fr, nullptr, false);
        REQUIRE(rbf->ready());
        REQUIRE(rbr->ready());
        CAPTURE(frame_idx);
        CAPTURE(compact_frame);
        CHECK(max_channel_delta(rbf->pixels, rbr->pixels) == 0);
      }

      // Structured fuzzer specifically targeting Mod1, Mod2, and Lit3 fast-path permutations
      // (32 randomized specialized states in 4 tiled frames => 272 randomized TEV states total).
      for (u32 sframe = 0; sframe < 4u; ++sframe) {
        gx::Frame ff;
        ff.efb_width = (sframe == 3u) ? 854u : kWidth;
        ff.clears.push_back({0, 0, ff.efb_width, kHeight, true, true, true, 0xCC224466u, 0.9f});
        ff.commands.push_back({gx::Command::Type::Clear, 0});
        const u32 tile_w = ff.efb_width / 4u;
        const u32 tile_h = kHeight / 2u;
        for (u32 tile = 0; tile < 8u; ++tile) {
          const u32 kind = (sframe * 8u + tile) % 3u;  // 0=Mod1, 1=Mod2, 2=Lit3
          gx::PixelUniforms u{};
          if (kind == 0u) {
            u = base_uniforms(1, 1u + (next_u32() & 1u));
            u.orders[0][0] = (1u << 6) | (0u << 7);
            u.stages[0][0] = (next_u32() & 1u) ? pack_cc(15, 8, 10, 15, 0, 0, next_u32() & 1u)
                                               : pack_cc(15, 10, 8, 15, 0, 0, next_u32() & 1u);
            const u32 am = next_u32() % 6u;
            const u32 ac_cl = next_u32() & 1u;
            if (am == 0u) u.stages[0][1] = pack_ac(7, 7, 7, next_u32() & 3u, 0, 0, 0, 0, ac_cl);
            else if (am == 1u) u.stages[0][1] = pack_ac(7, 7, 7, 5, 0, 0, 0, 0, ac_cl);
            else if (am == 2u) u.stages[0][1] = pack_ac(7, 7, 7, 4, 0, 0, 0, 0, ac_cl);
            else if (am == 3u) u.stages[0][1] = pack_ac(7, next_u32() & 3u, 4, 7, 0, 0, 0, 0, ac_cl);
            else if (am == 4u) u.stages[0][1] = pack_ac(7, 5, 4, 7, 0, 0, 0, 0, ac_cl);
            else u.stages[0][1] = pack_ac(7, 4, 5, 7, 0, 0, 0, 0, ac_cl);
          } else if (kind == 1u) {
            u = base_uniforms(2, 2);
            const u32 m0 = next_u32() & 1u, t0 = next_u32() & 1u;
            const u32 m1 = next_u32() & 1u, t1 = next_u32() & 1u;
            u.orders[0][0] = (m0 | (t0 << 3) | (1u << 6) | (0u << 7)) | ((m1 | (t1 << 3) | (1u << 6) | (7u << 7)) << 12);
            u.stages[0][0] = (next_u32() & 1u) ? pack_cc(15, 8, 10, 15) : pack_cc(15, 10, 8, 15);
            u.stages[1][0] = (next_u32() & 1u) ? pack_cc(15, 8, 0, 15) : pack_cc(15, 0, 8, 15);
            const u32 am = next_u32() % 6u;
            const u32 a0_cl = next_u32() & 1u, a1_cl = next_u32() & 1u;
            if (am == 0u) u.stages[0][1] = pack_ac(7, 7, 7, next_u32() & 3u, 0, 0, 0, 0, a0_cl);
            else if (am == 1u) u.stages[0][1] = pack_ac(7, 7, 7, 5, 0, 0, 0, 0, a0_cl);
            else if (am == 2u) u.stages[0][1] = pack_ac(7, 7, 7, 4, 0, 0, 0, 0, a0_cl);
            else if (am == 3u) u.stages[0][1] = pack_ac(7, next_u32() & 3u, 4, 7, 0, 0, 0, 0, a0_cl);
            else if (am == 4u) u.stages[0][1] = pack_ac(7, 5, 4, 7, 0, 0, 0, 0, a0_cl);
            else u.stages[0][1] = pack_ac(7, 4, 5, 7, 0, 0, 0, 0, a0_cl);
            const u32 a1m = next_u32() % 3u;
            if (a1m == 0u) u.stages[1][1] = pack_ac(7, 7, 7, 0, 0, 0, 0, 0, a1_cl);
            else if (a1m == 1u) u.stages[1][1] = pack_ac(7, 0, 4, 7, 0, 0, 0, 0, a1_cl);
            else u.stages[1][1] = pack_ac(7, 4, 0, 7, 0, 0, 0, 0, a1_cl);
          } else {
            u = base_uniforms(3, 2);
            const u32 lmode = next_u32() % 3u;
            const u32 tc0 = next_u32() & 1u, tc2 = next_u32() & 1u;
            u.orders[0][0] = (0u | (tc0 << 3) | (1u << 6) | (7u << 7)) | ((0u | (0u << 3) | (0u << 6) | (0u << 7)) << 12);
            u.orders[0][1] |= ((next_u32() % 20u) << 4) | ((next_u32() % 20u) << 19);
            u.orders[1][1] |= ((next_u32() % 20u) << 4) | ((next_u32() % 20u) << 9);
            static constexpr u32 kRgbConsts[6] = {0, 2, 4, 6, 12, 14};
            u.stages[0][0] = pack_cc(kRgbConsts[next_u32() % 6u], 8, kRgbConsts[next_u32() % 6u], 15);
            u.stages[0][1] = pack_ac(7, 7, 7, 7, 0, 0, 0, 0, next_u32() & 1u);
            const u32 kA1_sel = (next_u32() % 4u) == 0 ? 6u : (1u + (next_u32() % 3u));
            if (lmode == 0u) {
              u.orders[1][0] = (1u | (tc2 << 3) | (1u << 6) | (0u << 7));
              u.stages[1][0] = pack_cc(15, 15, 15, 0, 0, 0, next_u32() & 1u);
              u.stages[1][1] = pack_ac(kA1_sel, 7, 5, 7);
              u.stages[2][0] = pack_cc(15, 0, 10, 8);
              u.stages[2][1] = pack_ac(0, 4, 4, 7);
            } else if (lmode == 1u) {
              u.orders[1][0] = (0u | (0u << 3) | (0u << 6) | (1u << 7));
              u.stages[1][0] = pack_cc(15, 0, 10, 15, 0, 0, next_u32() & 1u);
              u.stages[1][1] = pack_ac(kA1_sel, 7, 5, 7);
              u.stages[2][0] = pack_cc(15, kRgbConsts[1u + (next_u32() % 5u)], 10, 0);
              u.stages[2][1] = pack_ac(7, 7, 7, 0, 0, 0, next_u32() & 1u);
            } else {
              u.orders[1][0] = (1u | (tc2 << 3) | (1u << 6) | (0u << 7));
              u.stages[1][0] = pack_cc(15, 0, 10, 15, 0, 0, next_u32() & 1u);
              u.stages[1][1] = pack_ac(7, 7, 7, 0, 0, 0, next_u32() & 1u);
              u.stages[2][0] = pack_cc(15, 0, 8, 15, 0, 0, next_u32() & 1u);
              u.stages[2][1] = pack_ac(kA1_sel, 7, 5, 7);
            }
          }
          for (u32 r = 0; r < 4; ++r)
            for (u32 c = 0; c < 4; ++c) u.colors[r][c] = static_cast<s32>(next_u32() % 512u) - 128;
          if (kind != 2u && (next_u32() & 1u)) {
            u.misc[1] = ((next_u32() & 7u) << 16) | ((next_u32() & 7u) << 19) | ((next_u32() & 3u) << 22);
            u.alpha_ref[0] = static_cast<s32>(next_u32() & 255u);
            u.alpha_ref[1] = static_cast<s32>(next_u32() & 255u);
          }
          if ((next_u32() & 1u) != 0u) {
            const u32 fns[5] = {2, 4, 5, 6, 7};
            add_fog(u, fns[next_u32() % 5u], (next_u32() & 1u) != 0, (next_u32() & 1u) != 0);
          }
          if ((next_u32() % 3u) == 0u) u.misc2[0] = 0x100u | (next_u32() & 255u);
          ff.uniforms.push_back(u);

          gx::DrawState s{};
          s.pipeline.bits = (next_u32() & 1u) ? kBlendPipe : kOpaquePipe;
          s.uniforms = tile;
          for (u32 m = 0; m < 2; ++m) {
            s.textures[m].texture = 10u + ((m + tile) % 3u);
            s.textures[m].mode0 = ((m + sframe) & 1u) ? 0x90u : 0x00u;
          }
          const u32 col = tile % 4u, row = tile / 4u;
          s.scissor[0] = static_cast<s32>(col * tile_w);
          s.scissor[1] = static_cast<s32>(row * tile_h);
          s.scissor[2] = static_cast<s32>(tile_w);
          s.scissor[3] = static_cast<s32>(tile_h);
          ff.states.push_back(s);
          const float x0 = -1.0f + 0.5f * static_cast<float>(col);
          const float x1 = x0 + 0.5f;
          const float y1 = 1.0f - static_cast<float>(row);
          const float y0 = y1 - 1.0f;
          add_gradient_quad(ff, tile, 0.2f + 0.05f * static_cast<float>(tile), x0, y0, x1, y1);
        }
        gx::Frame fr = ff;
        auto rbf = std::make_shared<gx::EfbReadback>(false, true);
        auto rbr = std::make_shared<gx::EfbReadback>(false, true);
        ff.readbacks.push_back(rbf);
        ff.commands.push_back({gx::Command::Type::Readback, 0});
        fr.readbacks.push_back(rbr);
        fr.commands.push_back({gx::Command::Type::Readback, 0});
        fast.render(ff, nullptr, false);
        ref.render(fr, nullptr, false);
        REQUIRE(rbf->ready());
        REQUIRE(rbr->ready());
        CAPTURE(sframe);
        CHECK(max_channel_delta(rbf->pixels, rbr->pixels) == 0);
      }
    }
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

      // Also verify specialized TEV fast shaders match bit-exact between .metallib and MSL.
      metallib_renderer.set_scale(1);
      msl_renderer.set_scale(1);
      upload_checker_textures(metallib_renderer);
      upload_checker_textures(msl_renderer);
      constexpr u32 kOpaquePipe = kWrite | kDepthLess | kDepthWrite | kEarlyZ;
      constexpr u32 kLatePipe = kWrite | kDepthLess | kDepthWrite;
      // 1-stage modulate + fog + alpha test
      {
        auto u = base_uniforms(1, 1);
        u.orders[0][0] = (1u << 6) | (0u << 7);  // tex0 + ras0
        u.stages[0][0] = pack_cc(15, 10, 8, 15);
        u.stages[0][1] = pack_ac(7, 5, 4, 7);
        u.misc[1] = (4u << 16) | (6u << 19) | (1u << 22) | 40u | (220u << 8);  // alpha test
        add_fog(u, 2, false, true);
        CHECK(max_channel_delta(render_tev_case(metallib_renderer, u, kLatePipe),
                                render_tev_case(msl_renderer, u, kLatePipe)) == 0);
      }
      // 2-stage modulate
      {
        auto u = base_uniforms(2, 2);
        u.orders[0][0] = (1u << 6) | (0u << 7);
        u.orders[1][0] = 1u | (1u << 3) | (1u << 6) | (7u << 7);
        u.stages[0][0] = pack_cc(15, 10, 8, 15);
        u.stages[0][1] = pack_ac(7, 5, 4, 7);
        u.stages[1][0] = pack_cc(15, 0, 8, 15);
        u.stages[1][1] = pack_ac(7, 0, 4, 7);
        CHECK(max_channel_delta(render_tev_case(metallib_renderer, u, kOpaquePipe),
                                render_tev_case(msl_renderer, u, kOpaquePipe)) == 0);
      }
      // 3-stage fast + fog
      {
        auto u = base_uniforms(3, 2);
        u.orders[0][0] = (1u << 6) | (0u << 7);
        u.orders[1][0] = 1u | (1u << 3) | (1u << 6) | (7u << 7);
        u.orders[2][0] = (7u << 7);
        u.stages[0][0] = pack_cc(15, 10, 8, 15);
        u.stages[0][1] = pack_ac(7, 5, 4, 7);
        u.stages[1][0] = pack_cc(0, 8, 14, 15);
        u.stages[1][1] = pack_ac(0, 4, 6, 7);
        u.stages[2][0] = pack_cc(15, 0, 2, 15);
        u.stages[2][1] = pack_ac(7, 0, 1, 7);
        add_fog(u, 4, true, false);
        CHECK(max_channel_delta(render_tev_case(metallib_renderer, u, kOpaquePipe),
                                render_tev_case(msl_renderer, u, kOpaquePipe)) == 0);
      }
    }
  }
  SDL_Quit();
}

TEST_CASE("full-screen LOADOP_CLEAR and partial clears preserve exact colour, alpha and depth") {
  if (!SDL_Init(SDL_INIT_VIDEO)) {
    g_skipped = true;
    return;
  }
  {
    video::Renderer r;
    std::string error;
    if (!r.init(nullptr, 1, &error)) {
      if (error.starts_with("could not create a GPU device")) {
        g_skipped = true;
      } else {
        FAIL(error);
      }
    } else {
      // 1. Full-screen clear followed immediately by Readback (no draws in between -> must flush LOADOP_CLEAR).
      {
        gx::Frame f;
        f.clears.push_back({0, 0, kWidth, kHeight, true, true, true, 0xAA336699u, 0.5f});
        f.commands.push_back({gx::Command::Type::Clear, 0});
        auto col = std::make_shared<gx::EfbReadback>(false, true);
        auto dep = std::make_shared<gx::EfbReadback>(true, true);
        f.readbacks = {col, dep};
        f.commands.push_back({gx::Command::Type::Readback, 0});
        f.commands.push_back({gx::Command::Type::Readback, 1});
        r.render(f, nullptr, false);
        REQUIRE(col->ready());
        REQUIRE(dep->ready());
        CHECK(col->pixels[0] == 0xAA336699u);
        CHECK(col->pixels[200 * kWidth + 300] == 0xAA336699u);
        CHECK(std::llabs(static_cast<long long>(dep->pixels[200 * kWidth + 300]) - static_cast<long long>(0.5f * 16777216.0f)) <= 2);
      }

      // 2. Full-screen RGB-only clear (c.alpha == false) when alpha is uniform (0xAA) must preserve 0xAA!
      {
        gx::Frame f;
        f.clears.push_back({0, 0, kWidth, kHeight, true, false, true, 0x11224488u, 0.75f});
        f.commands.push_back({gx::Command::Type::Clear, 0});
        auto col = std::make_shared<gx::EfbReadback>(false, true);
        auto dep = std::make_shared<gx::EfbReadback>(true, true);
        f.readbacks = {col, dep};
        f.commands.push_back({gx::Command::Type::Readback, 0});
        f.commands.push_back({gx::Command::Type::Readback, 1});
        r.render(f, nullptr, false);
        CHECK(col->pixels[200 * kWidth + 300] == 0xAA224488u);
        CHECK(std::llabs(static_cast<long long>(dep->pixels[200 * kWidth + 300]) - static_cast<long long>(0.75f * 16777216.0f)) <= 2);
      }

      // 3. Partial alpha clear makes EFB alpha non-uniform; subsequent full-screen RGB-only clear must NOT clobber it!
      {
        gx::Frame f;
        f.clears.push_back({0, 0, 320, kHeight, true, true, false, 0x55102030u, 0.25f});
        f.commands.push_back({gx::Command::Type::Clear, 0});
        r.render(f, nullptr, false);

        gx::Frame f2;
        f2.clears.push_back({0, 0, kWidth, kHeight, true, false, true, 0xFFEEDDCCu, 0.125f});
        f2.commands.push_back({gx::Command::Type::Clear, 0});
        auto col = std::make_shared<gx::EfbReadback>(false, true);
        auto dep = std::make_shared<gx::EfbReadback>(true, true);
        f2.readbacks = {col, dep};
        f2.commands.push_back({gx::Command::Type::Readback, 0});
        f2.commands.push_back({gx::Command::Type::Readback, 1});
        r.render(f2, nullptr, false);
        // Left half kept alpha 0x55, right half kept alpha 0xAA; RGB cleared to 0xEEDDCC; depth cleared to 0.125.
        CHECK(col->pixels[200 * kWidth + 100] == 0x55EEDDCCu);
        CHECK(col->pixels[200 * kWidth + 500] == 0xAAEEDDCCu);
        CHECK(dep->pixels[200 * kWidth + 100] == 0x200000u);
      }

      // 4. Depth readback exact 24-bit edge values (read_depth.frag): 0x000000, 0x800000, 0x123456, 0xFFFFFF.
      for (const auto [z_float, want_u24] : std::initializer_list<std::pair<float, u32>>{
               {0.0f, 0x000000u},
               {0.5f, 0x800000u},
               {static_cast<float>(0x123456u) / 16777216.0f, 0x123456u},
               {static_cast<float>(0xFFFFFFu) / 16777216.0f, 0xFFFFFFu},
               {1.0f, 0xFFFFFFu},
           }) {
        gx::Frame f;
        f.clears.push_back({0, 0, kWidth, kHeight, true, true, true, 0xFF000000u, z_float});
        f.commands.push_back({gx::Command::Type::Clear, 0});
        auto dep = std::make_shared<gx::EfbReadback>(true, true);
        f.readbacks = {dep};
        f.commands.push_back({gx::Command::Type::Readback, 0});
        r.render(f, nullptr, false);
        REQUIRE(dep->ready());
        CAPTURE(want_u24);
        CHECK(dep->pixels[0] == want_u24);
        CHECK(dep->pixels[200 * kWidth + 300] == want_u24);
      }

      // 5. RGB8_Z24 vs RGBA6_Z24 alpha_write tracking + mid-frame Copy & ResolvedState epoch invalidation
      //    + scale change reset.
      {
        // Start with uniform alpha 0xBB.
        gx::Frame f0;
        f0.clears.push_back({0, 0, kWidth, kHeight, true, true, true, 0xBB102030u, 1.0f});
        f0.commands.push_back({gx::Command::Type::Clear, 0});
        r.render(f0, nullptr, false);

        // Draw with alpha_write OFF (bit 16 == 0, RGB8_Z24 style): must NOT clobber uniform alpha 0xBB.
        gx::Frame f1;
        auto u = base_uniforms(1, 0);
        u.orders[0][0] = 0u;
        u.stages[0][0] = pack_cc(15, 15, 15, 10);
        u.stages[0][1] = pack_ac(7, 7, 7, 5);
        f1.uniforms.push_back(u);
        gx::DrawState s_rgb_only{};
        s_rgb_only.pipeline.bits = 1u << 15;  // RGB write only, alpha write OFF
        s_rgb_only.scissor[2] = static_cast<s32>(kWidth);
        s_rgb_only.scissor[3] = static_cast<s32>(kHeight);
        f1.states.push_back(s_rgb_only);
        add_gradient_quad(f1, 0, 0.5f, -1.0f, -1.0f, 0.0f, 1.0f, 0x22445566u);
        // Copy EFB to texture handle 777 (closes pass), then full-screen RGB-only clear must still preserve 0xBB!
        f1.copies.push_back({777u, 0, 0, kWidth, kHeight, kWidth, kHeight, gx::CopyFormat::RGBA8, false, false, true, false,
                             false, 1.0f, {0, 64, 0}});
        f1.commands.push_back({gx::Command::Type::Copy, 0});
        f1.clears.push_back({0, 0, kWidth, kHeight, true, false, true, 0x00112233u, 0.5f});
        f1.commands.push_back({gx::Command::Type::Clear, 0});
        auto col1 = std::make_shared<gx::EfbReadback>(false, true);
        f1.readbacks = {col1};
        f1.commands.push_back({gx::Command::Type::Readback, 0});
        r.render(f1, nullptr, false);
        REQUIRE(col1->ready());
        CHECK(col1->pixels[200 * kWidth + 100] == 0xBB112233u);
        CHECK(col1->pixels[200 * kWidth + 500] == 0xBB112233u);

        // Now draw left half with alpha_write ON (RGBA6_Z24 style, alpha=0x33) -> invalidates uniform alpha!
        // Subsequent full-screen RGB-only clear must preserve 0x33 on left and 0xBB on right.
        gx::Frame f2;
        f2.uniforms.push_back(u);
        gx::DrawState s_rgba{};
        s_rgba.pipeline.bits = kWrite;  // RGB + A write ON
        s_rgba.scissor[2] = static_cast<s32>(kWidth);
        s_rgba.scissor[3] = static_cast<s32>(kHeight);
        f2.states.push_back(s_rgba);
        add_gradient_quad(f2, 0, 0.5f, -1.0f, -1.0f, 0.0f, 1.0f, 0x33445566u);
        f2.copies.push_back({777u, 0, 0, kWidth, kHeight, kWidth / 2, kHeight / 2, gx::CopyFormat::RGBA8, false, false, true,
                             false, false, 1.0f, {0, 64, 0}});  // resizes texture 777 mid-frame -> bumps epoch!
        f2.commands.push_back({gx::Command::Type::Copy, 0});
        f2.clears.push_back({0, 0, kWidth, kHeight, true, false, false, 0xFF778899u, 1.0f});
        f2.commands.push_back({gx::Command::Type::Clear, 0});
        auto col2 = std::make_shared<gx::EfbReadback>(false, true);
        f2.readbacks = {col2};
        f2.commands.push_back({gx::Command::Type::Readback, 0});
        r.render(f2, nullptr, false);
        REQUIRE(col2->ready());
        CHECK(col2->pixels[200 * kWidth + 100] == 0x33778899u);
        CHECK(col2->pixels[200 * kWidth + 500] == 0xBB778899u);

        // Mid-frame Copy resizing texture 777 while a reused DrawState samples 777 must rebind cleanly.
        gx::Frame f3;
        auto ut = base_uniforms(1, 1);
        ut.orders[0][0] = (1u << 6) | (7u << 7);
        ut.stages[0][0] = pack_cc(15, 15, 15, 8);
        ut.stages[0][1] = pack_ac(7, 7, 7, 4);
        f3.uniforms.push_back(ut);
        gx::DrawState s_sample{};
        s_sample.pipeline.bits = kWrite;
        s_sample.textures[0].texture = 777u;
        s_sample.scissor[2] = static_cast<s32>(kWidth);
        s_sample.scissor[3] = static_cast<s32>(kHeight);
        f3.states.push_back(s_sample);
        // Clear EFB green, copy into 777 at full res (resizes 777 from half res!), clear EFB black, draw state 0 sampling 777!
        f3.clears.push_back({0, 0, kWidth, kHeight, true, true, true, 0xFF00CC44u, 1.0f});
        f3.clears.push_back({0, 0, kWidth, kHeight, true, true, true, 0xFF000000u, 1.0f});
        f3.copies.push_back({777u, 0, 0, kWidth, kHeight, kWidth, kHeight, gx::CopyFormat::RGBA8, false, false, true, false,
                             false, 1.0f, {0, 64, 0}});
        add_gradient_quad(f3, 0, 0.5f);  // resolves state 0 with old half-res 777
        f3.commands.push_back({gx::Command::Type::Clear, 0});
        f3.commands.push_back({gx::Command::Type::Copy, 0});  // recreates 777 at full res -> must invalidate ResolvedState!
        f3.commands.push_back({gx::Command::Type::Clear, 1});
        f3.commands.push_back({gx::Command::Type::Draw, 0});  // draw 0 AGAIN with resized green 777!
        auto col3 = std::make_shared<gx::EfbReadback>(false, true);
        f3.readbacks = {col3};
        f3.commands.push_back({gx::Command::Type::Readback, 0});
        r.render(f3, nullptr, false);
        REQUIRE(col3->ready());
        CHECK(col3->pixels[200 * kWidth + 300] == 0xFF00CC44u);

        // Scale change (1x -> 2x -> 1x) resets EFB & deferred clear cleanly.
        r.set_scale(2);
        gx::Frame f4;
        f4.clears.push_back({0, 0, kWidth, kHeight, true, true, true, 0xFF224466u, 0.25f});
        f4.commands.push_back({gx::Command::Type::Clear, 0});
        auto col4 = std::make_shared<gx::EfbReadback>(false, true);
        auto dep4 = std::make_shared<gx::EfbReadback>(true, true);
        f4.readbacks = {col4, dep4};
        f4.commands.push_back({gx::Command::Type::Readback, 0});
        f4.commands.push_back({gx::Command::Type::Readback, 1});
        r.render(f4, nullptr, false);
        REQUIRE(col4->ready());
        REQUIRE(dep4->ready());
        CHECK(col4->pixels[200 * kWidth + 300] == 0xFF224466u);
        CHECK(dep4->pixels[200 * kWidth + 300] == 0x400000u);
        r.set_scale(1);
      }
    }
  }
  SDL_Quit();
}

TEST_CASE("texture pool reuses and evicts textures cleanly under churn") {
  if (!SDL_Init(SDL_INIT_VIDEO)) {
    g_skipped = true;
    return;
  }
  {
    video::Renderer r;
    std::string error;
    if (!r.init(nullptr, 1, &error)) {
      if (error.starts_with("could not create a GPU device")) {
        g_skipped = true;
      } else {
        FAIL(error);
      }
    } else {
      // Upload 200 textures across varied sizes & mip counts, release them, age 5 frames, then reuse & verify pixels.
      constexpr u32 kCount = 200;
      constexpr u32 kSizes[][3] = {{8, 8, 1}, {16, 16, 2}, {32, 16, 1}, {16, 32, 1}, {64, 64, 3}};
      std::vector<u32> handles;
      {
        gx::Frame f;
        std::size_t off = 0;
        for (u32 i = 0; i < kCount; ++i) {
          const u32 w = kSizes[i % 5][0], h = kSizes[i % 5][1], lv = kSizes[i % 5][2];
          u32 bytes = 0;
          for (u32 l = 0, lw = w, lh = h; l < lv; ++l, lw = std::max(1u, lw / 2), lh = std::max(1u, lh / 2))
            bytes += lw * lh * 4;
          handles.push_back(1000u + i);
          f.uploads.push_back({1000u + i, w, h, lv, off});
          off += bytes;
        }
        f.texels.assign(off, 0x22);
        r.render(f, nullptr, false);
        CHECK(r.live_textures() == kCount);
      }
      {
        gx::Frame f;
        f.releases = handles;
        r.render(f, nullptr, false);
        CHECK(r.live_textures() == 0);
      }
      for (int i = 0; i < 5; ++i) {
        gx::Frame empty;
        r.render(empty, nullptr, false);
      }
      // Reuse one texture of size 8x8 (1 level) with fresh color 0xFF123456 and verify rendered pixels match.
      gx::Frame f;
      constexpr u32 kFresh = 0xFF123456u;
      f.texels.resize(8 * 8 * 4);
      for (u32 i = 0; i < 64; ++i) std::memcpy(f.texels.data() + i * 4, &kFresh, 4);
      f.uploads.push_back({5000u, 8, 8, 1, 0});
      auto u = base_uniforms(1, 1);
      u.orders[0][0] = 1u << 6 | 7u << 7;
      u.stages[0][0] = pack_cc(15, 15, 15, 8);
      u.stages[0][1] = pack_ac(7, 7, 7, 4);
      f.uniforms.push_back(u);
      gx::DrawState s{};
      s.pipeline.bits = kWrite;
      s.textures[0].texture = 5000u;
      s.scissor[2] = static_cast<s32>(kWidth);
      s.scissor[3] = static_cast<s32>(kHeight);
      f.states.push_back(s);
      add_gradient_quad(f, 0, 0.5f);
      auto col = std::make_shared<gx::EfbReadback>(false, true);
      f.readbacks.push_back(col);
      f.commands.push_back({gx::Command::Type::Readback, 0});
      r.render(f, nullptr, false);
      REQUIRE(col->ready());
      CHECK(col->pixels[200 * kWidth + 300] == kFresh);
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
