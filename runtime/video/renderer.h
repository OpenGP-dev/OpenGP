// SPDX-License-Identifier: GPL-3.0-or-later
//
// The renderer: draws gx::Frames with SDL3's GPU API (Vulkan; Direct3D 12 on
// Windows PCs without Vulkan; Metal on macOS) and shows their external
// framebuffer in a window.
//
//   * The EFB is a colour + depth render target (640x528, times the
//     internal resolution scale; wider for widescreen, see gx/frame.h).
//   * Draws use one pipeline per blend/depth/shader combination, picking
//     bit-exact precompiled TEV fast paths for common 1-3 stage setups and
//     falling back to the general 16-stage ubershader (shaders/tev.frag).
//   * EFB copies render into textures the frame's draws can then sample;
//     copies to the XFB are what gets presented.
//
// Rendering happens on the thread that owns the window (the main thread).
// Frames are produced on the GX thread and handed over by FrameQueue.
#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "gx/frame.h"

struct SDL_Window;
struct SDL_GPUDevice;
struct SDL_GPUTexture;
struct SDL_GPUSampler;
struct SDL_GPUShader;
struct SDL_GPUBuffer;
struct SDL_GPUTransferBuffer;
struct SDL_GPUGraphicsPipeline;
struct SDL_GPUCommandBuffer;
struct SDL_GPURenderPass;
struct SDL_GPUFence;

namespace video {

using namespace gekko;

// An RGBA8 image (screenshots).
struct Image {
  u32 width = 0, height = 0;
  std::vector<u8> rgba;
};

// Hands frames from the GX thread (gx::Gpu) to the render thread. wait_for_room()
// blocks while the renderer is `max_pending` frames behind, which paces the
// game.
class FrameQueue final : public gx::FrameOutput {
 public:
  explicit FrameQueue(std::size_t max_pending = 2) : max_pending_(max_pending) {}
  void submit(std::unique_ptr<gx::Frame> frame) override;
  void wait_for_room() override;
  std::unique_ptr<gx::Frame> recycle() override;
  // Waits up to `timeout_ms` for a frame; returns nullptr if none came.
  std::unique_ptr<gx::Frame> pop(int timeout_ms);
  // Hands a rendered frame back for reuse.
  void give_back(std::unique_ptr<gx::Frame> frame);

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<std::unique_ptr<gx::Frame>> frames_;
  std::vector<std::unique_ptr<gx::Frame>> free_;
  std::size_t max_pending_;
  // frames_.size(), readable without the lock: only the GX thread adds
  // frames, so what it reads is never fewer than there are.
  std::atomic<std::size_t> pending_{0};
};

// Something drawn over the presented picture (the menu).
class Overlay {
 public:
  virtual ~Overlay() = default;
  // Before the window's render pass (uploads).
  virtual void prepare(SDL_GPUCommandBuffer* cmd) = 0;
  // In the window's render pass, over the whole window.
  virtual void draw(SDL_GPUCommandBuffer* cmd, SDL_GPURenderPass* pass) = 0;
};

// A shader as SPIR-V (Vulkan) and, if built with them, the Metal Shading
// Language, a precompiled Metal library, and DXBC (Direct3D 12).
struct ShaderCode {
  const u32* spirv;
  std::size_t spirv_size;
  const unsigned char* msl;
  std::size_t msl_size;
  const unsigned char* metallib;
  std::size_t metallib_size;
  const unsigned char* dxbc;
  std::size_t dxbc_size;
};

class Renderer {
 public:
  Renderer();
  ~Renderer();
  Renderer(const Renderer&) = delete;
  Renderer& operator=(const Renderer&) = delete;

  static constexpr u32 kMaxScale = 8;

  // A GPU API this build can draw with: SDL's name for it ("metal", "vulkan"
  // or "direct3d12") and the name players see.
  struct Backend {
    const char* name;
    const char* title;
  };
  // This build's GPU APIs, in the order they are tried: Metal on macOS, then
  // Vulkan, then Direct3D 12 on Windows.
  static std::span<const Backend> backends();

  // `window` may be null: frames are then rendered off screen (for
  // screenshots). `scale` is the internal resolution (1 = native). Uses the
  // first GPU API that works, trying `preferred` (a Backend name; null or
  // unknown for none) before the others. The OPENGP_GPU_DRIVER environment
  // variable overrides both: it names the only API to try.
  bool init(SDL_Window* window, u32 scale, std::string* error, const char* preferred = nullptr);

  // Changes the internal resolution from the next frame on.
  void set_scale(u32 scale);
  u32 scale() const { return scale_; }
  // Waits for the display's refresh to present (else presents at once,
  // tearing if need be).
  void set_vsync(bool vsync);
  // Drawn over every presented frame (nullptr: nothing).
  void set_overlay(Overlay* overlay) { overlay_ = overlay; }
  // Forces the general 16-stage TEV ubershader and full vertex layout (for
  // differential bit-exactness testing).
  void set_force_ubershader(bool force) { force_ubershader_ = force; }

  // Presents the last frame (with the overlay): again, for when the game has
  // shown nothing new for a while, or for the first time after a render()
  // that didn't. With `at_ns` (steady clock), it gets the window's next image,
  // then waits until then to present it; it returns how long it waited (ns).
  u64 redraw(u64 at_ns = 0);

  SDL_GPUDevice* device() const { return device_; }
  u32 window_format() const;  // the window's SDL_GPUTextureFormat

  // Renders a frame and presents its XFB (unless `present` is false: then
  // redraw() presents it). If `capture` is given and the frame has an XFB, it
  // receives the XFB image (at the internal resolution).
  void render(const gx::Frame& frame, Image* capture = nullptr, bool present = true);

  const char* driver() const;
  u32 shader_format() const { return shader_format_; }
  static bool has_precompiled_metallib();
  u32 live_textures() const { return static_cast<u32>(textures_.size()); }
  u32 live_pipelines() const { return static_cast<u32>(tev_pipelines_.size() + clear_pipelines_.size()); }
  u64 live_texture_bytes() const;

 private:
  // TEV fragment shader variants:
  //   0..1:   Full 16-stage ubershader (late-Z, early-Z)
  //   2..5:   1-stage modulate fast path (base, AT, Fog, AT+Fog)
  //   6..9:   1-stage general fast path  (base, AT, Fog, AT+Fog)
  //   10..13: 2-stage modulate fast path (base, AT, Fog, AT+Fog)
  //   14..17: 2-stage general fast path  (base, AT, Fog, AT+Fog)
  //   18..21: 3-stage general fast path  (base, AT, Fog, AT+Fog)
  //   22..23: 3-stage lit fast path      (base, Fog)
  static constexpr u32 kTevShaderCount = 24;

  struct Texture {
    SDL_GPUTexture* texture = nullptr;
    u32 width = 0, height = 0;  // host size (EFB copies: scaled)
    u32 levels = 1;
    bool uploaded = false;  // a decoded texture (not an EFB copy target)
  };

  struct Mod1Uniforms {
    s32 tex_info[4];
    u32 params[4];
    s32 fog_color[4];
    s32 fog_i[4];
    float fog_f[4];
    float fog_range[3][4];
    u32 fog_misc[4];
  };

  struct Mod2Uniforms {
    s32 tex_info[2][4];
    u32 params[4];
    s32 fog_color[4];
    s32 fog_i[4];
    float fog_f[4];
    float fog_range[3][4];
    u32 fog_misc[4];
  };

  struct Lit3Uniforms {
    s32 tex_info[2][4];
    s32 k0_a[4];
    s32 k0_c[4];
    s32 k_spec[4];
    u32 params[4];
    s32 fog_color[4];
    s32 fog_i[4];
    float fog_f[4];
    float fog_range[3][4];
  };

  template <u32 Stages>
  struct FastUniforms {
    s32 init_prev[4];
    s32 tex_info[2][4];
    s32 st_k[Stages * 4][4];
    u32 st_cfg[Stages][4];
    u32 misc_fast[4];
    s32 alpha_ref[4];
    s32 fog_color[4];
    s32 fog_i[4];
    float fog_f[4];
    float fog_range[3][4];
  };

  struct PreparedUniform {
    u8 shader_no_early = 0;   // shader index when early_z == 0
    u8 shader_early = 1;      // shader index when early_z == 1
    u16 uniform_size = 0;     // byte size to push when using fast shader (0 = push gx::PixelUniforms)
    union {
      Mod1Uniforms mod1;
      Mod2Uniforms mod2;
      Lit3Uniforms lit3;
      FastUniforms<1> fast1;
      FastUniforms<2> fast2;
      FastUniforms<3> fast3;
    } data;
  };

  struct ResolvedState {
    u32 epoch = 0;
    u8 sidx = 0;
    u8 num_samplers = 0;
    SDL_GPUGraphicsPipeline* pipeline = nullptr;
    SDL_GPUTexture* textures[8] = {};
    SDL_GPUSampler* samplers[8] = {};
  };

  void bump_state_epoch();
  bool create_device(SDL_Window* window, bool debug, const char* preferred, std::string* error);
  SDL_GPUGraphicsPipeline* tev_pipeline(gx::PipelineKey key, u8 shader_idx, bool compact_vb);
  SDL_GPUGraphicsPipeline* clear_pipeline(bool color, bool alpha, bool depth);
  SDL_GPUSampler* sampler(u32 mode0, u32 mode1, bool native_lod);
  SDL_GPUShader* shader(const ShaderCode& code, bool fragment, u32 samplers, u32 uniforms);
  void prepare_uniforms(const gx::Frame& frame, bool& compact_verts);
  bool resize_efb(u32 width);
  bool upload(SDL_GPUCommandBuffer* cmd, const gx::Frame& frame, bool compact_verts);
  void begin_efb(SDL_GPUCommandBuffer* cmd);
  void flush_pending_clear(SDL_GPUCommandBuffer* cmd);
  void end_pass();
  void draw(const gx::Frame& frame, const gx::DrawCmd& d, bool compact_verts);
  void handle_clear(SDL_GPUCommandBuffer* cmd, const gx::ClearCmd& c);
  void clear(const gx::ClearCmd& c);
  void copy(SDL_GPUCommandBuffer* cmd, const gx::CopyCmd& c);
  void present(SDL_GPUCommandBuffer* cmd, const Texture* xfb, float aspect);
  void capture(SDL_GPUCommandBuffer* cmd, const Texture& xfb);
  void finish_capture(Image* image);
  // EFB peeks follow the design of Dolphin's FramebufferManager and
  // EFBInterface: depth is scaled by 2^24 and clamped to 24 bits.
  void read_efb(SDL_GPUCommandBuffer* cmd, std::shared_ptr<gx::EfbReadback> request);
  u32 failed_frames_ = 0;  // frames in a row that could not be drawn
  void poll_reads(bool wait_all);
  bool grow_buffer(SDL_GPUBuffer*& buffer, u32& capacity, u32 needed, u32 usage);
  void abandon(const gx::Frame& f, const char* why);
  // New textures of frames that could not be drawn, made with the next one
  // that can (offsets into carried_texels_).
  std::vector<gx::TextureUpload> carried_uploads_;
  std::vector<u8> carried_texels_;

  SDL_Window* window_ = nullptr;
  SDL_GPUDevice* device_ = nullptr;
  u32 shader_format_ = 0;  // the SDL_GPUShaderFormat the shaders are given in (SPIR-V, metallib, MSL or DXBC)
  Overlay* overlay_ = nullptr;
  bool force_ubershader_ = false;
  u32 last_xfb_ = 0;  // texture handle of the last frame presented
  float last_aspect_ = 4.0f / 3.0f;
  u32 scale_ = 1, requested_scale_ = 1;
  u32 efb_logical_width_ = 0;         // in EFB pixels (640, or wider)
  u32 efb_width_ = 0, efb_height_ = 0;  // in host pixels
  SDL_GPUTexture* efb_color_ = nullptr;
  SDL_GPUTexture* efb_depth_ = nullptr;
  bool efb_initialised_ = false;
  bool efb_uniform_alpha_ = true;  // true while every EFB pixel holds efb_alpha_value_
  float efb_alpha_value_ = 1.0f;
  bool pending_clear_color_ = false;
  bool pending_clear_depth_ = false;
  float pending_clear_rgba_[4] = {0, 0, 0, 1};
  float pending_clear_z_ = 1.0f;
  SDL_GPUTexture* white_ = nullptr;  // bound where no texture is

  SDL_GPUShader* tev_vs_ = nullptr;
  SDL_GPUShader* tev_vs_compact_full_ = nullptr;
  SDL_GPUShader* tev_vs_c1_ = nullptr;
  SDL_GPUShader* tev_vs_c2_ = nullptr;
  SDL_GPUShader* tev_fs_[kTevShaderCount] = {};
  SDL_GPUShader* fullscreen_vs_ = nullptr;
  SDL_GPUShader* copy_fs_ = nullptr;
  SDL_GPUShader* color_fs_ = nullptr;
  SDL_GPUShader* blit_fs_ = nullptr;
  SDL_GPUShader* sample_fs_ = nullptr;
  SDL_GPUShader* read_depth_fs_ = nullptr;
  SDL_GPUGraphicsPipeline* read_color_pipeline_ = nullptr;
  SDL_GPUGraphicsPipeline* read_depth_pipeline_ = nullptr;
  SDL_GPUTexture* read_color_ = nullptr;  // EFB read back at native resolution
  SDL_GPUTexture* read_depth_ = nullptr;

  // EFB readbacks recorded in this frame, and ones submitted but not yet read.
  struct PendingRead {
    std::shared_ptr<gx::EfbReadback> request;
    SDL_GPUTransferBuffer* transfer;
    std::shared_ptr<SDL_GPUFence> fence;
  };
  std::vector<PendingRead> unfenced_reads_, pending_reads_;
  std::vector<SDL_GPUTransferBuffer*> read_buffers_;  // download buffers for the next readbacks
  struct Capture {
    SDL_GPUTransferBuffer* transfer = nullptr;
    u32 width = 0, height = 0;
  } capture_;
  SDL_GPUGraphicsPipeline* copy_pipeline_ = nullptr;
  SDL_GPUGraphicsPipeline* present_pipeline_ = nullptr;
  SDL_GPUGraphicsPipeline* capture_pipeline_ = nullptr;
  SDL_GPUSampler* linear_ = nullptr;
  SDL_GPUSampler* nearest_ = nullptr;
  std::unordered_map<u64, SDL_GPUGraphicsPipeline*> tev_pipelines_;
  std::unordered_map<u32, SDL_GPUGraphicsPipeline*> clear_pipelines_;
  std::unordered_map<u64, SDL_GPUSampler*> samplers_;
  std::unordered_map<u32, Texture> textures_;
  // Released decoded textures, kept for reuse by later textures of the same
  // size: creating one costs a command buffer submission in SDL's Vulkan
  // backend (about 75 us), and a course start creates dozens. Stored in FIFO
  // release order (for O(1) age eviction) and indexed by (width, height,
  // levels) buckets (for O(1) lookup).
  struct PooledTexture {
    SDL_GPUTexture* texture;
    u32 width, height, levels;
    u64 released;  // frame
    u64 bytes;
  };
  using PoolList = std::list<PooledTexture>;
  PoolList texture_pool_lru_;
  std::unordered_map<u64, std::deque<PoolList::iterator>> texture_pool_buckets_;
  u64 texture_pool_bytes_ = 0;
  u64 frames_rendered_ = 0;
  SDL_GPUTexture* pooled_texture(u32 width, u32 height, u32 levels);
  void release_texture(const Texture& t);

  SDL_GPUBuffer* vertex_buffer_ = nullptr;
  SDL_GPUBuffer* index_buffer_ = nullptr;
  u32 vertex_capacity_ = 0, index_capacity_ = 0;
  SDL_GPUTransferBuffer* transfer_ = nullptr;
  u32 transfer_capacity_ = 0;

  // Per-frame scratch and render state
  std::vector<PreparedUniform> prepared_uniforms_;
  std::vector<ResolvedState> resolved_states_;
  u32 state_epoch_ = 0;
  SDL_GPUCommandBuffer* cmd_ = nullptr;
  SDL_GPURenderPass* pass_ = nullptr;
  bool pass_is_efb_ = false;
  SDL_GPUGraphicsPipeline* bound_pipeline_ = nullptr;
  bool vertices_bound_ = false;  // in this EFB pass
  u32 pushed_uniforms_ = ~0u;
  u8 pushed_shader_ = 0xFF;
  bool bound_scissor_valid_ = false;
  s32 bound_scissor_[4] = {};
  u32 bound_samplers_count_ = 0;
  SDL_GPUTexture* bound_textures_[8] = {};
  SDL_GPUSampler* bound_samplers_[8] = {};
};

// Writes an RGBA8 image as a PNG file.
bool write_png(const std::string& path, const Image& image);

}  // namespace video
