// SPDX-License-Identifier: GPL-3.0-or-later
//
// What the GX front end hands to the renderer: one Frame per displayed
// frame (it ends with a copy to the external framebuffer), or a partial one
// when the CPU needs to read the EFB. A frame holds
// fully transformed vertices, the pixel pipeline state of each draw as
// uniforms for the TEV ubershader, texture uploads and an ordered list of
// commands: draws, EFB clears and EFB copies.
//
// Everything here is plain data, so frames can be built on the guest thread
// and rendered on another thread without sharing any GX state.
//
// Widescreen: the EFB can be wider than the game's 640 pixels, with the
// game's EFB in the middle (Frame::efb_width). Rectangles in a frame (scissors,
// clears, copies) are in the wide EFB's pixels; ones that span the game's
// whole width span the wide EFB.
#pragma once

#include <condition_variable>
#include <memory>
#include <mutex>
#include <type_traits>
#include <utility>
#include <vector>

#include "gx/regs.h"

namespace gx {

// An allocator that leaves new elements uninitialised (resize() does not
// zero bytes about to be overwritten).
template <class T>
struct DefaultInitAllocator : std::allocator<T> {
  template <class U>
  struct rebind {
    using other = DefaultInitAllocator<U>;
  };
  DefaultInitAllocator() = default;
  template <class U>
  DefaultInitAllocator(const DefaultInitAllocator<U>&) noexcept {}
  template <class U>
  void construct(U* p) noexcept(std::is_nothrow_default_constructible_v<U>) {
    ::new (static_cast<void*>(p)) U;
  }
  template <class U, class... Args>
  void construct(U* p, Args&&... args) {
    ::new (static_cast<void*>(p)) U(std::forward<Args>(args)...);
  }
};

// A transformed vertex, in the layout the renderer's vertex shader reads.
struct Vertex {
  float pos[4];     // clip space: x and y in host NDC (+y up) times w; z = EFB depth (0..1) times w
  u32 color[2];     // lit colours, RGBA8 (red in the lowest byte)
  float tex[8][3];  // texture coordinates s, t, q (not yet scaled to texels)
};
static_assert(sizeof(Vertex) == 120);

// How a draw's vertices are laid out and transformed.
enum class VertexMode : u8 {
  Pretransformed = 0,  // Vertex (120 B): transformed on CPU (2D, points/lines, emboss, overlays)
  Fast = 1,            // FastGpuVertex (24 B): unlit single-matrix 3D, 0-1 regular texgen
  Full = 2,            // FullGpuVertex (72 B): lit/skinned/multi-tex 3D (up to 4 texgens, 8 lights)
};

// Compact GPU vertex for unlit single-matrix 3D draws (81%+ of GP 2 vertices).
struct FastGpuVertex {
  float pos[3];
  u32 color0;  // RGBA8 (red in the lowest byte)
  float tex0[2];
};
static_assert(sizeof(FastGpuVertex) == 24);

// Full GPU vertex for lit, normal-mapped, skinned, and multi-tex 3D draws.
struct FullGpuVertex {
  float pos[3];
  float normal[3];
  u32 color[2];
  float tex[4][2];
  u8 mtx[4];   // posmtx, texmtx[0], texmtx[1], texmtx[2]
  u8 mtx2[4];  // texmtx[3], 0, 0, 0
};
static_assert(sizeof(FullGpuVertex) == 72);

// Uniforms for tev_fast.vert (std140, 208 bytes).
struct FastVertUniforms {
  float mvp[4][4];
  float tex_mtx[3][4];
  float post_mtx[3][4];
  float mat_color[4];
  float color_mask[4];
  u32 flags[4];
};
static_assert(sizeof(FastVertUniforms) == 208);

// Per-light data inside LitVertUniforms (std140, 80 bytes).
struct GpuLight {
  float color[4];
  float cosatt[4];
  float distatt[4];
  float pos[4];
  float dir[4];
};
static_assert(sizeof(GpuLight) == 80);

// Uniforms for tev_lit.vert slot 0 (std140, 864 bytes).
struct LitVertUniforms {
  float proj0[4];
  float proj1[4];
  float vp0[4];
  float vp1[4];
  u32 counts[4];
  u32 chan_ctrl[4];
  float material[2][4];
  float ambient[2][4];
  u32 texgen[4][4];
  GpuLight lights[8];
};
static_assert(sizeof(LitVertUniforms) == 864);

// XF matrix palette for tev_lit.vert slot 1 (std140, 2752 bytes).
struct MatrixPalette {
  float pos_mtx[68][4];
  float norm_mtx[36][4];
  float post_mtx[68][4];
};
static_assert(sizeof(MatrixPalette) == 2752);

// Uniforms of the TEV ubershader (std140: every member is 16-byte aligned).
// Field meanings follow Dolphin's pixel shader constants.
struct PixelUniforms {
  s32 colors[4][4];     // TEV registers PREV, C0, C1, C2 (s11 values)
  s32 konst[32][4];     // konst colour table, indexed by the konst selection
  s32 alpha_ref[4];     // x: alpha test reference 0, y: reference 1
  s32 texsize[8][4];    // per texture map: x width, y height
  s32 tcscale[8][4];    // per texture coordinate: x/y texel scale (SU_SSIZE/SU_TSIZE + 1)
  s32 indscale[2][4];   // indirect texture coordinate scale shifts
  s32 indmtx[6][4];     // indirect matrices: rows xyz, w shift
  s32 fog_color[4];
  s32 fog_i[4];         // y: B magnitude, w: B shift
  float fog_f[4];       // x: A, y: C, z: range centre, w: viewport width
  float fog_range[3][4];  // range adjustment table (10 values)
  u32 stages[16][4];    // x: colour combiner, y: alpha combiner, z: indirect command, w: iref (per indirect stage)
  u32 orders[8][4];     // x: TEV order (two stages), y: konst/swap select
  u32 misc[4];          // x: genmode, y: alpha test, z: fog param 3, w: fog range base
  u32 misc2[4];         // x: dst alpha, y: rgba6 EFB, z: dither, w: logic op (bit 4 enable, bits 0-3 mode)
};
static_assert(sizeof(PixelUniforms) % 16 == 0);

// Host pipeline state for a draw, packed into one integer (see the
// accessors). Everything not listed is handled in the shaders.
struct PipelineKey {
  u32 bits = 0;
  // blend: bit 0 enable, 1-3 src, 4-6 dst, 7-9 src alpha, 10-12 dst alpha,
  //        13 subtract, 14 subtract alpha, 15 colour write, 16 alpha write
  // depth: bit 17 test, 18-20 function, 21 write
  // bit 22: early depth test (depth is tested and written before the alpha test)
  // bits 23-24: hardware cull mode (0 none, 1 front, 2 back; always 0 for Pretransformed)
  // bits 25-26: VertexMode (0 pretransformed, 1 fast GPU, 2 full GPU)
  // bit 27: simplified TEV fragment shader (<=2 stages, <=1 texgen, no indirect/logic ops)
  //
  // Blend factors use the GX encoding: 0 zero, 1 one, 2 other colour, 3
  // inverse other colour, 4 src alpha, 5 inverse src alpha, 6 dst alpha, 7
  // inverse dst alpha ("other" is dst for the source factor, src for the dest).
  bool operator==(const PipelineKey&) const = default;
};

struct TextureBinding {
  u32 texture = 0;  // texture handle; 0 = nothing bound
  u32 mode0 = 0;    // TX_SETMODE0: wrap, filter, LOD bias
  u32 mode1 = 0;    // TX_SETMODE1: LOD range
  // The mip levels aren't downscaled copies of each other but an effect (GP
  // 2's rainbows fade in with distance this way): choose them as at the
  // game's resolution, not the internal one.
  bool native_lod = false;
  bool operator==(const TextureBinding&) const = default;
};

struct DrawState {
  PipelineKey pipeline;
  u32 uniforms = 0;  // index into Frame::uniforms
  TextureBinding textures[8];
  s32 scissor[4] = {};  // x, y, width, height in (wide) EFB pixels
  bool operator==(const DrawState&) const = default;
};

struct DrawCmd {
  u32 state;  // index into Frame::states
  u32 first_index, index_count;
  VertexMode mode = VertexMode::Pretransformed;
  u32 vert_uniforms = 0;   // into Frame::fast_vert_uniforms or lit_vert_uniforms
  u32 matrix_palette = 0;  // into Frame::matrix_palettes (VertexMode::Full only)
};

// Clears a rectangle of the EFB (after a copy with the clear bit set).
struct ClearCmd {
  u32 x, y, width, height;
  bool color, alpha, depth;
  u32 rgba;     // red in the lowest byte
  float z;      // 0..1
};

// Copies a rectangle of the EFB to a texture (or the external framebuffer),
// converting it to what the game would read back from memory.
struct CopyCmd {
  u32 dest;                     // texture handle (the renderer creates it on first use)
  u32 src_x, src_y, src_width, src_height;  // (wide) EFB rectangle
  u32 width, height;            // destination size in EFB pixels (half scale / y scale applied)
  CopyFormat format;
  bool depth;                   // copy the depth buffer (EFB format Z24)
  bool intensity;               // convert RGB to YUV (intensity formats)
  bool efb_has_alpha;           // EFB format RGBA6 (otherwise alpha reads as 255)
  bool clamp_top, clamp_bottom;
  float gamma;                  // XFB copies: 1.0, 1.7 or 2.2
  u32 filter[3];                // vertical filter weights (rows above, current, below; sum 64 = unity)
};

// A texture decoded from guest memory: RGBA8, all mip levels back to back.
struct TextureUpload {
  u32 handle;
  u32 width, height, levels;
  std::size_t offset;  // into Frame::texels
};

struct Command {
  enum class Type : u8 { Draw, Clear, Copy, Readback } type;
  u32 index;  // into draws, clears, copies or readbacks
};

// A request to read the whole EFB back at a point in a frame (for CPU reads
// of the EFB, "peeks"). The renderer fills it once the GPU has got there;
// `urgent` requests are completed before the renderer moves on (the guest
// thread is waiting for them).
class EfbReadback {
 public:
  EfbReadback(bool depth, bool urgent, std::vector<u32> storage = {})
      : depth(depth), urgent(urgent), pixels(std::move(storage)) {}
  const bool depth, urgent;
  // kEfbWidth * kEfbHeight values (the game's EFB, without the widescreen
  // sides): RGBA8 colours (red in the lowest byte) or 24-bit depths. Filled
  // by the renderer before complete().
  std::vector<u32> pixels;

  void complete() {
    std::lock_guard lock(mutex_);
    done_ = true;
    cv_.notify_all();
  }
  bool ready() {
    std::lock_guard lock(mutex_);
    return done_;
  }
  void wait() {
    std::unique_lock lock(mutex_);
    cv_.wait(lock, [this] { return done_; });
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  bool done_ = false;
};

// An allocator that leaves trivially constructible elements uninitialised
// when a vector grows (vertices are written right after).
template <typename T>
struct UninitAllocator : std::allocator<T> {
  template <typename U>
  struct rebind {
    using other = UninitAllocator<U>;
  };
  UninitAllocator() = default;
  template <typename U>
  UninitAllocator(const UninitAllocator<U>&) {}
  template <typename U>
  void construct(U* p) noexcept {
    ::new (static_cast<void*>(p)) U;
  }
  template <typename U, typename... Args>
  void construct(U* p, Args&&... args) {
    ::new (static_cast<void*>(p)) U(std::forward<Args>(args)...);
  }
};

struct Frame {
  std::vector<Vertex, UninitAllocator<Vertex>> vertices;
  std::vector<FastGpuVertex, UninitAllocator<FastGpuVertex>> fast_vertices;
  std::vector<FullGpuVertex, UninitAllocator<FullGpuVertex>> full_vertices;
  std::vector<u32, UninitAllocator<u32>> indices;
  std::vector<PixelUniforms> uniforms;
  std::vector<FastVertUniforms> fast_vert_uniforms;
  std::vector<LitVertUniforms> lit_vert_uniforms;
  std::vector<MatrixPalette> matrix_palettes;
  std::vector<DrawState> states;
  std::vector<DrawCmd> draws;
  std::vector<ClearCmd> clears;
  std::vector<CopyCmd> copies;
  std::vector<Command> commands;
  std::vector<TextureUpload> uploads;  // created before the commands run
  std::vector<u8, DefaultInitAllocator<u8>> texels;  // written in full by the decoders: not zeroed first
  std::vector<u32> releases;  // texture handles no longer used (destroy after this frame)
  u32 xfb = 0;                // XFB copy to display (texture handle), 0 if none
  u32 xfb_width = 0, xfb_height = 0;
  float xfb_aspect = 4.0f / 3.0f;  // the XFB's display aspect ratio
  u32 efb_width = kEfbWidth;       // 640, or more for widescreen (see above)
  u64 number = 0;             // displayed frames before this one (partial frames share the number)
  u64 finished_ns = 0;        // steady clock when it was finished (displayed frames only)
  std::vector<std::shared_ptr<EfbReadback>> readbacks;

  // Empties the frame for reuse, keeping the buffers' capacity.
  void clear() {
    vertices.clear();
    fast_vertices.clear();
    full_vertices.clear();
    indices.clear();
    uniforms.clear();
    fast_vert_uniforms.clear();
    lit_vert_uniforms.clear();
    matrix_palettes.clear();
    states.clear();
    draws.clear();
    clears.clear();
    copies.clear();
    commands.clear();
    uploads.clear();
    texels.clear();
    releases.clear();
    xfb = xfb_width = xfb_height = 0;
    xfb_aspect = 4.0f / 3.0f;
    efb_width = kEfbWidth;
    number = finished_ns = 0;
    readbacks.clear();
  }
};

// Receives finished frames (called on the thread that runs guest code).
class FrameOutput {
 public:
  virtual ~FrameOutput() = default;
  // Takes a frame; never blocks.
  virtual void submit(std::unique_ptr<Frame> frame) = 0;
  // Fast lock-free check before wait_for_room(); returning true skips timing
  // and wait overhead on every 32-byte gather-pipe burst.
  virtual bool has_room() const { return true; }
  // Whether the consumer handles GPU-transformed vertices (FastGpuVertex /
  // FullGpuVertex) and hardware backface culling. False keeps all vertices in
  // Frame::vertices (used by test_vertex_pipeline).
  virtual bool supports_gpu_vertices() const { return false; }
  // Blocks while the renderer is too far behind, which paces the game. Called
  // on the game's thread with no lock held.
  virtual void wait_for_room() {}
  // A rendered frame to reuse (its buffers keep their capacity), or nullptr.
  virtual std::unique_ptr<Frame> recycle() { return nullptr; }
};

}  // namespace gx
