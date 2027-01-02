// SPDX-License-Identifier: GPL-3.0-or-later

#include "video/renderer.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <utility>

#include "os/activity.h"
#include "os/notice.h"

// SPIR-V, compiled from shaders/ at build time.
#include "blit_frag.h"
#include "color_frag.h"
#include "copy_frag.h"
#include "fullscreen_vert.h"
#include "read_depth_frag.h"
#include "sample_frag.h"
#include "tev_1s_mod.h"
#include "tev_1s_mod_at.h"
#include "tev_1s_mod_at_fog.h"
#include "tev_1s_mod_fog.h"
#include "tev_2s_mod.h"
#include "tev_2s_mod_at.h"
#include "tev_2s_mod_at_fog.h"
#include "tev_2s_mod_fog.h"
#include "tev_3s_lit.h"
#include "tev_3s_lit_fog.h"
#include "tev_fast1.h"
#include "tev_fast1_at.h"
#include "tev_fast1_at_fog.h"
#include "tev_fast1_fog.h"
#include "tev_fast2.h"
#include "tev_fast2_at.h"
#include "tev_fast2_at_fog.h"
#include "tev_fast2_fog.h"
#include "tev_fast3.h"
#include "tev_fast3_at.h"
#include "tev_fast3_at_fog.h"
#include "tev_fast3_fog.h"
#include "tev_frag.h"
#include "tev_frag_early.h"
#include "tev_vert.h"
#include "tev_vert_c1.h"
#include "tev_vert_c2.h"
#include "tev_vert_compact_full.h"

// The same shaders in the Metal Shading Language, precompiled Metal libraries,
// and DXBC (see OPENGP_METAL_SHADERS, OPENGP_HAVE_METALLIB and
// OPENGP_D3D12_SHADERS), embedded by cmake/embed.cmake.
#define OPENGP_EMBEDDED_SHADER(name, format)  \
  extern const unsigned char name##format[];  \
  extern const std::size_t name##format##_size;

#define OPENGP_EMBEDDED_SHADERS(format)                  \
  OPENGP_EMBEDDED_SHADER(kTevVert, format)               \
  OPENGP_EMBEDDED_SHADER(kTevVertCompactFull, format)    \
  OPENGP_EMBEDDED_SHADER(kTevVertC1, format)             \
  OPENGP_EMBEDDED_SHADER(kTevVertC2, format)             \
  OPENGP_EMBEDDED_SHADER(kTevFrag, format)               \
  OPENGP_EMBEDDED_SHADER(kTevFragEarly, format)          \
  OPENGP_EMBEDDED_SHADER(kTev1sMod, format)              \
  OPENGP_EMBEDDED_SHADER(kTev1sModAt, format)            \
  OPENGP_EMBEDDED_SHADER(kTev1sModFog, format)           \
  OPENGP_EMBEDDED_SHADER(kTev1sModAtFog, format)         \
  OPENGP_EMBEDDED_SHADER(kTevFast1, format)              \
  OPENGP_EMBEDDED_SHADER(kTevFast1At, format)            \
  OPENGP_EMBEDDED_SHADER(kTevFast1Fog, format)           \
  OPENGP_EMBEDDED_SHADER(kTevFast1AtFog, format)         \
  OPENGP_EMBEDDED_SHADER(kTev2sMod, format)              \
  OPENGP_EMBEDDED_SHADER(kTev2sModAt, format)            \
  OPENGP_EMBEDDED_SHADER(kTev2sModFog, format)           \
  OPENGP_EMBEDDED_SHADER(kTev2sModAtFog, format)         \
  OPENGP_EMBEDDED_SHADER(kTevFast2, format)              \
  OPENGP_EMBEDDED_SHADER(kTevFast2At, format)            \
  OPENGP_EMBEDDED_SHADER(kTevFast2Fog, format)           \
  OPENGP_EMBEDDED_SHADER(kTevFast2AtFog, format)         \
  OPENGP_EMBEDDED_SHADER(kTevFast3, format)              \
  OPENGP_EMBEDDED_SHADER(kTevFast3At, format)            \
  OPENGP_EMBEDDED_SHADER(kTevFast3Fog, format)           \
  OPENGP_EMBEDDED_SHADER(kTevFast3AtFog, format)         \
  OPENGP_EMBEDDED_SHADER(kTev3sLit, format)              \
  OPENGP_EMBEDDED_SHADER(kTev3sLitFog, format)           \
  OPENGP_EMBEDDED_SHADER(kFullscreenVert, format)        \
  OPENGP_EMBEDDED_SHADER(kCopyFrag, format)              \
  OPENGP_EMBEDDED_SHADER(kColorFrag, format)             \
  OPENGP_EMBEDDED_SHADER(kBlitFrag, format)              \
  OPENGP_EMBEDDED_SHADER(kSampleFrag, format)            \
  OPENGP_EMBEDDED_SHADER(kReadDepthFrag, format)
#ifdef OPENGP_METAL_SHADERS
OPENGP_EMBEDDED_SHADERS(Msl)
#define OPENGP_MSL(name) name##Msl, name##Msl_size
#else
#define OPENGP_MSL(name) nullptr, 0
#endif
#ifdef OPENGP_HAVE_METALLIB
OPENGP_EMBEDDED_SHADERS(Metallib)
#define OPENGP_METALLIB(name) name##Metallib, name##Metallib_size
#else
#define OPENGP_METALLIB(name) nullptr, 0
#endif
#ifdef OPENGP_D3D12_SHADERS
OPENGP_EMBEDDED_SHADERS(Dxbc)
#define OPENGP_DXBC(name) name##Dxbc, name##Dxbc_size
#else
#define OPENGP_DXBC(name) nullptr, 0
#endif
#define OPENGP_SHADER(name) ShaderCode{name, sizeof(name), OPENGP_MSL(name), OPENGP_METALLIB(name), OPENGP_DXBC(name)}

// Before SDL 3.4 (an installed SDL3 may be older), D3D12 always needed
// resource binding tier 2; the property is then ignored.
#ifndef SDL_PROP_GPU_DEVICE_CREATE_D3D12_ALLOW_FEWER_RESOURCE_SLOTS_BOOLEAN
#define SDL_PROP_GPU_DEVICE_CREATE_D3D12_ALLOW_FEWER_RESOURCE_SLOTS_BOOLEAN \
  "SDL.gpu.device.create.d3d12.allowtier1resourcebinding"
#endif

namespace video {

namespace {

constexpr SDL_GPUTextureFormat kColorFormat = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
constexpr SDL_GPUTextureFormat kDepthFormat = SDL_GPU_TEXTUREFORMAT_D32_FLOAT;

// Compact vertex prefix of gx::Vertex: pos[4] + color[2] + tex[0..1][3].
constexpr u32 kCompactVertexSize = 48;
static_assert(offsetof(gx::Vertex, pos) == 0);
static_assert(offsetof(gx::Vertex, color) == 16);
static_assert(offsetof(gx::Vertex, tex) == 24);
static_assert(offsetof(gx::Vertex, tex) + 2 * 12 == kCompactVertexSize);

// TEV shader variant indices (matching Renderer::tev_fs_[]).
enum : u8 {
  kTevFull = 0,
  kTevFullEarly = 1,
  kTevMod1Base = 2,   // +1 AT, +2 Fog, +3 AT+Fog
  kTevFast1Base = 6,  // +1 AT, +2 Fog, +3 AT+Fog
  kTevMod2Base = 10,  // +1 AT, +2 Fog, +3 AT+Fog
  kTevFast2Base = 14, // +1 AT, +2 Fog, +3 AT+Fog
  kTevFast3Base = 18, // +1 AT, +2 Fog, +3 AT+Fog
  kTevLit3Base = 22,  // +0 base, +1 Fog
};

constexpr u32 tev_shader_samplers(u8 idx) {
  if (idx < kTevMod1Base) return 8;
  if (idx < kTevMod2Base) return 1;
  return 2;
}

constexpr u32 tev_shader_uniforms(u8 idx) {
  if (idx < kTevMod1Base) return 2;
  if (idx >= kTevLit3Base) return ((idx - kTevLit3Base) & 1u) != 0u ? 2 : 1;
  return (((idx - kTevMod1Base) & 2u) != 0u) ? 2 : 1;
}

constexpr u64 texture_pool_key(u32 width, u32 height, u32 levels) {
  return (u64{width & 0xFFFFFFu} << 36) | (u64{height & 0xFFFFFFu} << 12) | (levels & 0xFFFu);
}

// GX blend factors (see gx::PipelineKey) for the source and destination.
constexpr SDL_GPUBlendFactor kSrcFactor[8] = {
    SDL_GPU_BLENDFACTOR_ZERO,      SDL_GPU_BLENDFACTOR_ONE,       SDL_GPU_BLENDFACTOR_DST_COLOR,
    SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_COLOR, SDL_GPU_BLENDFACTOR_SRC_ALPHA, SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
    SDL_GPU_BLENDFACTOR_DST_ALPHA, SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_ALPHA};
constexpr SDL_GPUBlendFactor kDstFactor[8] = {
    SDL_GPU_BLENDFACTOR_ZERO,      SDL_GPU_BLENDFACTOR_ONE,       SDL_GPU_BLENDFACTOR_SRC_COLOR,
    SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_COLOR, SDL_GPU_BLENDFACTOR_SRC_ALPHA, SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
    SDL_GPU_BLENDFACTOR_DST_ALPHA, SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_ALPHA};

u32 field(u32 v, u32 shift, u32 count) { return (v >> shift) & ((1u << count) - 1); }

u64 now_ns() {
  return static_cast<u64>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

bool is_identity_swap(const gx::PixelUniforms& u, u32 s) {
  return (u.orders[s * 2u][1] & 0xFu) == 0x4u && (u.orders[s * 2u + 1u][1] & 0xFu) == 0xEu;
}

struct FullscreenUniforms {
  float rect[4];
  float z[4];
};

struct CopyUniforms {
  float pixel[4];
  u32 params[4];
  u32 filter[4];
};

// The GPU APIs the renderer can use, in the order it tries them: SDL's name
// for the backend and the name players know. Vulkan comes before Direct3D 12,
// which is for Windows PCs without a Vulkan driver (Intel Haswell and
// Broadwell graphics, for one); Metal, on macOS, comes first, as SDL would
// pick it.
using Backend = Renderer::Backend;
constexpr Backend kBackends[] = {
#ifdef OPENGP_METAL_SHADERS
    {"metal", "Metal"},
#endif
    {"vulkan", "Vulkan"},
#ifdef OPENGP_D3D12_SHADERS
    {"direct3d12", "Direct3D 12"},
#endif
};

// The shader formats this build has.
constexpr SDL_GPUShaderFormat kShaderFormats = SDL_GPU_SHADERFORMAT_SPIRV
#ifdef OPENGP_METAL_SHADERS
                                               | SDL_GPU_SHADERFORMAT_MSL
#endif
#ifdef OPENGP_HAVE_METALLIB
                                               | SDL_GPU_SHADERFORMAT_METALLIB
#endif
#ifdef OPENGP_D3D12_SHADERS
                                               | SDL_GPU_SHADERFORMAT_DXBC
#endif
    ;

// SDL says why a backend can't be used only in warnings (its error is just
// "SDL_HINT_GPU_DRIVER vulkan unsupported!"), and GPU warnings aren't shown
// by default: this collects them while it exists, for the error message.
// Other messages go to the previous output as before.
class GpuWarnings {
 public:
  GpuWarnings() : priority_(SDL_GetLogPriority(SDL_LOG_CATEGORY_GPU)) {
    SDL_GetLogOutputFunction(&previous_, &previous_data_);
    SDL_SetLogOutputFunction(&GpuWarnings::output, this);
    SDL_SetLogPriority(SDL_LOG_CATEGORY_GPU, std::min(priority_, SDL_LOG_PRIORITY_WARN));
  }
  ~GpuWarnings() {
    SDL_SetLogPriority(SDL_LOG_CATEGORY_GPU, priority_);
    SDL_SetLogOutputFunction(previous_, previous_data_);
  }
  GpuWarnings(const GpuWarnings&) = delete;
  GpuWarnings& operator=(const GpuWarnings&) = delete;

  // The warnings since the last take(), without SDL's "Vulkan: " or "D3D12: "
  // prefixes, separated by "; ".
  std::string take() {
    std::lock_guard lock(mutex_);
    return std::exchange(text_, {});
  }

 private:
  static void SDLCALL output(void* data, int category, SDL_LogPriority priority, const char* message) {
    auto* self = static_cast<GpuWarnings*>(data);
    if (category == SDL_LOG_CATEGORY_GPU && priority >= SDL_LOG_PRIORITY_WARN) {
      std::string_view text = message;
      for (std::string_view prefix : {"Vulkan: ", "D3D12: ", "Metal: "})
        if (text.starts_with(prefix)) text.remove_prefix(prefix.size());
      std::lock_guard lock(self->mutex_);
      if (!self->text_.empty()) self->text_ += "; ";
      self->text_ += text;
    }
    if (category != SDL_LOG_CATEGORY_GPU || priority >= self->priority_)
      self->previous_(self->previous_data_, category, priority, message);
  }

  SDL_LogPriority priority_;
  SDL_LogOutputFunction previous_ = nullptr;
  void* previous_data_ = nullptr;
  std::mutex mutex_;
  std::string text_;
};

// Which GPUs an attempt to create a device may use. SDL ranks a real GPU
// above software rendering, but skips the ones whose Vulkan driver doesn't
// claim to conform to Vulkan (Mesa's, for AMD's first GCN cards).
enum class Accept {
  kHardware,       // no software Vulkan
  kNonconformant,  // the same, and GPUs without a conformant Vulkan driver
  kAny,            // as SDL chooses: software Vulkan too
};

// While it exists, SDL's Vulkan backend takes GPUs whose driver isn't
// conformant. Only our copy of SDL knows this hint (cmake/patch_sdl3.cmake).
class AllowNonconformant {
 public:
  explicit AllowNonconformant(bool on) : on_(on) {
    if (on_) SDL_SetHint(kHint, "1");
  }
  ~AllowNonconformant() {
    if (on_) SDL_ResetHint(kHint);
  }
  AllowNonconformant(const AllowNonconformant&) = delete;
  AllowNonconformant& operator=(const AllowNonconformant&) = delete;

 private:
  static constexpr const char* kHint = "OPENGP_VULKAN_ALLOW_NONCONFORMANT";
  bool on_;
};

SDL_GPUDevice* create_gpu_device(const Backend& backend, bool debug, Accept accept) {
  SDL_PropertiesID props = SDL_CreateProperties();
  SDL_SetStringProperty(props, SDL_PROP_GPU_DEVICE_CREATE_NAME_STRING, backend.name);
  SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN, debug);
  SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_SPIRV_BOOLEAN,
                         (kShaderFormats & SDL_GPU_SHADERFORMAT_SPIRV) != 0);
  SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_MSL_BOOLEAN,
                         (kShaderFormats & SDL_GPU_SHADERFORMAT_MSL) != 0);
  SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_METALLIB_BOOLEAN,
                         (kShaderFormats & SDL_GPU_SHADERFORMAT_METALLIB) != 0);
  SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_DXBC_BOOLEAN,
                         (kShaderFormats & SDL_GPU_SHADERFORMAT_DXBC) != 0);
  // The shaders use no storage buffers or textures, so Direct3D 12's
  // resource binding tier 1 is enough: Intel Haswell and Broadwell have
  // only that.
  SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_D3D12_ALLOW_FEWER_RESOURCE_SLOTS_BOOLEAN, true);
  SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_VULKAN_REQUIRE_HARDWARE_ACCELERATION_BOOLEAN,
                         accept != Accept::kAny);
  const AllowNonconformant allow(accept == Accept::kNonconformant);
  SDL_GPUDevice* device = SDL_CreateGPUDeviceWithProperties(props);
  SDL_DestroyProperties(props);
  return device;
}

}  // namespace

// ---- FrameQueue ------------------------------------------------------------------------------

void FrameQueue::submit(std::unique_ptr<gx::Frame> frame) {
  std::lock_guard lock(mutex_);
  frames_.push_back(std::move(frame));
  pending_.store(frames_.size(), std::memory_order_release);
  cv_.notify_all();
}

void FrameQueue::wait_for_room() {
  if (pending_.load(std::memory_order_acquire) < max_pending_) return;
  std::unique_lock lock(mutex_);
  if (frames_.size() < max_pending_) return;
  os::g_gx_wait.set("waiting for the renderer to take a frame");
  cv_.wait(lock, [this] { return frames_.size() < max_pending_; });
  os::g_gx_wait.set(nullptr);
}

std::unique_ptr<gx::Frame> FrameQueue::recycle() {
  std::lock_guard lock(mutex_);
  if (free_.empty()) return nullptr;
  auto frame = std::move(free_.back());
  free_.pop_back();
  return frame;
}

void FrameQueue::give_back(std::unique_ptr<gx::Frame> frame) {
  std::lock_guard lock(mutex_);
  if (free_.size() < 4) free_.push_back(std::move(frame));
}

std::unique_ptr<gx::Frame> FrameQueue::pop(int timeout_ms) {
  std::unique_lock lock(mutex_);
  if (!cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [this] { return !frames_.empty(); })) return nullptr;
  auto frame = std::move(frames_.front());
  frames_.pop_front();
  pending_.store(frames_.size(), std::memory_order_release);
  cv_.notify_all();
  return frame;
}

// ---- Setup -----------------------------------------------------------------------------------

Renderer::Renderer() = default;

Renderer::~Renderer() {
  if (!device_) return;
  SDL_WaitForGPUIdle(device_);
  for (auto& [h, t] : textures_) SDL_ReleaseGPUTexture(device_, t.texture);
  for (PooledTexture& t : texture_pool_lru_) SDL_ReleaseGPUTexture(device_, t.texture);
  for (auto& [k, p] : tev_pipelines_) SDL_ReleaseGPUGraphicsPipeline(device_, p);
  for (auto& [k, p] : clear_pipelines_) SDL_ReleaseGPUGraphicsPipeline(device_, p);
  for (auto& [k, s] : samplers_) SDL_ReleaseGPUSampler(device_, s);
  for (SDL_GPUGraphicsPipeline* p :
       {copy_pipeline_, present_pipeline_, capture_pipeline_, read_color_pipeline_, read_depth_pipeline_})
    if (p) SDL_ReleaseGPUGraphicsPipeline(device_, p);
  for (SDL_GPUShader* s : tev_fs_)
    if (s) SDL_ReleaseGPUShader(device_, s);
  for (SDL_GPUShader* s : {tev_vs_, tev_vs_compact_full_, tev_vs_c1_, tev_vs_c2_, fullscreen_vs_, copy_fs_, color_fs_,
                           blit_fs_, sample_fs_, read_depth_fs_})
    if (s) SDL_ReleaseGPUShader(device_, s);
  for (SDL_GPUSampler* s : {linear_, nearest_})
    if (s) SDL_ReleaseGPUSampler(device_, s);
  for (SDL_GPUTexture* t : {efb_color_, efb_depth_, white_, read_color_, read_depth_})
    if (t) SDL_ReleaseGPUTexture(device_, t);
  if (vertex_buffer_) SDL_ReleaseGPUBuffer(device_, vertex_buffer_);
  if (index_buffer_) SDL_ReleaseGPUBuffer(device_, index_buffer_);
  if (transfer_) SDL_ReleaseGPUTransferBuffer(device_, transfer_);
  poll_reads(true);
  for (SDL_GPUTransferBuffer* b : read_buffers_) SDL_ReleaseGPUTransferBuffer(device_, b);
  if (window_) SDL_ReleaseWindowFromGPUDevice(device_, window_);
  SDL_DestroyGPUDevice(device_);
}

const char* Renderer::driver() const { return device_ ? SDL_GetGPUDeviceDriver(device_) : "none"; }

bool Renderer::has_precompiled_metallib() {
#ifdef OPENGP_HAVE_METALLIB
  return true;
#else
  return false;
#endif
}

u64 Renderer::live_texture_bytes() const {
  u64 bytes = 0;
  for (const auto& [handle, t] : textures_) {
    for (u32 l = 0, w = t.width, h = t.height; l < std::max(t.levels, 1u); ++l) {
      bytes += u64{w} * h * 4;
      w = std::max(1u, w / 2);
      h = std::max(1u, h / 2);
    }
  }
  return bytes;
}

SDL_GPUShader* Renderer::shader(const ShaderCode& code, bool fragment, u32 samplers, u32 uniforms) {
  SDL_GPUShaderCreateInfo info{};
  info.stage = fragment ? SDL_GPU_SHADERSTAGE_FRAGMENT : SDL_GPU_SHADERSTAGE_VERTEX;
  info.num_samplers = samplers;
  info.num_uniform_buffers = uniforms;
  if (shader_format_ == SDL_GPU_SHADERFORMAT_METALLIB && code.metallib && code.metallib_size) {
    info.format = SDL_GPU_SHADERFORMAT_METALLIB;
    info.code = code.metallib;
    info.code_size = code.metallib_size;
    info.entrypoint = "main0";  // SPIRV-Cross's name for main
    if (SDL_GPUShader* s = SDL_CreateGPUShader(device_, &info)) return s;
    // Precompiled metallib failed (e.g. OS/driver AIR mismatch); fall back to MSL source.
    if (code.msl && code.msl_size && (SDL_GetGPUShaderFormats(device_) & SDL_GPU_SHADERFORMAT_MSL)) {
      std::fprintf(stderr, "[video] metallib shader load failed (%s); falling back to MSL\n", SDL_GetError());
      shader_format_ = SDL_GPU_SHADERFORMAT_MSL;
    } else {
      return nullptr;
    }
  }
  info.format = shader_format_;
  if (shader_format_ == SDL_GPU_SHADERFORMAT_MSL) {
    info.code = code.msl;
    info.code_size = code.msl_size;
    info.entrypoint = "main0";  // SPIRV-Cross's name for main
  } else if (shader_format_ == SDL_GPU_SHADERFORMAT_DXBC) {
    info.code = code.dxbc;
    info.code_size = code.dxbc_size;
    info.entrypoint = "main";
  } else {
    info.code = reinterpret_cast<const Uint8*>(code.spirv);
    info.code_size = code.spirv_size;
    info.entrypoint = "main";
  }
  return SDL_CreateGPUShader(device_, &info);
}

std::span<const Renderer::Backend> Renderer::backends() { return kBackends; }

bool Renderer::create_device(SDL_Window* window, bool debug, const char* preferred, std::string* error) {
  // Each backend in turn, by name (unnamed, SDL would try Direct3D 12 before
  // Vulkan), until one gives a device that can draw in the window: the
  // preferred one first, then the rest in kBackends' order. Every attempt
  // offers all of this build's shader formats (SDL's own SDL_GPU_DRIVER hint
  // overrides the name), and the device says which one it takes.
  const char* forced = std::getenv("OPENGP_GPU_DRIVER");
  if (forced && !*forced) forced = nullptr;
  const char* metal_msl_env = std::getenv("OPENGP_METAL_MSL");
  const bool force_msl = metal_msl_env && *metal_msl_env && *metal_msl_env != '0';
  struct Candidate {
    const Backend* backend;
    std::string why;          // why it can't be used
    bool had_device = false;  // it gave a device, which couldn't draw in the window
  };
  std::vector<Candidate> order;
  for (const Backend& backend : kBackends)
    if (preferred && SDL_strcasecmp(preferred, backend.name) == 0) order.push_back({&backend, {}});
  for (const Backend& backend : kBackends)
    if (order.empty() || order.front().backend != &backend) order.push_back({&backend, {}});
  if (forced) std::erase_if(order, [&](const Candidate& c) { return SDL_strcasecmp(forced, c.backend->name) != 0; });

  GpuWarnings warnings;
  auto attempt = [&](Candidate& c, Accept accept) {
    device_ = create_gpu_device(*c.backend, debug, accept);
    std::string why = warnings.take();
    if (device_) {
      const SDL_GPUShaderFormat formats = SDL_GetGPUShaderFormats(device_) & kShaderFormats;
      shader_format_ = formats & SDL_GPU_SHADERFORMAT_SPIRV                        ? SDL_GPU_SHADERFORMAT_SPIRV
                       : formats & SDL_GPU_SHADERFORMAT_DXBC                       ? SDL_GPU_SHADERFORMAT_DXBC
                       : (!force_msl && (formats & SDL_GPU_SHADERFORMAT_METALLIB)) ? SDL_GPU_SHADERFORMAT_METALLIB
                                                                                   : SDL_GPU_SHADERFORMAT_MSL;
      if (!window || SDL_ClaimWindowForGPUDevice(device_, window)) return true;
      why = std::string("could not use the window: ") + SDL_GetError();
      SDL_DestroyGPUDevice(device_);
      device_ = nullptr;
      if (!c.had_device) c.why.clear();
      c.had_device = true;
    } else if (why.empty()) {
      // Nothing logged and SDL's "unsupported" error: SDL found no driver.
      why = std::strstr(SDL_GetError(), "unsupported") ? "no driver found" : SDL_GetError();
    }
    // One reason for each backend: the first, or the window's, which says more.
    if (c.why.empty()) c.why = std::move(why);
    return false;
  };

  for (Candidate& c : order)
    if (attempt(c, Accept::kHardware)) return true;
  // No GPU the usual way. Before Vulkan drawn by the CPU (Mesa's llvmpipe,
  // which most Linux systems have), a GPU whose driver isn't conformant.
  for (Candidate& c : order) {
    if (std::strcmp(c.backend->name, "vulkan") != 0) continue;
    if (attempt(c, Accept::kNonconformant)) {
      const SDL_PropertiesID device = SDL_GetGPUDeviceProperties(device_);
      std::fprintf(stderr,
                   "[video] %s (%s %s): this graphics driver doesn't claim to conform to Vulkan. OpenGP is untested "
                   "with it, and the picture may have errors.\n",
                   SDL_GetStringProperty(device, SDL_PROP_GPU_DEVICE_NAME_STRING, "Unknown GPU"),
                   SDL_GetStringProperty(device, SDL_PROP_GPU_DEVICE_DRIVER_NAME_STRING, "unknown driver"),
                   SDL_GetStringProperty(device, SDL_PROP_GPU_DEVICE_DRIVER_INFO_STRING, ""));
      return true;
    }
    if (attempt(c, Accept::kAny)) return true;
  }

  if (forced && order.empty()) {
    *error = std::string("OPENGP_GPU_DRIVER is \"") + forced + "\"; this build has ";
    for (const Backend& backend : kBackends)
      *error += std::string(&backend == kBackends ? "" : ", ") + backend.name;
    return false;
  }
  std::string tried, reasons;
  for (const Candidate& c : order) {
    tried += std::string(tried.empty() ? "" : " or ") + c.backend->title;
    reasons += std::string(reasons.empty() ? "" : ". ") + c.backend->title + ": " + c.why;
  }
  *error = forced ? std::string("could not create a GPU device with OPENGP_GPU_DRIVER=") + forced + ". " + reasons
                  : "could not create a GPU device (" + tried + " is required). " + reasons;
  return false;
}

bool Renderer::init(SDL_Window* window, u32 scale, std::string* error, const char* preferred) {
  const char* debug_env = std::getenv("OPENGP_GPU_DEBUG");
  const bool debug = debug_env && *debug_env && *debug_env != '0';
  if (const char* uber_env = std::getenv("OPENGP_TEV_UBERSHADER"); uber_env && *uber_env && *uber_env != '0')
    force_ubershader_ = true;
  if (!create_device(window, debug, preferred, error)) return false;
  if (window) {
    window_ = window;
    SDL_SetGPUSwapchainParameters(device_, window_, SDL_GPU_SWAPCHAINCOMPOSITION_SDR, SDL_GPU_PRESENTMODE_VSYNC);
  }
  set_scale(scale);
  if (!resize_efb(gx::kEfbWidth)) {
    *error = std::string("could not create the EFB: ") + SDL_GetError();
    return false;
  }
  SDL_GPUTextureCreateInfo t{};
  t.type = SDL_GPU_TEXTURETYPE_2D;
  t.format = kColorFormat;
  t.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
  t.width = t.height = 1;
  t.layer_count_or_depth = 1;
  t.num_levels = 1;
  white_ = SDL_CreateGPUTexture(device_, &t);
  if (!white_) {
    *error = std::string("could not create a texture: ") + SDL_GetError();
    return false;
  }

  tev_vs_ = shader(OPENGP_SHADER(kTevVert), false, 0, 0);
  tev_vs_compact_full_ = shader(OPENGP_SHADER(kTevVertCompactFull), false, 0, 0);
  tev_vs_c1_ = shader(OPENGP_SHADER(kTevVertC1), false, 0, 0);
  tev_vs_c2_ = shader(OPENGP_SHADER(kTevVertC2), false, 0, 0);

  const ShaderCode tev_codes[kTevShaderCount] = {
      OPENGP_SHADER(kTevFrag),       OPENGP_SHADER(kTevFragEarly),  OPENGP_SHADER(kTev1sMod),
      OPENGP_SHADER(kTev1sModAt),    OPENGP_SHADER(kTev1sModFog),   OPENGP_SHADER(kTev1sModAtFog),
      OPENGP_SHADER(kTevFast1),      OPENGP_SHADER(kTevFast1At),    OPENGP_SHADER(kTevFast1Fog),
      OPENGP_SHADER(kTevFast1AtFog), OPENGP_SHADER(kTev2sMod),      OPENGP_SHADER(kTev2sModAt),
      OPENGP_SHADER(kTev2sModFog),   OPENGP_SHADER(kTev2sModAtFog), OPENGP_SHADER(kTevFast2),
      OPENGP_SHADER(kTevFast2At),    OPENGP_SHADER(kTevFast2Fog),   OPENGP_SHADER(kTevFast2AtFog),
      OPENGP_SHADER(kTevFast3),      OPENGP_SHADER(kTevFast3At),    OPENGP_SHADER(kTevFast3Fog),
      OPENGP_SHADER(kTevFast3AtFog), OPENGP_SHADER(kTev3sLit),      OPENGP_SHADER(kTev3sLitFog),
  };
  bool shaders_ok = tev_vs_ && tev_vs_compact_full_ && tev_vs_c1_ && tev_vs_c2_;
  for (u8 i = 0; i < kTevShaderCount; ++i) {
    tev_fs_[i] = shader(tev_codes[i], true, tev_shader_samplers(i), tev_shader_uniforms(i));
    shaders_ok = shaders_ok && tev_fs_[i] != nullptr;
  }

  fullscreen_vs_ = shader(OPENGP_SHADER(kFullscreenVert), false, 0, 1);
  copy_fs_ = shader(OPENGP_SHADER(kCopyFrag), true, 1, 1);
  color_fs_ = shader(OPENGP_SHADER(kColorFrag), true, 0, 1);
  blit_fs_ = shader(OPENGP_SHADER(kBlitFrag), true, 1, 0);
  sample_fs_ = shader(OPENGP_SHADER(kSampleFrag), true, 1, 0);
  read_depth_fs_ = shader(OPENGP_SHADER(kReadDepthFrag), true, 1, 0);
  if (!shaders_ok || !fullscreen_vs_ || !copy_fs_ || !color_fs_ || !blit_fs_ || !sample_fs_ || !read_depth_fs_) {
    *error = std::string("could not create shaders: ") + SDL_GetError();
    return false;
  }

  SDL_GPUSamplerCreateInfo s{};
  s.min_filter = s.mag_filter = SDL_GPU_FILTER_LINEAR;
  s.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
  s.address_mode_u = s.address_mode_v = s.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
  linear_ = SDL_CreateGPUSampler(device_, &s);
  s.min_filter = s.mag_filter = SDL_GPU_FILTER_NEAREST;
  nearest_ = SDL_CreateGPUSampler(device_, &s);

  // Fullscreen pipelines (copies into RGBA8 textures, presenting).
  auto fullscreen_pipeline = [&](SDL_GPUShader* fs, SDL_GPUTextureFormat format) {
    SDL_GPUColorTargetDescription target{};
    target.format = format;
    SDL_GPUGraphicsPipelineCreateInfo p{};
    p.vertex_shader = fullscreen_vs_;
    p.fragment_shader = fs;
    p.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    p.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    p.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    p.target_info.color_target_descriptions = &target;
    p.target_info.num_color_targets = 1;
    return SDL_CreateGPUGraphicsPipeline(device_, &p);
  };
  copy_pipeline_ = fullscreen_pipeline(copy_fs_, kColorFormat);
  capture_pipeline_ = fullscreen_pipeline(blit_fs_, kColorFormat);
  if (window_) present_pipeline_ = fullscreen_pipeline(blit_fs_, SDL_GetGPUSwapchainTextureFormat(device_, window_));
  read_color_pipeline_ = fullscreen_pipeline(sample_fs_, kColorFormat);
  if constexpr (std::endian::native == std::endian::little)
    read_depth_pipeline_ = fullscreen_pipeline(read_depth_fs_, kColorFormat);
  else
    read_depth_pipeline_ = fullscreen_pipeline(sample_fs_, SDL_GPU_TEXTUREFORMAT_R32_FLOAT);
  if (!copy_pipeline_ || !capture_pipeline_ || (window_ && !present_pipeline_) || !read_color_pipeline_ ||
      !read_depth_pipeline_) {
    *error = std::string("could not create pipelines: ") + SDL_GetError();
    return false;
  }

  // The white texture: upload one pixel.
  SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(device_);
  SDL_GPUTransferBufferCreateInfo tb{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, 4, 0};
  SDL_GPUTransferBuffer* one = SDL_CreateGPUTransferBuffer(device_, &tb);
  std::memset(SDL_MapGPUTransferBuffer(device_, one, false), 0xFF, 4);
  SDL_UnmapGPUTransferBuffer(device_, one);
  SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
  SDL_GPUTextureTransferInfo src{one, 0, 1, 1};
  SDL_GPUTextureRegion dst{};
  dst.texture = white_;
  dst.w = dst.h = dst.d = 1;
  SDL_UploadToGPUTexture(copy, &src, &dst, false);
  SDL_EndGPUCopyPass(copy);
  SDL_SubmitGPUCommandBuffer(cmd);
  SDL_ReleaseGPUTransferBuffer(device_, one);
  return true;
}

void Renderer::set_scale(u32 scale) { requested_scale_ = std::clamp(scale, 1u, kMaxScale); }

void Renderer::set_vsync(bool vsync) {
  if (!window_) return;
  SDL_GPUPresentMode mode = SDL_GPU_PRESENTMODE_VSYNC;
  if (!vsync) {
    mode = SDL_WindowSupportsGPUPresentMode(device_, window_, SDL_GPU_PRESENTMODE_MAILBOX) ? SDL_GPU_PRESENTMODE_MAILBOX
           : SDL_WindowSupportsGPUPresentMode(device_, window_, SDL_GPU_PRESENTMODE_IMMEDIATE)
               ? SDL_GPU_PRESENTMODE_IMMEDIATE
               : SDL_GPU_PRESENTMODE_VSYNC;
  }
  SDL_SetGPUSwapchainParameters(device_, window_, SDL_GPU_SWAPCHAINCOMPOSITION_SDR, mode);
}

u32 Renderer::window_format() const {
  return window_ ? static_cast<u32>(SDL_GetGPUSwapchainTextureFormat(device_, window_)) : SDL_GPU_TEXTUREFORMAT_INVALID;
}

bool Renderer::resize_efb(u32 width) {
  // The EFB is (re)created at the internal resolution and the frame's width;
  // its contents are lost (the next frame draws them again).
  const u32 scale = requested_scale_;
  if (efb_color_ && efb_depth_ && width == efb_logical_width_ && scale == scale_) return true;
  end_pass();
  if (efb_color_) SDL_ReleaseGPUTexture(device_, efb_color_);
  if (efb_depth_) SDL_ReleaseGPUTexture(device_, efb_depth_);
  scale_ = scale;
  efb_logical_width_ = width;
  efb_width_ = width * scale_;
  efb_height_ = gx::kEfbHeight * scale_;
  SDL_GPUTextureCreateInfo t{};
  t.type = SDL_GPU_TEXTURETYPE_2D;
  t.format = kColorFormat;
  t.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
  t.width = efb_width_;
  t.height = efb_height_;
  t.layer_count_or_depth = 1;
  t.num_levels = 1;
  efb_color_ = SDL_CreateGPUTexture(device_, &t);
  t.format = kDepthFormat;
  t.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
  efb_depth_ = SDL_CreateGPUTexture(device_, &t);
  efb_initialised_ = false;
  efb_uniform_alpha_ = true;
  efb_alpha_value_ = 1.0f;
  pending_clear_color_ = false;
  pending_clear_depth_ = false;
  return efb_color_ && efb_depth_;
}

// ---- Pipelines, samplers, and TEV fast-path classification -----------------------------------

SDL_GPUGraphicsPipeline* Renderer::tev_pipeline(gx::PipelineKey key, u8 shader_idx, bool compact_vb) {
  const u64 map_key = u64{key.bits} | (u64{shader_idx} << 32) | (u64{compact_vb ? 1u : 0u} << 40);
  if (auto it = tev_pipelines_.find(map_key); it != tev_pipelines_.end()) return it->second;
  const u32 k = key.bits;

  const u32 pitch = compact_vb ? kCompactVertexSize : static_cast<u32>(sizeof(gx::Vertex));
  SDL_GPUVertexBufferDescription vb{0, pitch, SDL_GPU_VERTEXINPUTRATE_VERTEX, 0};
  SDL_GPUVertexAttribute attrs[11];
  u32 num_attrs = 0;
  SDL_GPUShader* vs = nullptr;

  if (shader_idx >= kTevMod1Base && shader_idx < kTevMod2Base) {
    vs = tev_vs_c1_;
    attrs[0] = {0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, offsetof(gx::Vertex, pos)};
    attrs[1] = {1, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, offsetof(gx::Vertex, color)};
    attrs[2] = {2, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, offsetof(gx::Vertex, tex)};
    num_attrs = 3;
  } else if (shader_idx >= kTevMod2Base) {
    vs = tev_vs_c2_;
    attrs[0] = {0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, offsetof(gx::Vertex, pos)};
    attrs[1] = {1, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, offsetof(gx::Vertex, color)};
    attrs[2] = {2, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, offsetof(gx::Vertex, color) + 4};
    attrs[3] = {3, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, offsetof(gx::Vertex, tex)};
    attrs[4] = {4, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, offsetof(gx::Vertex, tex) + 12};
    num_attrs = 5;
  } else if (compact_vb) {
    vs = tev_vs_compact_full_;
    attrs[0] = {0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, offsetof(gx::Vertex, pos)};
    attrs[1] = {1, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, offsetof(gx::Vertex, color)};
    attrs[2] = {2, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, offsetof(gx::Vertex, color) + 4};
    attrs[3] = {3, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, offsetof(gx::Vertex, tex)};
    attrs[4] = {4, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, offsetof(gx::Vertex, tex) + 12};
    num_attrs = 5;
  } else {
    vs = tev_vs_;
    attrs[0] = {0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4, offsetof(gx::Vertex, pos)};
    attrs[1] = {1, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, offsetof(gx::Vertex, color)};
    attrs[2] = {2, 0, SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, offsetof(gx::Vertex, color) + 4};
    for (u32 i = 0; i < 8; ++i)
      attrs[3 + i] = {3 + i, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, static_cast<u32>(offsetof(gx::Vertex, tex) + 12 * i)};
    num_attrs = 11;
  }

  SDL_GPUColorTargetDescription target{};
  target.format = kColorFormat;
  SDL_GPUColorTargetBlendState& b = target.blend_state;
  b.enable_blend = field(k, 0, 1);
  b.src_color_blendfactor = kSrcFactor[field(k, 1, 3)];
  b.dst_color_blendfactor = kDstFactor[field(k, 4, 3)];
  b.src_alpha_blendfactor = kSrcFactor[field(k, 7, 3)];
  b.dst_alpha_blendfactor = kDstFactor[field(k, 10, 3)];
  b.color_blend_op = field(k, 13, 1) ? SDL_GPU_BLENDOP_REVERSE_SUBTRACT : SDL_GPU_BLENDOP_ADD;
  b.alpha_blend_op = field(k, 14, 1) ? SDL_GPU_BLENDOP_REVERSE_SUBTRACT : SDL_GPU_BLENDOP_ADD;
  b.enable_color_write_mask = true;
  b.color_write_mask = (field(k, 15, 1) ? (SDL_GPU_COLORCOMPONENT_R | SDL_GPU_COLORCOMPONENT_G | SDL_GPU_COLORCOMPONENT_B) : 0) |
                       (field(k, 16, 1) ? SDL_GPU_COLORCOMPONENT_A : 0);

  SDL_GPUGraphicsPipelineCreateInfo p{};
  p.vertex_shader = vs;
  p.fragment_shader = tev_fs_[shader_idx];
  p.vertex_input_state = {&vb, 1, attrs, num_attrs};
  p.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
  p.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
  p.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;  // culled on the CPU
  p.rasterizer_state.enable_depth_clip = true;
  p.depth_stencil_state.enable_depth_test = field(k, 17, 1);
  p.depth_stencil_state.compare_op = static_cast<SDL_GPUCompareOp>(SDL_GPU_COMPAREOP_NEVER + field(k, 18, 3));
  p.depth_stencil_state.enable_depth_write = field(k, 17, 1) && field(k, 21, 1);
  p.target_info.color_target_descriptions = &target;
  p.target_info.num_color_targets = 1;
  p.target_info.depth_stencil_format = kDepthFormat;
  p.target_info.has_depth_stencil_target = true;
  SDL_GPUGraphicsPipeline* pipeline = SDL_CreateGPUGraphicsPipeline(device_, &p);
  if (!pipeline) std::fprintf(stderr, "[video] pipeline %08X (shader %u): %s\n", k, shader_idx, SDL_GetError());
  tev_pipelines_.emplace(map_key, pipeline);
  return pipeline;
}

SDL_GPUGraphicsPipeline* Renderer::clear_pipeline(bool color, bool alpha, bool depth) {
  const u32 key = u32{color} | (u32{alpha} << 1) | (u32{depth} << 2);
  if (auto it = clear_pipelines_.find(key); it != clear_pipelines_.end()) return it->second;
  SDL_GPUColorTargetDescription target{};
  target.format = kColorFormat;
  target.blend_state.enable_color_write_mask = true;
  target.blend_state.color_write_mask =
      (color ? (SDL_GPU_COLORCOMPONENT_R | SDL_GPU_COLORCOMPONENT_G | SDL_GPU_COLORCOMPONENT_B) : 0) |
      (alpha ? SDL_GPU_COLORCOMPONENT_A : 0);
  SDL_GPUGraphicsPipelineCreateInfo p{};
  p.vertex_shader = fullscreen_vs_;
  p.fragment_shader = color_fs_;
  p.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
  p.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
  p.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
  p.depth_stencil_state.enable_depth_test = depth;
  p.depth_stencil_state.enable_depth_write = depth;
  p.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_ALWAYS;
  p.target_info.color_target_descriptions = &target;
  p.target_info.num_color_targets = 1;
  p.target_info.depth_stencil_format = kDepthFormat;
  p.target_info.has_depth_stencil_target = true;
  SDL_GPUGraphicsPipeline* pipeline = SDL_CreateGPUGraphicsPipeline(device_, &p);
  clear_pipelines_.emplace(key, pipeline);
  return pipeline;
}

SDL_GPUSampler* Renderer::sampler(u32 mode0, u32 mode1, bool native_lod) {
  // Mip levels chosen as at the game's resolution: the internal resolution's
  // finer pixels would choose them log2(scale) levels lower.
  const u32 lod_scale = native_lod && field(mode0, 5, 2) != 0 ? scale_ : 1;
  const u64 key = (u64{mode0 & 0x1FFFFF} << 16) | (mode1 & 0xFFFF) | (u64{lod_scale} << 40);
  if (auto it = samplers_.find(key); it != samplers_.end()) return it->second;
  auto wrap = [](u32 w) {
    return w == 0 ? SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE
                  : w == 2 ? SDL_GPU_SAMPLERADDRESSMODE_MIRRORED_REPEAT : SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
  };
  const u32 mip = field(mode0, 5, 2);
  SDL_GPUSamplerCreateInfo s{};
  s.address_mode_u = wrap(field(mode0, 0, 2));
  s.address_mode_v = wrap(field(mode0, 2, 2));
  s.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
  s.mag_filter = field(mode0, 4, 1) ? SDL_GPU_FILTER_LINEAR : SDL_GPU_FILTER_NEAREST;
  s.min_filter = field(mode0, 7, 1) ? SDL_GPU_FILTER_LINEAR : SDL_GPU_FILTER_NEAREST;
  s.mipmap_mode = mip == 2 ? SDL_GPU_SAMPLERMIPMAPMODE_LINEAR : SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
  s.mip_lod_bias = static_cast<float>(static_cast<s8>(field(mode0, 9, 8))) / 32.0f + std::log2(static_cast<float>(lod_scale));
  if (mip == 0) {
    s.min_lod = s.max_lod = 0.0f;
  } else {
    s.min_lod = static_cast<float>(field(mode1, 0, 8)) / 16.0f;
    s.max_lod = static_cast<float>(field(mode1, 8, 8)) / 16.0f;
  }
  SDL_GPUSampler* sampler = SDL_CreateGPUSampler(device_, &s);
  samplers_.emplace(key, sampler);
  return sampler;
}

void Renderer::prepare_uniforms(const gx::Frame& f, bool& compact_verts) {
  const std::size_t n = f.uniforms.size();
  prepared_uniforms_.resize(n);
  compact_verts = !force_ubershader_;

  auto resolve_const_alpha = [](const gx::PixelUniforms& u, u32 idx, u32 ka, s32& out) -> bool {
    switch (idx) {
      case 0: out = u.colors[0][3]; return true;
      case 1: out = u.colors[1][3]; return true;
      case 2: out = u.colors[2][3]; return true;
      case 3: out = u.colors[3][3]; return true;
      case 6: out = u.konst[ka][3]; return true;
      case 7: out = 0; return true;
      default: return false;
    }
  };

  auto fill_fast = [&]<u32 Stages>(FastUniforms<Stages>& dst, const gx::PixelUniforms& u, u32 num_texgens,
                                   bool has_fog) -> bool {
    std::memset(&dst, 0, sizeof(dst));
    std::memcpy(dst.init_prev, u.colors[0], sizeof(dst.init_prev));
    for (u32 i = 0; i < 2; ++i) {
      dst.tex_info[i][0] = u.tcscale[i][0];
      dst.tex_info[i][1] = u.tcscale[i][1];
      dst.tex_info[i][2] = u.texsize[i][0];
      dst.tex_info[i][3] = u.texsize[i][1];
    }

    u32 flags = 0;
    for (u32 s = 0; s < Stages; ++s) {
      const u32 cc = u.stages[s][0];
      const u32 ac = u.stages[s][1];
      const u32 order = (u.orders[s >> 1][0] >> ((s & 1u) ? 12u : 0u)) & 0xFFFu;
      const bool tex_en = (num_texgens != 0u) && ((order & 64u) != 0u);
      const u32 tmap = field(order, 0, 3);
      const u32 tc_raw = field(order, 3, 3);
      const u32 tc_eff = tc_raw < num_texgens ? tc_raw : 0u;
      const u32 ras = field(order, 7, 3);
      const u32 ksel = u.orders[s >> 1][1];
      const u32 kc = (s & 1u) == 0u ? field(ksel, 4, 5) : field(ksel, 14, 5);
      const u32 ka = (s & 1u) == 0u ? field(ksel, 9, 5) : field(ksel, 19, 5);

      if constexpr (Stages == 1) {
        if (tex_en && (tmap != 0u || tc_eff != 0u)) return false;
        if (ras == 1u) return false;
      } else {
        if (tex_en && (tmap >= 2u || tc_eff >= 2u)) return false;
      }

      bool stage_uses_tex = false;
      bool stage_uses_ras = false;

      auto resolve_c = [&](u32 idx, bool masked, s32 k[3]) -> u32 {
        auto set_const = [&](s32 r, s32 g, s32 b) -> u32 {
          if (masked) {
            k[0] = r & 255;
            k[1] = g & 255;
            k[2] = b & 255;
          } else {
            k[0] = r;
            k[1] = g;
            k[2] = b;
          }
          return 0u;
        };
        switch (idx) {
          case 0u:
            if (s == 0u) return set_const(u.colors[0][0], u.colors[0][1], u.colors[0][2]);
            return 1u;
          case 1u:
            if (s == 0u) return set_const(u.colors[0][3], u.colors[0][3], u.colors[0][3]);
            return 4u;
          case 2u: return set_const(u.colors[1][0], u.colors[1][1], u.colors[1][2]);
          case 3u: return set_const(u.colors[1][3], u.colors[1][3], u.colors[1][3]);
          case 4u: return set_const(u.colors[2][0], u.colors[2][1], u.colors[2][2]);
          case 5u: return set_const(u.colors[2][3], u.colors[2][3], u.colors[2][3]);
          case 6u: return set_const(u.colors[3][0], u.colors[3][1], u.colors[3][2]);
          case 7u: return set_const(u.colors[3][3], u.colors[3][3], u.colors[3][3]);
          case 8u:
            if (tex_en) {
              stage_uses_tex = true;
              return 2u;
            }
            return set_const(num_texgens == 0u ? 0 : 255, num_texgens == 0u ? 0 : 255, num_texgens == 0u ? 0 : 255);
          case 9u:
            if (tex_en) {
              stage_uses_tex = true;
              return 5u;
            }
            return set_const(num_texgens == 0u ? 0 : 255, num_texgens == 0u ? 0 : 255, num_texgens == 0u ? 0 : 255);
          case 10u:
            if (ras < 2u) {
              stage_uses_ras = true;
              return 3u;
            }
            return set_const(0, 0, 0);
          case 11u:
            if (ras < 2u) {
              stage_uses_ras = true;
              return 6u;
            }
            return set_const(0, 0, 0);
          case 12u: return set_const(255, 255, 255);
          case 13u: return set_const(128, 128, 128);
          case 14u: return set_const(u.konst[kc][0], u.konst[kc][1], u.konst[kc][2]);
          default: return set_const(0, 0, 0);
        }
      };

      auto resolve_a = [&](u32 idx, bool masked, s32& k) -> u32 {
        auto set_const = [&](s32 v) -> u32 {
          k = masked ? (v & 255) : v;
          return 0u;
        };
        switch (idx) {
          case 0u:
            if (s == 0u) return set_const(u.colors[0][3]);
            return 1u;
          case 1u: return set_const(u.colors[1][3]);
          case 2u: return set_const(u.colors[2][3]);
          case 3u: return set_const(u.colors[3][3]);
          case 4u:
            if (tex_en) {
              stage_uses_tex = true;
              return 2u;
            }
            return set_const(num_texgens == 0u ? 0 : 255);
          case 5u:
            if (ras < 2u) {
              stage_uses_ras = true;
              return 3u;
            }
            return set_const(0);
          case 6u: return set_const(u.konst[ka][3]);
          default: return set_const(0);
        }
      };

      s32* kA = dst.st_k[s * 4 + 0];
      s32* kB = dst.st_k[s * 4 + 1];
      s32* kC = dst.st_k[s * 4 + 2];
      s32* kD = dst.st_k[s * 4 + 3];

      const u32 cA = resolve_c(field(cc, 12, 4), true, kA);
      const u32 cB = resolve_c(field(cc, 8, 4), true, kB);
      const u32 cC = resolve_c(field(cc, 4, 4), true, kC);
      const u32 cD = resolve_c(field(cc, 0, 4), false, kD);
      const u32 c_clamp = field(cc, 19, 1);

      const u32 aA = resolve_a(field(ac, 13, 3), true, kA[3]);
      const u32 aB = resolve_a(field(ac, 10, 3), true, kB[3]);
      const u32 aC = resolve_a(field(ac, 7, 3), true, kC[3]);
      const u32 aD = resolve_a(field(ac, 4, 3), false, kD[3]);
      const u32 a_clamp = field(ac, 19, 1);

      auto is_zero3 = [](u32 sel, const s32 k[3]) { return sel == 0u && k[0] == 0 && k[1] == 0 && k[2] == 0; };
      auto is_zero1 = [](u32 sel, s32 k) { return sel == 0u && k == 0; };

      u32 c_fast = 0;
      if (is_zero3(cA, kA) && (is_zero3(cB, kB) || is_zero3(cC, kC))) c_fast = 1;
      else if (is_zero3(cA, kA) && is_zero3(cD, kD)) c_fast = 2;
      else if (is_zero3(cA, kA)) c_fast = 3;

      u32 a_fast = 0;
      if (is_zero1(aA, kA[3]) && (is_zero1(aB, kB[3]) || is_zero1(aC, kC[3]))) a_fast = 1;
      else if (is_zero1(aA, kA[3]) && is_zero1(aD, kD[3])) a_fast = 2;
      else if (is_zero1(aA, kA[3])) a_fast = 3;

      dst.st_cfg[s][0] = cA | (cB << 3) | (cC << 6) | (cD << 9) | (c_clamp << 12) | (aA << 13) | (aB << 16) |
                         (aC << 19) | (aD << 22) | (a_clamp << 25) | (c_fast << 26) | (a_fast << 28);
      u32 cfg_y = 0;
      if (stage_uses_tex) {
        cfg_y |= 1u | (tmap << 1) | (tc_eff << 2);
        flags |= (tc_eff == 0u ? 1u : 2u);
      }
      if (stage_uses_ras) {
        if (ras == 0u) flags |= 4u;
        else {
          flags |= 8u;
          cfg_y |= 16u;
        }
      }
      dst.st_cfg[s][1] = cfg_y;
    }

    const u32 dst_alpha = u.misc2[0] != 0u ? (0x100u | (u.misc2[0] & 0xFFu)) : 0u;
    dst.misc_fast[0] = flags | (dst_alpha << 8);
    dst.misc_fast[1] = u.misc[1];
    dst.misc_fast[2] = u.misc[2];
    dst.misc_fast[3] = u.misc[3];
    dst.alpha_ref[0] = u.alpha_ref[0];
    dst.alpha_ref[1] = u.alpha_ref[1];
    if (has_fog) {
      std::memcpy(dst.fog_color, u.fog_color, sizeof(dst.fog_color));
      std::memcpy(dst.fog_i, u.fog_i, sizeof(dst.fog_i));
      std::memcpy(dst.fog_f, u.fog_f, sizeof(dst.fog_f));
      std::memcpy(dst.fog_range, u.fog_range, sizeof(dst.fog_range));
    }
    return true;
  };

  for (std::size_t i = 0; i < n; ++i) {
    const gx::PixelUniforms& u = f.uniforms[i];
    PreparedUniform& p = prepared_uniforms_[i];
    p.shader_no_early = kTevFull;
    p.shader_early = kTevFullEarly;
    p.uniform_size = 0;

    const u32 num_texgens = field(u.misc[0], 0, 4);
    if (num_texgens > 2u) compact_verts = false;
    if (force_ubershader_) continue;

    const u32 num_stages = field(u.misc[0], 10, 4) + 1u;
    if (num_stages > 3u) continue;
    if ((u.misc2[3] & 16u) != 0u || u.misc2[1] != 0u || u.misc2[2] != 0u) continue;  // logic ops / rgba6 / dither

    bool eligible = true;
    for (u32 s = 0; s < num_stages; ++s) {
      if (u.stages[s][2] != 0u) {  // indirect texturing
        eligible = false;
        break;
      }
      const u32 cc = u.stages[s][0];
      const u32 ac = u.stages[s][1];
      // Require bias == 0, op == 0, scale == 0, dest == r0 for both color and alpha.
      if (((cc >> 16) & 0xF7u) != 0u || ((ac >> 16) & 0xF7u) != 0u) {
        eligible = false;
        break;
      }
      const u32 order = (u.orders[s >> 1][0] >> ((s & 1u) ? 12u : 0u)) & 0xFFFu;
      const bool tex_en = (num_texgens != 0u) && ((order & 64u) != 0u);
      const u32 ras = field(order, 7, 3);
      if (tex_en && !is_identity_swap(u, field(ac, 2, 2))) {
        eligible = false;
        break;
      }
      if (ras < 2u && !is_identity_swap(u, field(ac, 0, 2))) {
        eligible = false;
        break;
      }
    }
    if (!eligible) continue;

    const bool has_at = u.misc[1] != 0u;
    const bool has_fog = field(u.misc[2], 21, 3) != 0u;
    const u8 variant_off = static_cast<u8>((has_at ? 1u : 0u) | (has_fog ? 2u : 0u));

    // Try ultra-fast 1-stage modulate (tex0 * ras0 or ras0 * tex0).
    if (num_stages == 1u && num_texgens >= 1u &&
        (!has_at || (u.alpha_ref[0] >= 0 && u.alpha_ref[0] <= 255 && u.alpha_ref[1] >= 0 && u.alpha_ref[1] <= 255))) {
      const u32 cc = u.stages[0][0];
      const u32 ac = u.stages[0][1];
      const u32 order = u.orders[0][0] & 0xFFFu;
      const bool tex_en = (order & 64u) != 0u;
      const u32 tmap = field(order, 0, 3);
      const u32 tc_raw = field(order, 3, 3);
      const u32 tc_eff = tc_raw < num_texgens ? tc_raw : 0u;
      const u32 ras = field(order, 7, 3);
      const u32 cA = field(cc, 12, 4), cB = field(cc, 8, 4), cC = field(cc, 4, 4), cD = field(cc, 0, 4);
      const bool mod_ras_tex = (cA == 15u && cD == 15u && cB == 10u && cC == 8u);
      const bool mod_tex_ras = (cA == 15u && cD == 15u && cB == 8u && cC == 10u);

      if (tex_en && tmap == 0u && tc_eff == 0u && ras == 0u && (mod_ras_tex || mod_tex_ras)) {
        const u32 aA = field(ac, 13, 3), aB = field(ac, 10, 3), aC = field(ac, 7, 3), aD = field(ac, 4, 3);
        const u32 a_clamp = field(ac, 19, 1);
        const u32 ka = field(u.orders[0][1], 9, 5);
        u32 amode = 0xFF;
        s32 ak = 0;
        if (aA == 7u && (aB == 7u || aC == 7u)) {
          if (aD == 5u) amode = 1u;
          else if (aD == 4u) amode = 2u;
          else if (resolve_const_alpha(u, aD, ka, ak)) {
            ak = a_clamp ? std::clamp(ak, 0, 255) : std::clamp(ak, -1024, 1023);
            amode = 0u;
          }
        } else if (aA == 7u && aD == 7u) {
          if (aB == 5u && aC == 4u) amode = 4u;
          else if (aB == 4u && aC == 5u) amode = 5u;
          else if (aC == 4u && resolve_const_alpha(u, aB, ka, ak)) {
            ak &= 255;
            amode = 3u;
          }
        }
        if (amode != 0xFF) {
          Mod1Uniforms& m = p.data.mod1;
          m.tex_info[0] = u.tcscale[0][0];
          m.tex_info[1] = u.tcscale[0][1];
          m.tex_info[2] = u.texsize[0][0];
          m.tex_info[3] = u.texsize[0][1];
          const u32 dst_alpha = u.misc2[0] != 0u ? (0x100u | (u.misc2[0] & 0xFFu)) : 0u;
          m.params[0] = (mod_tex_ras ? 1u : 0u) | (amode << 1) | (dst_alpha << 8);
          m.params[1] = static_cast<u32>(ak);
          m.params[2] = u.misc[1];
          m.params[3] = static_cast<u32>(u.alpha_ref[0] & 255) | (static_cast<u32>(u.alpha_ref[1] & 255) << 8);
          if (has_fog) {
            std::memcpy(m.fog_color, u.fog_color, sizeof(m.fog_color));
            std::memcpy(m.fog_i, u.fog_i, sizeof(m.fog_i));
            std::memcpy(m.fog_f, u.fog_f, sizeof(m.fog_f));
            std::memcpy(m.fog_range, u.fog_range, sizeof(m.fog_range));
            m.fog_misc[0] = u.misc[2];
            m.fog_misc[1] = u.misc[3];
            m.fog_misc[2] = m.fog_misc[3] = 0;
          }
          const u8 sidx = static_cast<u8>(kTevMod1Base + variant_off);
          p.shader_no_early = sidx;
          p.shader_early = has_at ? kTevFullEarly : sidx;
          p.uniform_size = static_cast<u16>(has_fog ? sizeof(Mod1Uniforms) : offsetof(Mod1Uniforms, fog_color));
          continue;
        }
      }
    }

    // Try ultra-fast 2-stage dual-texture modulate: st0 = ras0 * texA, st1 = prev * texB.
    if (num_stages == 2u && num_texgens >= 1u &&
        (!has_at || (u.alpha_ref[0] >= 0 && u.alpha_ref[0] <= 255 && u.alpha_ref[1] >= 0 && u.alpha_ref[1] <= 255))) {
      const u32 cc0 = u.stages[0][0], ac0 = u.stages[0][1];
      const u32 cc1 = u.stages[1][0], ac1 = u.stages[1][1];
      const u32 ord0 = u.orders[0][0] & 0xFFFu;
      const u32 ord1 = (u.orders[0][0] >> 12) & 0xFFFu;
      const bool tex0_en = (ord0 & 64u) != 0u, tex1_en = (ord1 & 64u) != 0u;
      const u32 map0 = field(ord0, 0, 3), map1 = field(ord1, 0, 3);
      const u32 tc0_raw = field(ord0, 3, 3), tc1_raw = field(ord1, 3, 3);
      const u32 tc0 = tc0_raw < num_texgens ? tc0_raw : 0u;
      const u32 tc1 = tc1_raw < num_texgens ? tc1_raw : 0u;
      const u32 ras0_sel = field(ord0, 7, 3);
      const bool mod0_rt = field(cc0, 12, 4) == 15u && field(cc0, 0, 4) == 15u && field(cc0, 8, 4) == 10u && field(cc0, 4, 4) == 8u;
      const bool mod0_tr = field(cc0, 12, 4) == 15u && field(cc0, 0, 4) == 15u && field(cc0, 8, 4) == 8u && field(cc0, 4, 4) == 10u;
      const bool mod1_pt = field(cc1, 12, 4) == 15u && field(cc1, 0, 4) == 15u && field(cc1, 8, 4) == 0u && field(cc1, 4, 4) == 8u;
      const bool mod1_tp = field(cc1, 12, 4) == 15u && field(cc1, 0, 4) == 15u && field(cc1, 8, 4) == 8u && field(cc1, 4, 4) == 0u;

      if (tex0_en && tex1_en && map0 < 2u && map1 < 2u && tc0 < 2u && tc1 < 2u && ras0_sel == 0u &&
          (mod0_rt || mod0_tr) && (mod1_pt || mod1_tp)) {
        const u32 a0A = field(ac0, 13, 3), a0B = field(ac0, 10, 3), a0C = field(ac0, 7, 3), a0D = field(ac0, 4, 3);
        const u32 a1A = field(ac1, 13, 3), a1B = field(ac1, 10, 3), a1C = field(ac1, 7, 3), a1D = field(ac1, 4, 3);
        const u32 ka0 = field(u.orders[0][1], 9, 5);
        u32 a1mode = 0xFF;
        if (a1A == 7u && (a1B == 7u || a1C == 7u) && a1D == 0u) a1mode = 0u;
        else if (a1A == 7u && a1D == 7u && a1B == 0u && a1C == 4u) a1mode = 1u;
        else if (a1A == 7u && a1D == 7u && a1B == 4u && a1C == 0u) a1mode = 2u;

        u32 amode = 0xFF;
        s32 ak = 0;
        if (a1mode != 0xFF) {
          if (a0A == 7u && (a0B == 7u || a0C == 7u)) {
            if (a0D == 5u) amode = 1u;
            else if (a0D == 4u) amode = 2u;
            else if (resolve_const_alpha(u, a0D, ka0, ak)) {
              ak = field(ac0, 19, 1) ? std::clamp(ak, 0, 255) : std::clamp(ak, -1024, 1023);
              if (a1mode == 0u) ak = field(ac1, 19, 1) ? std::clamp(ak, 0, 255) : std::clamp(ak, -1024, 1023);
              amode = 0u;
            }
          } else if (a0A == 7u && a0D == 7u) {
            if (a0B == 5u && a0C == 4u) amode = 4u;
            else if (a0B == 4u && a0C == 5u) amode = 5u;
            else if (a0C == 4u && resolve_const_alpha(u, a0B, ka0, ak)) {
              ak &= 255;
              amode = 3u;
            }
          }
        }
        if (amode != 0xFF) {
          Mod2Uniforms& m = p.data.mod2;
          for (u32 k = 0; k < 2; ++k) {
            m.tex_info[k][0] = u.tcscale[k][0];
            m.tex_info[k][1] = u.tcscale[k][1];
            m.tex_info[k][2] = u.texsize[k][0];
            m.tex_info[k][3] = u.texsize[k][1];
          }
          const u32 dst_alpha = u.misc2[0] != 0u ? (0x100u | (u.misc2[0] & 0xFFu)) : 0u;
          const u32 use_uv1 = (tc0 == 1u || tc1 == 1u) ? 1u : 0u;
          m.params[0] = (mod0_tr ? 1u : 0u) | (amode << 1) | ((mod1_tp ? 1u : 0u) << 4) | (a1mode << 5) |
                        (dst_alpha << 8) | (map0 << 17) | (tc0 << 18) | (map1 << 19) | (tc1 << 20) | (use_uv1 << 24);
          m.params[1] = static_cast<u32>(ak);
          m.params[2] = u.misc[1];
          m.params[3] = static_cast<u32>(u.alpha_ref[0] & 255) | (static_cast<u32>(u.alpha_ref[1] & 255) << 8);
          if (has_fog) {
            std::memcpy(m.fog_color, u.fog_color, sizeof(m.fog_color));
            std::memcpy(m.fog_i, u.fog_i, sizeof(m.fog_i));
            std::memcpy(m.fog_f, u.fog_f, sizeof(m.fog_f));
            std::memcpy(m.fog_range, u.fog_range, sizeof(m.fog_range));
            m.fog_misc[0] = u.misc[2];
            m.fog_misc[1] = u.misc[3];
            m.fog_misc[2] = m.fog_misc[3] = 0;
          }
          const u8 sidx = static_cast<u8>(kTevMod2Base + variant_off);
          p.shader_no_early = sidx;
          p.shader_early = has_at ? kTevFullEarly : sidx;
          p.uniform_size = static_cast<u16>(has_fog ? sizeof(Mod2Uniforms) : offsetof(Mod2Uniforms, fog_color));
          continue;
        }
      }
    }

    // Try ultra-fast 3-stage lit shader (no alpha test):
    //   stage 0: lerp(kA0, tex0, kC0), alpha 0
    //   mode 0 (env add):    rgb = clamp(tex1 + rgb0 * ras0, 0, 255), a = lerp(lerp(kA1, 0, ras0.a), tex1.a, tex1.a)
    //   mode 1 (specular):   rgb = clamp(rgb0 * ras0 + kSpec * ras1, 0, 255), a = lerp(kA1, 0, ras0.a)
    //   mode 2 (lightmap):   rgb = (rgb0 * ras0) * tex1, a = lerp(kA1, 0, ras0.a)
    if (num_stages == 3u && !has_at && num_texgens >= 1u) {
      auto resolve_const_rgb = [](const gx::PixelUniforms& pu, u32 idx, u32 kc, bool allow_r0, s32 out[3]) -> bool {
        auto set3 = [&](s32 r, s32 g, s32 b) {
          out[0] = r & 255;
          out[1] = g & 255;
          out[2] = b & 255;
          return true;
        };
        switch (idx) {
          case 0u: return allow_r0 && set3(pu.colors[0][0], pu.colors[0][1], pu.colors[0][2]);
          case 1u: return allow_r0 && set3(pu.colors[0][3], pu.colors[0][3], pu.colors[0][3]);
          case 2u: return set3(pu.colors[1][0], pu.colors[1][1], pu.colors[1][2]);
          case 3u: return set3(pu.colors[1][3], pu.colors[1][3], pu.colors[1][3]);
          case 4u: return set3(pu.colors[2][0], pu.colors[2][1], pu.colors[2][2]);
          case 5u: return set3(pu.colors[2][3], pu.colors[2][3], pu.colors[2][3]);
          case 6u: return set3(pu.colors[3][0], pu.colors[3][1], pu.colors[3][2]);
          case 7u: return set3(pu.colors[3][3], pu.colors[3][3], pu.colors[3][3]);
          case 12u: return set3(255, 255, 255);
          case 13u: return set3(128, 128, 128);
          case 14u: return set3(pu.konst[kc][0], pu.konst[kc][1], pu.konst[kc][2]);
          case 15u: return set3(0, 0, 0);
          default: return false;
        }
      };

      const u32 cc0 = u.stages[0][0], ac0 = u.stages[0][1];
      const u32 cc1 = u.stages[1][0], ac1 = u.stages[1][1];
      const u32 cc2 = u.stages[2][0], ac2 = u.stages[2][1];
      const u32 ord0 = u.orders[0][0] & 0xFFFu;
      const u32 ord1 = (u.orders[0][0] >> 12) & 0xFFFu;
      const u32 ord2 = u.orders[1][0] & 0xFFFu;
      const bool t0_en = (ord0 & 64u) != 0u, t1_en = (ord1 & 64u) != 0u, t2_en = (ord2 & 64u) != 0u;
      const u32 tc0 = field(ord0, 3, 3) < num_texgens ? field(ord0, 3, 3) : 0u;
      const u32 tc2 = field(ord2, 3, 3) < num_texgens ? field(ord2, 3, 3) : 0u;
      const u32 kc0 = field(u.orders[0][1], 4, 5);
      const u32 ka1 = field(u.orders[0][1], 19, 5);
      const u32 kc2 = field(u.orders[1][1], 4, 5);
      const u32 ka2 = field(u.orders[1][1], 9, 5);

      s32 kA0[3] = {}, kC0[3] = {}, kSpec[3] = {};
      s32 kA1 = 0;
      const bool st0_ok = t0_en && field(ord0, 0, 3) == 0u && tc0 < 2u && field(cc0, 19, 1) == 1u &&
                          field(cc0, 8, 4) == 8u && field(cc0, 0, 4) == 15u &&
                          resolve_const_rgb(u, field(cc0, 12, 4), kc0, true, kA0) &&
                          resolve_const_rgb(u, field(cc0, 4, 4), kc0, true, kC0) &&
                          field(ac0, 13, 3) == 7u && field(ac0, 10, 3) == 7u && field(ac0, 7, 3) == 7u &&
                          field(ac0, 4, 3) == 7u;
      if (st0_ok && !t1_en && field(ord1, 7, 3) == 0u) {
        u32 mode = 0xFF;
        // Mode 0: st1 pass prev / a=lerp(kA1,0,ras0.a); st2 C=prev*ras0+tex1 / a=lerp(prev.a,tex1.a,tex1.a)
        const bool st1_pass_c = field(cc1, 12, 4) == 15u && field(cc1, 8, 4) == 15u && field(cc1, 4, 4) == 15u &&
                                field(cc1, 0, 4) == 0u;
        const bool st1_mod_c = field(cc1, 12, 4) == 15u && field(cc1, 8, 4) == 0u && field(cc1, 4, 4) == 10u &&
                               field(cc1, 0, 4) == 15u;
        const bool st1_a_lerp = field(ac1, 10, 3) == 7u && field(ac1, 7, 3) == 5u && field(ac1, 4, 3) == 7u &&
                                field(ac1, 19, 1) == 1u && field(ac1, 13, 3) != 0u &&
                                resolve_const_alpha(u, field(ac1, 13, 3), ka1, kA1);

        if (st1_pass_c && st1_a_lerp && t2_en && field(ord2, 0, 3) == 1u && tc2 < 2u && field(ord2, 7, 3) == 0u &&
            field(cc2, 12, 4) == 15u && field(cc2, 8, 4) == 0u && field(cc2, 4, 4) == 10u && field(cc2, 0, 4) == 8u &&
            field(cc2, 19, 1) == 1u && field(ac2, 13, 3) == 0u && field(ac2, 10, 3) == 4u && field(ac2, 7, 3) == 4u &&
            field(ac2, 4, 3) == 7u && field(ac2, 19, 1) == 1u) {
          mode = 0u;
        } else if (st1_mod_c && st1_a_lerp && !t2_en && field(ord2, 7, 3) == 1u && field(cc2, 12, 4) == 15u &&
                   field(cc2, 4, 4) == 10u && field(cc2, 0, 4) == 0u && field(cc2, 19, 1) == 1u &&
                   resolve_const_rgb(u, field(cc2, 8, 4), kc2, false, kSpec) && field(ac2, 13, 3) == 7u &&
                   field(ac2, 10, 3) == 7u && field(ac2, 7, 3) == 7u && field(ac2, 4, 3) == 0u) {
          mode = 1u;
        } else if (st1_mod_c && field(ac1, 13, 3) == 7u && field(ac1, 10, 3) == 7u && field(ac1, 7, 3) == 7u &&
                   field(ac1, 4, 3) == 0u && t2_en && field(ord2, 0, 3) == 1u && tc2 < 2u && field(ord2, 7, 3) == 0u &&
                   field(cc2, 12, 4) == 15u && field(cc2, 8, 4) == 0u && field(cc2, 4, 4) == 8u &&
                   field(cc2, 0, 4) == 15u && field(ac2, 10, 3) == 7u && field(ac2, 7, 3) == 5u &&
                   field(ac2, 4, 3) == 7u && field(ac2, 19, 1) == 1u && field(ac2, 13, 3) != 0u &&
                   resolve_const_alpha(u, field(ac2, 13, 3), ka2, kA1)) {
          mode = 2u;
        }

        if (mode != 0xFF) {
          Lit3Uniforms& m = p.data.lit3;
          for (u32 k = 0; k < 2; ++k) {
            m.tex_info[k][0] = u.tcscale[k][0];
            m.tex_info[k][1] = u.tcscale[k][1];
            m.tex_info[k][2] = u.texsize[k][0];
            m.tex_info[k][3] = u.texsize[k][1];
          }
          m.k0_a[0] = kA0[0];
          m.k0_a[1] = kA0[1];
          m.k0_a[2] = kA0[2];
          m.k0_a[3] = kA1 & 255;
          m.k0_c[0] = kC0[0] + (kC0[0] >> 7);
          m.k0_c[1] = kC0[1] + (kC0[1] >> 7);
          m.k0_c[2] = kC0[2] + (kC0[2] >> 7);
          m.k0_c[3] = 0;
          m.k_spec[0] = kSpec[0];
          m.k_spec[1] = kSpec[1];
          m.k_spec[2] = kSpec[2];
          m.k_spec[3] = 0;
          const u32 dst_alpha = u.misc2[0] != 0u ? (0x100u | (u.misc2[0] & 0xFFu)) : 0u;
          const u32 use_uv1 = (tc0 == 1u || (mode != 1u && tc2 == 1u)) ? 1u : 0u;
          m.params[0] = mode | (tc0 << 2) | (tc2 << 3) | (use_uv1 << 4) | (dst_alpha << 8);
          m.params[1] = u.misc[2];
          m.params[2] = u.misc[3];
          m.params[3] = 0;
          if (has_fog) {
            std::memcpy(m.fog_color, u.fog_color, sizeof(m.fog_color));
            std::memcpy(m.fog_i, u.fog_i, sizeof(m.fog_i));
            std::memcpy(m.fog_f, u.fog_f, sizeof(m.fog_f));
            std::memcpy(m.fog_range, u.fog_range, sizeof(m.fog_range));
          }
          const u8 sidx = static_cast<u8>(kTevLit3Base + (has_fog ? 1u : 0u));
          p.shader_no_early = sidx;
          p.shader_early = sidx;
          p.uniform_size = static_cast<u16>(has_fog ? sizeof(Lit3Uniforms) : offsetof(Lit3Uniforms, fog_color));
          continue;
        }
      }
    }

    // General CPU-folded 1, 2, or 3-stage fast path.
    bool ok = false;
    u8 base = 0;
    u16 usize = 0;
    if (num_stages == 1u) {
      ok = fill_fast.template operator()<1>(p.data.fast1, u, num_texgens, has_fog);
      base = kTevFast1Base;
      usize = static_cast<u16>(has_fog ? sizeof(FastUniforms<1>) : offsetof(FastUniforms<1>, fog_color));
    } else if (num_stages == 2u) {
      ok = fill_fast.template operator()<2>(p.data.fast2, u, num_texgens, has_fog);
      base = kTevFast2Base;
      usize = static_cast<u16>(has_fog ? sizeof(FastUniforms<2>) : offsetof(FastUniforms<2>, fog_color));
    } else {
      ok = fill_fast.template operator()<3>(p.data.fast3, u, num_texgens, has_fog);
      base = kTevFast3Base;
      usize = static_cast<u16>(has_fog ? sizeof(FastUniforms<3>) : offsetof(FastUniforms<3>, fog_color));
    }
    if (ok) {
      const u8 sidx = static_cast<u8>(base + variant_off);
      p.shader_no_early = sidx;
      p.shader_early = has_at ? kTevFullEarly : sidx;
      p.uniform_size = usize;
    }
  }
}

// ---- Rendering -------------------------------------------------------------------------------

bool Renderer::grow_buffer(SDL_GPUBuffer*& buffer, u32& capacity, u32 needed, u32 usage) {
  if (needed <= capacity && buffer) return true;
  if (buffer) SDL_ReleaseGPUBuffer(device_, buffer);
  const u32 size = std::max(needed, capacity * 2);
  SDL_GPUBufferCreateInfo info{usage, size, 0};
  buffer = SDL_CreateGPUBuffer(device_, &info);
  capacity = buffer ? size : 0;  // tried again with the next frame
  return buffer != nullptr;
}

bool Renderer::upload(SDL_GPUCommandBuffer* cmd, const gx::Frame& f, bool compact_verts) {
  const u32 vstride = compact_verts ? kCompactVertexSize : static_cast<u32>(sizeof(gx::Vertex));
  const u32 vbytes = static_cast<u32>(f.vertices.size() * vstride);
  const u32 ibytes = static_cast<u32>(f.indices.size() * sizeof(u32));
  const u32 tbytes = static_cast<u32>(f.texels.size());
  const u32 cbytes = static_cast<u32>(carried_texels_.size());
  const u32 total = vbytes + ibytes + tbytes + cbytes;
  if (total == 0) return true;

  if (total > transfer_capacity_) {
    if (transfer_) SDL_ReleaseGPUTransferBuffer(device_, transfer_);
    poll_reads(true);
    const u32 size = std::max(total, transfer_capacity_ * 2);
    SDL_GPUTransferBufferCreateInfo info{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, size, 0};
    transfer_ = SDL_CreateGPUTransferBuffer(device_, &info);
    transfer_capacity_ = transfer_ ? size : 0;  // tried again with the next frame
    if (!transfer_) return false;
  }
  if (vbytes && !grow_buffer(vertex_buffer_, vertex_capacity_, vbytes, SDL_GPU_BUFFERUSAGE_VERTEX)) return false;
  if (ibytes && !grow_buffer(index_buffer_, index_capacity_, ibytes, SDL_GPU_BUFFERUSAGE_INDEX)) return false;

  auto* dst = static_cast<u8*>(SDL_MapGPUTransferBuffer(device_, transfer_, true));
  if (!dst) return false;
  if (vbytes) {
    if (compact_verts) {
      const auto* src = reinterpret_cast<const u8*>(f.vertices.data());
      u8* out = dst;
      for (std::size_t i = 0, n = f.vertices.size(); i < n; ++i, src += sizeof(gx::Vertex), out += kCompactVertexSize)
        std::memcpy(out, src, kCompactVertexSize);
    } else {
      std::memcpy(dst, f.vertices.data(), vbytes);
    }
  }
  if (ibytes) std::memcpy(dst + vbytes, f.indices.data(), ibytes);
  if (tbytes) std::memcpy(dst + vbytes + ibytes, f.texels.data(), tbytes);
  if (cbytes) std::memcpy(dst + vbytes + ibytes + tbytes, carried_texels_.data(), cbytes);
  SDL_UnmapGPUTransferBuffer(device_, transfer_);

  SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
  if (vbytes) {
    SDL_GPUTransferBufferLocation src{transfer_, 0};
    SDL_GPUBufferRegion region{vertex_buffer_, 0, vbytes};
    SDL_UploadToGPUBuffer(copy, &src, &region, true);
  }
  if (ibytes) {
    SDL_GPUTransferBufferLocation src{transfer_, vbytes};
    SDL_GPUBufferRegion region{index_buffer_, 0, ibytes};
    SDL_UploadToGPUBuffer(copy, &src, &region, true);
  }
  // Textures carried from frames that could not be drawn first (their
  // texels follow this frame's), then this frame's.
  const auto make_texture = [&](const gx::TextureUpload& up, u32 texels_at) {
    SDL_GPUTexture* tex = pooled_texture(up.width, up.height, up.levels);
    const bool reused = tex != nullptr;
    if (!tex) {
      SDL_GPUTextureCreateInfo t{};
      t.type = SDL_GPU_TEXTURETYPE_2D;
      t.format = kColorFormat;
      t.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
      t.width = up.width;
      t.height = up.height;
      t.layer_count_or_depth = 1;
      t.num_levels = up.levels;
      tex = SDL_CreateGPUTexture(device_, &t);
    }
    if (!tex) return;
    u32 offset = texels_at + static_cast<u32>(up.offset);
    for (u32 l = 0, w = up.width, h = up.height; l < up.levels; ++l) {
      SDL_GPUTextureTransferInfo src{transfer_, offset, w, h};
      SDL_GPUTextureRegion region{};
      region.texture = tex;
      region.mip_level = l;
      region.w = w;
      region.h = h;
      region.d = 1;
      // A reused texture gets new memory if the GPU might still be reading
      // it (cycle, with the first level only: cycling replaces all of them).
      SDL_UploadToGPUTexture(copy, &src, &region, reused && l == 0);
      offset += w * h * 4;
      w = std::max(1u, w / 2);
      h = std::max(1u, h / 2);
    }
    textures_[up.handle] = {tex, up.width, up.height, up.levels, true};
  };
  for (const gx::TextureUpload& up : carried_uploads_) make_texture(up, vbytes + ibytes + tbytes);
  for (const gx::TextureUpload& up : f.uploads) make_texture(up, vbytes + ibytes);
  carried_uploads_.clear();
  carried_texels_.clear();
  SDL_EndGPUCopyPass(copy);
  return true;
}

void Renderer::begin_efb(SDL_GPUCommandBuffer* cmd) {
  if (pass_ && pass_is_efb_) return;
  end_pass();
  SDL_GPUColorTargetInfo color{};
  color.texture = efb_color_;
  if (pending_clear_color_) {
    color.load_op = SDL_GPU_LOADOP_CLEAR;
    color.clear_color = {pending_clear_rgba_[0], pending_clear_rgba_[1], pending_clear_rgba_[2], pending_clear_rgba_[3]};
    pending_clear_color_ = false;
  } else if (!efb_initialised_) {
    color.load_op = SDL_GPU_LOADOP_CLEAR;
    color.clear_color = {0, 0, 0, 1};
  } else {
    color.load_op = SDL_GPU_LOADOP_LOAD;
  }
  color.store_op = SDL_GPU_STOREOP_STORE;

  SDL_GPUDepthStencilTargetInfo depth{};
  depth.texture = efb_depth_;
  if (pending_clear_depth_) {
    depth.load_op = SDL_GPU_LOADOP_CLEAR;
    depth.clear_depth = pending_clear_z_;
    pending_clear_depth_ = false;
  } else if (!efb_initialised_) {
    depth.load_op = SDL_GPU_LOADOP_CLEAR;
    depth.clear_depth = 1.0f;
  } else {
    depth.load_op = SDL_GPU_LOADOP_LOAD;
  }
  depth.store_op = SDL_GPU_STOREOP_STORE;
  depth.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
  depth.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;

  efb_initialised_ = true;
  pass_ = SDL_BeginGPURenderPass(cmd, &color, 1, &depth);
  pass_is_efb_ = true;
  bound_pipeline_ = nullptr;
  vertices_bound_ = false;
  pushed_uniforms_ = ~0u;
  pushed_shader_ = 0xFF;
  bound_scissor_valid_ = false;
  bound_samplers_count_ = 0;
  SDL_GPUViewport vp{0, 0, static_cast<float>(efb_width_), static_cast<float>(efb_height_), 0.0f, 1.0f};
  SDL_SetGPUViewport(pass_, &vp);
  const float host[4] = {static_cast<float>(scale_), static_cast<float>((efb_logical_width_ - gx::kEfbWidth) / 2), 0, 0};
  SDL_PushGPUFragmentUniformData(cmd, 1, host, sizeof(host));
}

void Renderer::flush_pending_clear(SDL_GPUCommandBuffer* cmd) {
  if (pending_clear_color_ || pending_clear_depth_) {
    begin_efb(cmd);
    end_pass();
  }
}

void Renderer::end_pass() {
  if (pass_) SDL_EndGPURenderPass(pass_);
  pass_ = nullptr;
  pass_is_efb_ = false;
}

void Renderer::bump_state_epoch() {
  if (++state_epoch_ == 0) {
    for (ResolvedState& rs : resolved_states_) rs.epoch = 0;
    state_epoch_ = 1;
  }
}

void Renderer::draw(const gx::Frame& f, const gx::DrawCmd& d, bool compact_verts) {
  const gx::DrawState& s = f.states[d.state];
  ResolvedState& rs = resolved_states_[d.state];
  if (rs.epoch != state_epoch_) {
    const PreparedUniform& pu = prepared_uniforms_[s.uniforms];
    const bool early = field(s.pipeline.bits, 22, 1) != 0u;
    rs.sidx = early ? pu.shader_early : pu.shader_no_early;
    rs.pipeline = tev_pipeline(s.pipeline, rs.sidx, compact_verts);
    rs.num_samplers = static_cast<u8>(tev_shader_samplers(rs.sidx));
    for (u32 i = 0; i < rs.num_samplers; ++i) {
      const gx::TextureBinding& t = s.textures[i];
      SDL_GPUTexture* tex = white_;
      SDL_GPUSampler* smp = linear_;
      if (t.texture) {
        if (auto it = textures_.find(t.texture); it != textures_.end() && it->second.texture) {
          tex = it->second.texture;
          smp = sampler(t.mode0, t.mode1, t.native_lod);
          if (!smp) smp = linear_;
        }
      }
      rs.textures[i] = tex;
      rs.samplers[i] = smp;
    }
    rs.epoch = state_epoch_;
  }
  if (!rs.pipeline) return;
  if (rs.pipeline != bound_pipeline_) {
    SDL_BindGPUGraphicsPipeline(pass_, rs.pipeline);
    bound_pipeline_ = rs.pipeline;
  }
  // SDL's Direct3D 12 backend (3.4) takes the vertex stride from the pipeline
  // of the first draw after the vertex buffer is bound, and keeps it for the
  // rest of the pass. A clear (no vertex input, stride 0) drawing first would
  // collapse every later draw to one vertex, so the buffers are bound here,
  // after a TEV pipeline, rather than when the pass begins. Reported as
  // https://github.com/libsdl-org/SDL/issues/16873; once SDL is updated to a
  // release with the fix, they can be bound in begin_efb again.
  if (!vertices_bound_) {
    if (vertex_buffer_) {
      SDL_GPUBufferBinding vb{vertex_buffer_, 0};
      SDL_BindGPUVertexBuffers(pass_, 0, &vb, 1);
    }
    if (index_buffer_) {
      SDL_GPUBufferBinding ib{index_buffer_, 0};
      SDL_BindGPUIndexBuffer(pass_, &ib, SDL_GPU_INDEXELEMENTSIZE_32BIT);
    }
    vertices_bound_ = true;
  }
  if (!bound_scissor_valid_ || std::memcmp(bound_scissor_, s.scissor, sizeof(bound_scissor_)) != 0) {
    SDL_Rect scissor{s.scissor[0] * static_cast<int>(scale_), s.scissor[1] * static_cast<int>(scale_),
                     s.scissor[2] * static_cast<int>(scale_), s.scissor[3] * static_cast<int>(scale_)};
    SDL_SetGPUScissor(pass_, &scissor);
    std::memcpy(bound_scissor_, s.scissor, sizeof(bound_scissor_));
    bound_scissor_valid_ = true;
  }

  const u32 num_samplers = rs.num_samplers;
  bool samplers_changed = num_samplers != bound_samplers_count_;
  for (u32 i = 0; i < num_samplers && !samplers_changed; ++i)
    if (bound_textures_[i] != rs.textures[i] || bound_samplers_[i] != rs.samplers[i]) samplers_changed = true;
  if (samplers_changed) {
    SDL_GPUTextureSamplerBinding bindings[8];
    for (u32 i = 0; i < num_samplers; ++i) {
      bindings[i] = {rs.textures[i], rs.samplers[i]};
      bound_textures_[i] = rs.textures[i];
      bound_samplers_[i] = rs.samplers[i];
    }
    SDL_BindGPUFragmentSamplers(pass_, 0, bindings, num_samplers);
    bound_samplers_count_ = num_samplers;
  }

  const bool fast_uniform = rs.sidx >= kTevMod1Base;
  const u8 uniform_kind = fast_uniform ? rs.sidx : kTevFull;
  if (s.uniforms != pushed_uniforms_ || uniform_kind != pushed_shader_) {
    if (fast_uniform) {
      const PreparedUniform& pu = prepared_uniforms_[s.uniforms];
      SDL_PushGPUFragmentUniformData(cmd_, 0, &pu.data, pu.uniform_size);
    } else {
      SDL_PushGPUFragmentUniformData(cmd_, 0, &f.uniforms[s.uniforms], sizeof(gx::PixelUniforms));
    }
    pushed_uniforms_ = s.uniforms;
    pushed_shader_ = uniform_kind;
  }
  if (field(s.pipeline.bits, 16, 1) != 0u) efb_uniform_alpha_ = false;
  SDL_DrawGPUIndexedPrimitives(pass_, d.index_count, 1, d.first_index, 0, 0);
}

void Renderer::handle_clear(SDL_GPUCommandBuffer* cmd, const gx::ClearCmd& c) {
  const bool full_screen =
      c.x == 0 && c.y == 0 && c.width >= efb_logical_width_ && c.height >= gx::kEfbHeight;
  const bool can_loadop_color = full_screen && c.color && (c.alpha || !efb_initialised_ || efb_uniform_alpha_);
  const bool can_loadop_depth = full_screen && c.depth && std::isfinite(c.z) && c.z >= 0.0f && c.z <= 1.0f;

  // When no EFB render pass is open (frame start or right after a Copy/Readback),
  // fold full-screen clears into the next render pass's LOADOP_CLEAR instead of
  // loading the full EFB from memory and drawing a fullscreen quad.
  if (!pass_ && full_screen) {
    const bool all_color_handled = (!c.color && !c.alpha) || can_loadop_color;
    const bool all_depth_handled = !c.depth || can_loadop_depth;
    if (all_color_handled && all_depth_handled) {
      if (can_loadop_color) {
        pending_clear_color_ = true;
        pending_clear_rgba_[0] = static_cast<float>(c.rgba & 0xFF) / 255.0f;
        pending_clear_rgba_[1] = static_cast<float>((c.rgba >> 8) & 0xFF) / 255.0f;
        pending_clear_rgba_[2] = static_cast<float>((c.rgba >> 16) & 0xFF) / 255.0f;
        pending_clear_rgba_[3] = c.alpha ? static_cast<float>(c.rgba >> 24) / 255.0f : efb_alpha_value_;
        efb_uniform_alpha_ = true;
        efb_alpha_value_ = pending_clear_rgba_[3];
      }
      if (can_loadop_depth) {
        pending_clear_depth_ = true;
        pending_clear_z_ = c.z;
      }
      return;
    }
    if (can_loadop_depth) {
      pending_clear_depth_ = true;
      pending_clear_z_ = c.z;
      gx::ClearCmd rest = c;
      rest.depth = false;
      begin_efb(cmd);
      clear(rest);
      if (rest.alpha) {
        efb_uniform_alpha_ = true;
        efb_alpha_value_ = static_cast<float>(rest.rgba >> 24) / 255.0f;
      }
      return;
    }
  }

  begin_efb(cmd);
  clear(c);
  if (c.alpha) {
    if (full_screen) {
      efb_uniform_alpha_ = true;
      efb_alpha_value_ = static_cast<float>(c.rgba >> 24) / 255.0f;
    } else {
      efb_uniform_alpha_ = false;
    }
  }
}

void Renderer::clear(const gx::ClearCmd& c) {
  SDL_GPUGraphicsPipeline* pipeline = clear_pipeline(c.color, c.alpha, c.depth);
  if (!pipeline) return;
  SDL_BindGPUGraphicsPipeline(pass_, pipeline);
  bound_pipeline_ = pipeline;
  SDL_Rect scissor{static_cast<int>(c.x * scale_), static_cast<int>(c.y * scale_), static_cast<int>(c.width * scale_),
                   static_cast<int>(c.height * scale_)};
  SDL_SetGPUScissor(pass_, &scissor);
  bound_scissor_valid_ = false;
  SDL_GPUCommandBuffer* cmd = cmd_;
  const FullscreenUniforms vs{{0, 0, 1, 1}, {c.z, 0, 0, 0}};
  SDL_PushGPUVertexUniformData(cmd, 0, &vs, sizeof(vs));
  const float color[4] = {static_cast<float>(c.rgba & 0xFF) / 255.0f, static_cast<float>((c.rgba >> 8) & 0xFF) / 255.0f,
                          static_cast<float>((c.rgba >> 16) & 0xFF) / 255.0f, static_cast<float>(c.rgba >> 24) / 255.0f};
  SDL_PushGPUFragmentUniformData(cmd, 0, color, sizeof(color));
  pushed_uniforms_ = ~0u;
  pushed_shader_ = 0xFF;
  SDL_DrawGPUPrimitives(pass_, 3, 1, 0, 0);
}

void Renderer::copy(SDL_GPUCommandBuffer* cmd, const gx::CopyCmd& c) {
  flush_pending_clear(cmd);
  end_pass();
  const u32 w = c.width * scale_, h = c.height * scale_;
  Texture& dst = textures_[c.dest];
  if (!dst.texture || dst.width != w || dst.height != h) {
    if (dst.texture) SDL_ReleaseGPUTexture(device_, dst.texture);
    SDL_GPUTextureCreateInfo t{};
    t.type = SDL_GPU_TEXTURETYPE_2D;
    t.format = kColorFormat;
    t.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    t.width = w;
    t.height = h;
    t.layer_count_or_depth = 1;
    t.num_levels = 1;
    dst = {SDL_CreateGPUTexture(device_, &t), w, h};
    bump_state_epoch();
    if (!dst.texture) {  // out of GPU memory: draws that read the copy get white
      textures_.erase(c.dest);
      return;
    }
  }

  SDL_GPUColorTargetInfo target{};
  target.texture = dst.texture;
  target.load_op = SDL_GPU_LOADOP_DONT_CARE;
  target.store_op = SDL_GPU_STOREOP_STORE;
  SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd, &target, 1, nullptr);
  SDL_BindGPUGraphicsPipeline(pass, copy_pipeline_);
  SDL_GPUTextureSamplerBinding src{c.depth ? efb_depth_ : efb_color_, c.depth ? nearest_ : linear_};
  SDL_BindGPUFragmentSamplers(pass, 0, &src, 1);

  const float ew = static_cast<float>(efb_logical_width_), eh = gx::kEfbHeight;
  const FullscreenUniforms vs{{c.src_x / ew, c.src_y / eh, (c.src_x + c.src_width) / ew, (c.src_y + c.src_height) / eh},
                              {0, 0, 0, 0}};
  SDL_PushGPUVertexUniformData(cmd, 0, &vs, sizeof(vs));
  CopyUniforms fs{};
  fs.pixel[0] = 1.0f / static_cast<float>(efb_height_);
  fs.pixel[1] = c.clamp_top ? (c.src_y + 0.5f) / eh : 0.0f;
  fs.pixel[2] = c.clamp_bottom ? (c.src_y + c.src_height - 0.5f) / eh : 1.0f;
  fs.pixel[3] = 1.0f / c.gamma;
  fs.params[0] = static_cast<u32>(c.format);
  fs.params[1] = (c.depth ? 1u : 0u) | (c.intensity ? 2u : 0u) | (c.efb_has_alpha ? 4u : 0u) | (c.gamma != 1.0f ? 8u : 0u);
  fs.filter[0] = c.filter[0];
  fs.filter[1] = c.filter[1];
  fs.filter[2] = c.filter[2];
  SDL_PushGPUFragmentUniformData(cmd, 0, &fs, sizeof(fs));
  SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
  SDL_EndGPURenderPass(pass);
}

void Renderer::present(SDL_GPUCommandBuffer* cmd, const Texture* xfb, float aspect) {
  SDL_GPUTexture* swapchain = nullptr;
  Uint32 sw = 0, sh = 0;
  os::g_main_activity.set("waiting for the window's next image");
  const bool acquired = SDL_WaitAndAcquireGPUSwapchainTexture(cmd, window_, &swapchain, &sw, &sh);
  os::g_main_activity.set("drawing a frame");
  if (!acquired || !swapchain) return;
  if (overlay_) overlay_->prepare(cmd);
  SDL_GPUColorTargetInfo target{};
  target.texture = swapchain;
  target.load_op = SDL_GPU_LOADOP_CLEAR;
  target.clear_color = {0, 0, 0, 1};
  target.store_op = SDL_GPU_STOREOP_STORE;
  SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd, &target, 1, nullptr);
  if (xfb) {
    // Letterbox to the XFB's aspect ratio.
    float w = static_cast<float>(sw), h = static_cast<float>(sh);
    if (w > h * aspect) w = h * aspect;
    else h = w / aspect;
    SDL_GPUViewport vp{(static_cast<float>(sw) - w) / 2, (static_cast<float>(sh) - h) / 2, w, h, 0, 1};
    SDL_SetGPUViewport(pass, &vp);
    SDL_BindGPUGraphicsPipeline(pass, present_pipeline_);
    SDL_GPUTextureSamplerBinding src{xfb->texture, linear_};
    SDL_BindGPUFragmentSamplers(pass, 0, &src, 1);
    const FullscreenUniforms vs{{0, 0, 1, 1}, {0, 0, 0, 0}};
    SDL_PushGPUVertexUniformData(cmd, 0, &vs, sizeof(vs));
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_GPUViewport all{0, 0, static_cast<float>(sw), static_cast<float>(sh), 0, 1};
    SDL_SetGPUViewport(pass, &all);
  }
  if (overlay_) overlay_->draw(cmd, pass);
  SDL_EndGPURenderPass(pass);
}

u64 Renderer::redraw(u64 at_ns) {
  if (!window_) return 0;
  SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(device_);
  if (!cmd) return 0;
  const auto xfb = last_xfb_ ? textures_.find(last_xfb_) : textures_.end();
  present(cmd, xfb != textures_.end() && xfb->second.texture ? &xfb->second : nullptr, last_aspect_);
  // The window's image is ours by now (getting it may have waited for the
  // display): only the submit, which presents it, waits for `at_ns`.
  u64 waited = 0;
  if (const u64 now = now_ns(); at_ns > now) {
    os::g_main_activity.set("waiting to present at the game's retrace");
    waited = at_ns - now;
    SDL_DelayPrecise(waited);
    os::g_main_activity.set("drawing a frame");
  }
  SDL_SubmitGPUCommandBuffer(cmd);
  return waited;
}

void Renderer::capture(SDL_GPUCommandBuffer* cmd, const Texture& xfb) {
  // Copy the XFB (alpha forced to 1) into a download buffer; finish_capture()
  // reads it once the command buffer has run.
  SDL_GPUTextureCreateInfo t{};
  t.type = SDL_GPU_TEXTURETYPE_2D;
  t.format = kColorFormat;
  t.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
  t.width = xfb.width;
  t.height = xfb.height;
  t.layer_count_or_depth = 1;
  t.num_levels = 1;
  SDL_GPUTexture* opaque = SDL_CreateGPUTexture(device_, &t);
  SDL_GPUTransferBufferCreateInfo info{SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, xfb.width * xfb.height * 4, 0};
  SDL_GPUTransferBuffer* download = SDL_CreateGPUTransferBuffer(device_, &info);
  if (!opaque || !download) {
    if (opaque) SDL_ReleaseGPUTexture(device_, opaque);
    if (download) SDL_ReleaseGPUTransferBuffer(device_, download);
    return;
  }

  SDL_GPUColorTargetInfo target{};
  target.texture = opaque;
  target.load_op = SDL_GPU_LOADOP_DONT_CARE;
  target.store_op = SDL_GPU_STOREOP_STORE;
  SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd, &target, 1, nullptr);
  SDL_BindGPUGraphicsPipeline(pass, capture_pipeline_);
  SDL_GPUTextureSamplerBinding src{xfb.texture, nearest_};
  SDL_BindGPUFragmentSamplers(pass, 0, &src, 1);
  const FullscreenUniforms vs{{0, 0, 1, 1}, {0, 0, 0, 0}};
  SDL_PushGPUVertexUniformData(cmd, 0, &vs, sizeof(vs));
  SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
  SDL_EndGPURenderPass(pass);

  SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
  SDL_GPUTextureRegion region{};
  region.texture = opaque;
  region.w = xfb.width;
  region.h = xfb.height;
  region.d = 1;
  SDL_GPUTextureTransferInfo dst{download, 0, xfb.width, xfb.height};
  SDL_DownloadFromGPUTexture(copy, &region, &dst);
  SDL_EndGPUCopyPass(copy);
  SDL_ReleaseGPUTexture(device_, opaque);  // freed once the command buffer is done with it
  capture_ = {download, xfb.width, xfb.height};
}

void Renderer::finish_capture(Image* image) {
  if (!capture_.transfer) return;
  image->width = capture_.width;
  image->height = capture_.height;
  image->rgba.resize(std::size_t{capture_.width} * capture_.height * 4);
  if (const void* p = SDL_MapGPUTransferBuffer(device_, capture_.transfer, false)) {
    std::memcpy(image->rgba.data(), p, image->rgba.size());
    SDL_UnmapGPUTransferBuffer(device_, capture_.transfer);
  }
  SDL_ReleaseGPUTransferBuffer(device_, capture_.transfer);
  capture_ = {};
}

void Renderer::read_efb(SDL_GPUCommandBuffer* cmd, std::shared_ptr<gx::EfbReadback> request) {
  // Sample the EFB at native resolution into a colour target (on little-endian
  // hosts, depth is packed directly to 24-bit integer bytes in RGBA8 by
  // read_depth.frag), then download it. The request completes once the command
  // buffer has run (poll_reads()).
  flush_pending_clear(cmd);
  const u32 w = gx::kEfbWidth, h = gx::kEfbHeight;
  SDL_GPUTexture*& target = request->depth ? read_depth_ : read_color_;
  if (!target) {
    SDL_GPUTextureCreateInfo t{};
    t.type = SDL_GPU_TEXTURETYPE_2D;
    if constexpr (std::endian::native == std::endian::little)
      t.format = kColorFormat;
    else
      t.format = request->depth ? SDL_GPU_TEXTUREFORMAT_R32_FLOAT : kColorFormat;
    t.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
    t.width = w;
    t.height = h;
    t.layer_count_or_depth = 1;
    t.num_levels = 1;
    target = SDL_CreateGPUTexture(device_, &t);
  }
  // Download buffers are kept for the next readbacks: creating one each time
  // (once a frame on some courses) sometimes stalled the driver for 4-40 ms.
  SDL_GPUTransferBuffer* transfer = nullptr;
  if (!read_buffers_.empty()) {
    transfer = read_buffers_.back();
    read_buffers_.pop_back();
  } else {
    SDL_GPUTransferBufferCreateInfo info{SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, w * h * 4, 0};
    transfer = SDL_CreateGPUTransferBuffer(device_, &info);
  }
  if (!target || !transfer) {
    if (transfer) read_buffers_.push_back(transfer);
    request->complete();  // with no pixels: peeks read zero
    return;
  }

  end_pass();
  SDL_GPUColorTargetInfo color{};
  color.texture = target;
  color.load_op = SDL_GPU_LOADOP_DONT_CARE;
  color.store_op = SDL_GPU_STOREOP_STORE;
  SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd, &color, 1, nullptr);
  SDL_BindGPUGraphicsPipeline(pass, request->depth ? read_depth_pipeline_ : read_color_pipeline_);
  SDL_GPUTextureSamplerBinding src{request->depth ? efb_depth_ : efb_color_, nearest_};
  SDL_BindGPUFragmentSamplers(pass, 0, &src, 1);
  // The game's part of a wide EFB.
  const float ew = static_cast<float>(efb_logical_width_), side = (ew - static_cast<float>(w)) / 2;
  const FullscreenUniforms vs{{side / ew, 0, (side + static_cast<float>(w)) / ew, 1}, {0, 0, 0, 0}};
  SDL_PushGPUVertexUniformData(cmd, 0, &vs, sizeof(vs));
  SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
  SDL_EndGPURenderPass(pass);

  SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(cmd);
  SDL_GPUTextureRegion region{};
  region.texture = target;
  region.w = w;
  region.h = h;
  region.d = 1;
  SDL_GPUTextureTransferInfo dst{transfer, 0, w, h};
  SDL_DownloadFromGPUTexture(copy, &region, &dst);
  SDL_EndGPUCopyPass(copy);
  unfenced_reads_.push_back({std::move(request), transfer, nullptr});
}

void Renderer::poll_reads(bool wait_all) {
  for (auto it = pending_reads_.begin(); it != pending_reads_.end();) {
    SDL_GPUFence* fence = it->fence.get();
    if (!wait_all && !SDL_QueryGPUFence(device_, fence)) {
      ++it;
      continue;
    }
    if (wait_all) {
      os::g_main_activity.set("waiting for the GPU (readbacks)");
      SDL_WaitForGPUFences(device_, true, &fence, 1);
      os::g_main_activity.set("drawing a frame");
    }
    gx::EfbReadback& r = *it->request;
    const std::size_t count = std::size_t{gx::kEfbWidth} * gx::kEfbHeight;
    if (const auto* p = static_cast<const u32*>(SDL_MapGPUTransferBuffer(device_, it->transfer, false))) {
      // Single-pass copy without pre-zeroing 1.35 MB of pixels.
      r.pixels.assign(p, p + count);
      SDL_UnmapGPUTransferBuffer(device_, it->transfer);
      if constexpr (std::endian::native != std::endian::little) {
        if (r.depth) {
          for (u32& v : r.pixels) {
            float d;
            std::memcpy(&d, &v, 4);
            v = static_cast<u32>(std::clamp(d * 16777216.0f, 0.0f, 16777215.0f));
          }
        }
      }
    } else {
      r.pixels.assign(count, 0);
    }
    if (read_buffers_.size() < 4) read_buffers_.push_back(it->transfer);
    else SDL_ReleaseGPUTransferBuffer(device_, it->transfer);
    r.complete();
    it = pending_reads_.erase(it);
  }
}

// A frame that cannot be drawn (the GPU is out of memory, or lost after a
// driver crash or update): its readbacks are answered with nothing, so a
// game waiting for one goes on, and its textures are still freed. After two
// seconds of these, the player is told.
void Renderer::abandon(const gx::Frame& f, const char* why) {
  for (const auto& r : f.readbacks) r->complete();
  // The front end has handed out the new textures' handles: they are made
  // with the next frame that can be drawn (up to a limit), not left white.
  constexpr std::size_t kMaxCarried = std::size_t{256} << 20;
  for (const gx::TextureUpload& up : f.uploads) {
    std::size_t bytes = 0;
    for (u32 l = 0, w = up.width, h = up.height; l < up.levels; ++l, w = std::max(1u, w / 2), h = std::max(1u, h / 2))
      bytes += std::size_t{w} * h * 4;
    if (carried_texels_.size() + bytes > kMaxCarried || up.offset + bytes > f.texels.size()) break;
    gx::TextureUpload carried = up;
    carried.offset = carried_texels_.size();
    carried_texels_.insert(carried_texels_.end(), f.texels.begin() + static_cast<std::ptrdiff_t>(up.offset),
                           f.texels.begin() + static_cast<std::ptrdiff_t>(up.offset + bytes));
    carried_uploads_.push_back(carried);
  }
  for (u32 h : f.releases) {
    if (auto it = textures_.find(h); it != textures_.end()) {
      release_texture(it->second);
      textures_.erase(it);
    }
    std::erase_if(carried_uploads_, [h](const gx::TextureUpload& up) { return up.handle == h; });
  }
  if (++failed_frames_ == 1) std::fprintf(stderr, "[video] %s: %s\n", why, SDL_GetError());
  if (failed_frames_ == 120)
    os::notify_player("The game's picture cannot be drawn (the graphics driver may have crashed or been updated). "
                      "Restart OpenGP; lowering the internal resolution may help.");
}

void Renderer::render(const gx::Frame& f, Image* capture_image, bool present_xfb) {
  if (!resize_efb(f.efb_width)) return abandon(f, "could not resize the EFB");
  bool compact_verts = false;
  prepare_uniforms(f, compact_verts);
  SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(device_);
  if (!cmd) return abandon(f, "could not start a frame");
  if (!upload(cmd, f, compact_verts)) {
    SDL_CancelGPUCommandBuffer(cmd);
    return abandon(f, "upload failed");
  }
  failed_frames_ = 0;
  cmd_ = cmd;
  if (resolved_states_.size() < f.states.size()) resolved_states_.resize(f.states.size());
  bump_state_epoch();

  for (const gx::Command& c : f.commands) {
    switch (c.type) {
      case gx::Command::Type::Draw:
        begin_efb(cmd);
        draw(f, f.draws[c.index], compact_verts);
        break;
      case gx::Command::Type::Clear:
        handle_clear(cmd, f.clears[c.index]);
        break;
      case gx::Command::Type::Copy: copy(cmd, f.copies[c.index]); break;
      case gx::Command::Type::Readback: read_efb(cmd, f.readbacks[c.index]); break;
    }
  }
  end_pass();

  const auto xfb = f.xfb ? textures_.find(f.xfb) : textures_.end();
  if (xfb != textures_.end() && xfb->second.texture) {
    if (window_ && present_xfb) present(cmd, &xfb->second, f.xfb_aspect);
    if (capture_image) capture(cmd, xfb->second);
    last_xfb_ = f.xfb;
    last_aspect_ = f.xfb_aspect;
  }

  // Submit, with a fence if downloads were recorded. Wait for it if the
  // guest thread is waiting for a readback, or for a screenshot.
  if (unfenced_reads_.empty() && !capture_.transfer) {
    SDL_SubmitGPUCommandBuffer(cmd);
  } else if (SDL_GPUFence* raw = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd)) {
    std::shared_ptr<SDL_GPUFence> fence(raw, [device = device_](SDL_GPUFence* p) { SDL_ReleaseGPUFence(device, p); });
    bool urgent = capture_.transfer != nullptr;
    for (PendingRead& r : unfenced_reads_) {
      urgent = urgent || r.request->urgent;
      r.fence = fence;
      pending_reads_.push_back(std::move(r));
    }
    unfenced_reads_.clear();
    if (urgent) {
      os::g_main_activity.set("waiting for the GPU (a readback)");
      SDL_WaitForGPUFences(device_, true, &raw, 1);
      os::g_main_activity.set("drawing a frame");
    }
    if (capture_image) finish_capture(capture_image);
  }
  poll_reads(false);

  for (u32 h : f.releases) {
    if (auto it = textures_.find(h); it != textures_.end()) {
      release_texture(it->second);
      textures_.erase(it);
    }
  }
  ++frames_rendered_;
}

SDL_GPUTexture* Renderer::pooled_texture(u32 width, u32 height, u32 levels) {
  // Released a few frames ago at least, so that the GPU is done with it.
  // Entries in each bucket are ordered by release frame, so the front is the
  // oldest eligible candidate (O(1) lookup).
  const u64 key = texture_pool_key(width, height, levels);
  auto bit = texture_pool_buckets_.find(key);
  if (bit == texture_pool_buckets_.end() || bit->second.empty()) return nullptr;
  auto it = bit->second.front();
  if (it->released + 4 > frames_rendered_ || it->width != width || it->height != height || it->levels != levels)
    return nullptr;
  SDL_GPUTexture* t = it->texture;
  texture_pool_bytes_ -= it->bytes;
  bit->second.pop_front();
  if (bit->second.empty()) texture_pool_buckets_.erase(bit);
  texture_pool_lru_.erase(it);
  return t;
}

void Renderer::release_texture(const Texture& t) {
  if (!t.texture) return;
  if (!t.uploaded) {
    SDL_ReleaseGPUTexture(device_, t.texture);
    return;
  }
  const u64 bytes = u64{t.width} * t.height * 4 * 4 / 3;  // with its mipmaps
  auto it = texture_pool_lru_.emplace(texture_pool_lru_.end(),
                                      PooledTexture{t.texture, t.width, t.height, t.levels, frames_rendered_, bytes});
  texture_pool_buckets_[texture_pool_key(t.width, t.height, t.levels)].push_back(it);
  texture_pool_bytes_ += bytes;
  constexpr u64 kPoolBytes = 256ull << 20;
  while (texture_pool_bytes_ > kPoolBytes && !texture_pool_lru_.empty()) {
    auto oldest = texture_pool_lru_.begin();
    const u64 old_key = texture_pool_key(oldest->width, oldest->height, oldest->levels);
    if (auto bit = texture_pool_buckets_.find(old_key); bit != texture_pool_buckets_.end() && !bit->second.empty()) {
      if (bit->second.front() == oldest) bit->second.pop_front();
      else std::erase(bit->second, oldest);
      if (bit->second.empty()) texture_pool_buckets_.erase(bit);
    }
    SDL_ReleaseGPUTexture(device_, oldest->texture);
    texture_pool_bytes_ -= oldest->bytes;
    texture_pool_lru_.erase(oldest);
  }
}

}  // namespace video
