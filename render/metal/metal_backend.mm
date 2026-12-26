// Native Apple-silicon Metal backend implementing pgr4::gfx::IBackend (macOS 14+).
//
// Architecture (Round 3 — single encode thread):
//   - Game thread: Draw() state decoding, shader translation, vertex/index/constant ring capture,
//     RT pass planning, queued Invalidates, parallel texture untiling into pooled staging slabs
//     inside Swap() (before Swap() returns, so guest RAM is never read after Swap()).
//   - Encode thread (QOS_CLASS_USER_INTERACTIVE, 2-packet ping-pong FrameQueue): applies queued
//     Invalidates & evictions, runs one batched blit for prepared textures, matches/requests PSOs,
//     waits on in_flight_sem_ / nextDrawable / pipelines, encodes passes & resolves, and presents.
//   - Offscreen (no CAMetalLayer) or PGR4_ENCODE_THREAD=0: runs synchronously on the calling thread.
//
// CAMetalLayer presentation and frame-pacing patterns are informed by
// zen-runtime/runtime/src/gpu/metal/renderer.mm and metal_present.mm (MIT License).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#import <QuartzCore/CAMetalLayer.h>
#import <dispatch/dispatch.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../frame_api.h"
#include "core/frame_pacer.h"
#include "core/frame_queue.h"
#include "core/graphics_settings.h"
#include "core/hd_hash.h"
#include "core/pipeline_state.h"
#include "core/primitive_conv.h"
#include "core/rt_tracker.h"
#include "core/screen.h"
#include "core/texture_staging.h"
#include "core/upload_ring.h"
#include "display_rate.h"
#include "metal_overlay.h"
#include "metal_pipelines.h"
#include "metal_resolve.h"
#include "metal_textures.h"
#include "metal_types.h"

namespace pgr4::metal {

namespace {

inline constexpr uint32_t kMaxFramesInFlight = 3;
inline constexpr uint32_t kPaceLatency = 4;  // game, encode, GPU and display hold one each; 3 leaves no room for a slow frame
inline constexpr uint64_t kInitialVertexRingBytes =
    128ull << 20;  // a race fills 64 MB; grows 2x if ever full
inline constexpr uint64_t kInitialIndexRingBytes = 32ull << 20;  // grows 2x if ever full
inline constexpr uint64_t kInitialConstRingBytes =
    64ull << 20;  // 5 frames (recording, encoding, 3 on the GPU) x ~10.2 MB; grows 2x
inline constexpr uint64_t kDefaultStagingSlabBytes = 16ull << 20;
inline constexpr uint64_t kStagingPoolTrimCapBytes = 64ull << 20;

struct RecordedDraw {
  // Draw fills the fetch and bool arrays before publishing the record.
  explicit RecordedDraw(const DecodedDrawState& state) : decoded(state) {}
  bool valid = false;
  DecodedDrawState decoded;
  uint32_t fetch[192];
  uint32_t bool_loop[40];
  uint64_t vs_float_offset = 0;
  uint64_t ps_float_offset = 0;
  uint64_t sys_hash = 0;
  uint64_t bool_loop_hash = 0;
  uint64_t fetch_hash = 0;
  uint32_t tex_slot_mask = 0;

  bool indexed = false;
  uint64_t index_ring_offset = 0;
  uint32_t index_count = 0;
  bool index_32bit = false;
  int32_t base_vertex = 0;

  const TranslatedShader* vs_tr = nullptr;
  const TranslatedShader* ps_tr = nullptr;
};

struct FramePacket {
  uint64_t frame_id = 0;
  FramePlan plan{};
  std::vector<SurfaceDesc> surfaces;
  std::vector<RecordedDraw> draws;
  std::vector<InvalidateRange> invalidations;
  std::vector<PreparedTextureKey> evicted_textures;
  std::vector<TextureUploadSpec> texture_uploads;
  std::vector<id<MTLBuffer>> staging_slabs;
  id<MTLBuffer> vertex_buf = nil;
  id<MTLBuffer> index_buf = nil;
  id<MTLBuffer> const_buf = nil;
  pgr4::gfx::SwapCall swap{};
  pgr4::gfx::GraphicsSettings graphics{};
  std::vector<OverlayRef> overlays;  // every SetOverlay of the frame: all textures count, the last is drawn
  bool reset_surfaces = false;
  bool scale_changed = false;
  bool msaa_changed = false;
  bool aniso_changed = false;
  uint32_t shaders_translated = 0;
  double translate_ms = 0.0;
  uint32_t game_skipped_draws = 0;

  void ResetForRecording() {
    frame_id = 0;
    plan.passes.clear();
    plan.resolves.clear();
    plan.ops.clear();
    plan.stats = {};
    surfaces.clear();
    draws.clear();
    invalidations.clear();
    evicted_textures.clear();
    texture_uploads.clear();
    staging_slabs.clear();
    vertex_buf = nil;
    index_buf = nil;
    const_buf = nil;
    swap = {};
    graphics = {};
    overlays.clear();
    reset_surfaces = false;
    scale_changed = false;
    msaa_changed = false;
    aniso_changed = false;
    shaders_translated = 0;
    translate_ms = 0.0;
    game_skipped_draws = 0;
  }
};

struct SurfaceGpu {
  id<MTLTexture> texture = nil;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t samples = 1;
  MetalPixelFormat format = MetalPixelFormat::kInvalid;
  bool memoryless = false;
};

struct RetiredBuffer {
  id<MTLBuffer> buffer = nil;
  uint64_t last_frame = 0;
};

// Game-thread-owned pooled shared MTLBuffer allocator for texture uploads (avoids per-texture
// newBufferWithLength: on 600+ texture bursts).
class MetalStagingPool {
 public:
  void Init(id<MTLDevice> device) { device_ = device; }

  void Shutdown() {
    slabs_.clear();
    total_bytes_ = 0;
    device_ = nil;
  }

  void Retire(uint64_t completed_frame) {
    for (Slab& s : slabs_) {
      if (s.last_used_frame <= completed_frame) {
        s.cursor = 0;
      }
    }
    if (total_bytes_ > kStagingPoolTrimCapBytes) {
      for (auto it = slabs_.begin();
           it != slabs_.end() && total_bytes_ > kStagingPoolTrimCapBytes;) {
        if (it->cursor == 0 && it->last_used_frame + 120u < completed_frame) {
          total_bytes_ -= it->capacity;
          it = slabs_.erase(it);
        } else {
          ++it;
        }
      }
    }
  }

  bool AllocateForUploads(uint64_t frame_id, uint64_t completed_frame,
                          std::vector<TextureUploadSpec>& uploads,
                          std::vector<id<MTLBuffer>>& out_slabs,
                          std::vector<uint8_t*>& out_ptrs) {
    out_slabs.clear();
    out_ptrs.clear();
    if (uploads.empty()) return true;

    for (Slab& s : slabs_) {
      if (s.last_used_frame <= completed_frame) {
        s.cursor = 0;
      }
    }

    uint64_t total_needed = 0;
    for (const TextureUploadSpec& up : uploads) {
      total_needed += (up.staging_bytes + 255u) & ~uint64_t(255u);
    }
    if (total_needed == 0) return true;

    // Prefer an existing slab with enough contiguous remaining space (zero MTLBuffer allocations).
    Slab* chosen = nullptr;
    for (Slab& s : slabs_) {
      const uint64_t aligned = (s.cursor + 255u) & ~uint64_t(255u);
      if (aligned + total_needed <= s.capacity) {
        chosen = &s;
        break;
      }
    }

    if (!chosen) {
      const uint64_t cap = std::max<uint64_t>(
          kDefaultStagingSlabBytes, (total_needed + 0xFFFFFu) & ~uint64_t(0xFFFFFu));
      id<MTLBuffer> buf = [device_ newBufferWithLength:cap options:MTLResourceStorageModeShared];
      if (!buf) return false;
      Slab s{};
      s.buffer = buf;
      s.ptr = static_cast<uint8_t*>(buf.contents);
      s.capacity = cap;
      s.cursor = 0;
      s.last_used_frame = frame_id;
      total_bytes_ += cap;
      slabs_.push_back(std::move(s));
      chosen = &slabs_.back();
    }

    out_slabs.push_back(chosen->buffer);
    out_ptrs.push_back(chosen->ptr);

    uint64_t off = (chosen->cursor + 255u) & ~uint64_t(255u);
    for (TextureUploadSpec& up : uploads) {
      up.slab_index = 0;
      up.staging_offset = off;
      off += (up.staging_bytes + 255u) & ~uint64_t(255u);
    }
    chosen->cursor = off;
    chosen->last_used_frame = frame_id;
    return true;
  }

 private:
  struct Slab {
    id<MTLBuffer> buffer = nil;
    uint8_t* ptr = nullptr;
    uint64_t capacity = 0;
    uint64_t cursor = 0;
    uint64_t last_used_frame = 0;
  };

  id<MTLDevice> device_ = nil;
  std::vector<Slab> slabs_;
  uint64_t total_bytes_ = 0;
};

// [CAMetalLayer nextDrawable] can block for a second when the window is covered or minimized, so it
// is always called from a helper block and the encode thread waits for it only a short time.
struct DrawableProbeState {
  CAMetalLayer* layer = nil;
  std::mutex mutex;  // guards everything below except `cancelled`
  std::condition_variable cv;
  id<CAMetalDrawable> drawable = nil;
  bool active = false;    // a helper block is inside nextDrawable
  bool occluded = false;  // the last wait ran out: do not wait again until a drawable arrives
  std::atomic<bool> cancelled{false};
};
inline constexpr std::chrono::milliseconds kDrawableWait{100};

// Shared atomic state updated by Metal's async addCompletedHandler callback so the callback
// never holds a raw pointer into MetalBackend across Shutdown/destruction.
struct GpuTimingState {
  std::atomic<uint64_t> completed_frame{0};
  std::atomic<uint64_t> last_gpu_ns{0};
};

class MetalBackend final : public pgr4::gfx::IBackend {
 public:
  MetalBackend() = default;
  ~MetalBackend() override { Shutdown(); }

  bool Init(const pgr4::gfx::BackendConfig& cfg) override {
    config_ = cfg;
    render_w_ = std::max(cfg.render_width, 1u);
    render_h_ = std::max(cfg.render_height, 1u);

    device_ = MTLCreateSystemDefaultDevice();
    if (!device_) {
      std::fprintf(stderr, "pgr4-metal: MTLCreateSystemDefaultDevice() returned nil\n");
      return false;
    }
    queue_ = [device_ newCommandQueue];
    if (!queue_) {
      std::fprintf(stderr, "pgr4-metal: newCommandQueue failed\n");
      return false;
    }

    if (cfg.metal_layer) {
      metal_layer_ = (__bridge CAMetalLayer*)cfg.metal_layer;
      metal_layer_.device = device_;
      metal_layer_.pixelFormat = MTLPixelFormatBGRA8Unorm;
      metal_layer_.framebufferOnly = YES;
      metal_layer_.maximumDrawableCount = kMaxFramesInFlight;
      metal_layer_.displaySyncEnabled = YES;
    }

    // Offscreen (no layer) and PGR4_ENCODE_THREAD=0 run synchronously on the calling thread.
    const char* env_enc = std::getenv("PGR4_ENCODE_THREAD");
    use_encode_thread_ = (metal_layer_ != nil) && !(env_enc && std::strcmp(env_enc, "0") == 0);

    uint32_t untile_threads = 0;
    if (const char* env_ut = std::getenv("PGR4_UNTILE_THREADS")) {
      int v = std::atoi(env_ut);
      if (v > 0 && v <= 16) untile_threads = static_cast<uint32_t>(v);
    }
    const char* env_prof = std::getenv("PGR4_PROFILE_LOG");
    profile_log_ = (env_prof && std::strcmp(env_prof, "0") != 0);

    auto env_enabled = [](const char* name) {
      const char* e = std::getenv(name);
      return !(e && std::strcmp(e, "0") == 0);
    };
    opt_const_alpha_ = env_enabled("PGR4_OPT_CONST_ALPHA");
    opt_direct_resolve_ = env_enabled("PGR4_OPT_DIRECT_RESOLVE");
    // Off: no measurable gain on the M1 (720p -0.1 ms, 1080p none).
    const char* swizzle = std::getenv("PGR4_OPT_SWIZZLE_RESOLVE");
    opt_swizzle_resolve_ = swizzle && std::strcmp(swizzle, "1") == 0;
    opt_present_fold_ = env_enabled("PGR4_OPT_PRESENT_FOLD");
    opt_encode_ = env_enabled("PGR4_OPT_ENCODE");
    tracker_.SetDirectResolveEnabled(opt_direct_resolve_);
    tracker_.SetSwizzleResolveEnabled(opt_swizzle_resolve_);

    in_flight_sem_ = dispatch_semaphore_create(kMaxFramesInFlight);

    MTLResourceOptions shared =
        MTLResourceStorageModeShared;  // cached: growing reads it back, 64 MB took 226 ms uncached
    vertex_buf_ = [device_ newBufferWithLength:kInitialVertexRingBytes options:shared];
    index_buf_ = [device_ newBufferWithLength:kInitialIndexRingBytes options:shared];
    const_buf_ = [device_ newBufferWithLength:kInitialConstRingBytes options:shared];
    if (!vertex_buf_ || !index_buf_ || !const_buf_) {
      std::fprintf(stderr, "pgr4-metal: failed to allocate shared ring buffers\n");
      return false;
    }
    vertex_ptr_ = static_cast<uint8_t*>(vertex_buf_.contents);
    index_ptr_ = static_cast<uint8_t*>(index_buf_.contents);
    const_ptr_ = static_cast<uint8_t*>(const_buf_.contents);

    vertex_cache_.Init(kInitialVertexRingBytes);
    index_cache_.Init(kInitialIndexRingBytes);
    // Reserve the first 4 KB of const_buf_ as permanent zeros for null constant blocks.
    std::memset(const_ptr_, 0, ConstantRingUploader::kZeroBlockBytes);
    const_uploader_.Init(kInitialConstRingBytes);

    staging_pool_.Init(device_);
    tex_residency_.Reset();
    untile_pool_.Init(untile_threads);

    if (!textures_.Init(device_)) return false;
    // Hashed also while HD textures are off, so that switching them on needs no reload.
    untile_pool_.SetHash(textures_.OpenHdPack(cfg.hd_pack) ? HdContentHash : nullptr);
    if (!resolver_.Init(device_)) return false;
    const bool sync_mode = (metal_layer_ == nil);
    pipelines_.SetShaderList(cfg.shader_list);
    if (!pipelines_.Init(device_, cfg.pipeline_cache_dir, sync_mode)) return false;

    textures_.SetResolvedLookup([this](const TextureKey& key, ResolvedTextureMatch& out) {
      return resolver_.Find(key, out);
    });

    if (metal_layer_ != nil) {
      drawable_probe_ = std::make_shared<DrawableProbeState>();
      drawable_probe_->layer = metal_layer_;
      uint32_t latency = cfg.pace ? kPaceLatency : 0;
      if (const char* e = std::getenv("PGR4_LATENCY"); cfg.pace && e && *e >= '1' && *e <= '5')
        latency = static_cast<uint32_t>(*e - '0');
      pacer_ = std::make_shared<FramePacer>(latency);
      RequestDisplayRate(metal_layer_);
    }

    frame_queue_.PacketAt(0).draws.reserve(8192);
    frame_queue_.PacketAt(1).draws.reserve(8192);
    frame_queue_.Init(use_encode_thread_, [this](FramePacket& pkt) { EncodeFrame(pkt); });

    active_graphics_ = {};
    pending_graphics_ = {};
    pending_graphics_dirty_ = false;
    frame_has_work_ = false;
    tracker_.SetRenderDimensions(render_w_, render_h_);
    tracker_.SetGraphics(active_graphics_);
    tracker_.BeginFrame();
    vertex_cache_.BeginFrame(current_frame_, 0);
    index_cache_.BeginFrame(current_frame_, 0);
    const_uploader_.BeginFrame(0);
    initialized_ = true;
    return true;
  }

  void Draw(const pgr4::gfx::DrawCall& draw) override {
    if (!initialized_) return;
    frame_has_work_ = true;

    // 1. Decode register state & shader options through multi-level DrawStateCache.
    const_uploader_.Prefetch(const_ptr_);
#if defined(__clang__) || defined(__GNUC__)
    // Use the preceding translation only to predict which input lines
    // will be gathered. Upload below always uses the current map and data.
    auto hint = [](const TranslatedShader* last, uint64_t hash, const uint32_t* data) {
      if (!last || last->key.ucode_hash != hash || !data) return;
      const auto& map = last->result.float_constant_map;
      if (map.empty()) {
        for (unsigned i = 0; i < std::min(last->result.float_constants, 256u); i += 8)
          __builtin_prefetch(data + 4 * i);
      } else {
        for (size_t i = 0; i < map.size(); i += 4) __builtin_prefetch(data + 4 * map[i]);
        __builtin_prefetch(data + 4 * map.back());
      }
    };
    hint(last_vs_tr_, draw.vs.hash, draw.state.vs_float.data);
    hint(last_ps_tr_, draw.ps.hash, draw.state.ps_float.data);
#endif
    bool full_hit = false;
    const DecodedDrawState& cached = state_cache_.Decode(draw, render_w_, render_h_, &full_hit);
    if (!cached.valid) {
      LogGameSkipOnce(cached.error ? cached.error : "invalid draw state");
      return;
    }
    if (cached.skip) return;

    if (draw.vs.hash == 0) {
      LogGameSkipOnce("draw missing vertex shader");
      return;
    }

    auto& draws = frame_queue_.RecordingPacket().draws;
    const uint32_t draw_idx = static_cast<uint32_t>(draws.size());
    const bool reuse = full_hit && last_sh_valid_ && last_refined_valid_;
    RecordedDraw& rec = draws.emplace_back(reuse ? last_refined_decoded_ : cached);

    // 2. Translate shaders synchronously on the game thread while ucode pointers are valid.
    const TranslatedShader* vs_tr = nullptr;
    const TranslatedShader* ps_tr = nullptr;
    uint32_t ps_exports = 0;
    bool ps_writes_depth = false;
    if (reuse) {
      rec.decoded.primitive = cached.primitive;
      vs_tr = last_vs_tr_;
      ps_tr = last_ps_tr_;
      ps_exports = last_ps_exports_;
      ps_writes_depth = last_ps_writes_depth_;
    } else {
      last_refined_valid_ = false;  // an early return below must not leave the older draw's state
      // Translate's immutable entries live until shutdown. A changed fetch
      // address or blend state need not change either translation key.
      auto lookup = [&](const auto& ref, const auto& options, uint64_t hash,
                        const TranslatedShader* last) {
        if (last && hash && last->key == ShaderCacheKey{ref.hash, hash}) return last;
        return pipelines_.Translate(ref, options, hash);
      };
      vs_tr = lookup(draw.vs, rec.decoded.vs_options, rec.decoded.pipeline.vs_options_hash, last_vs_tr_);
      if (!vs_tr || !vs_tr->result.ok) {
        draws.pop_back();
        LogGameSkipOnce("vertex shader translation failed");
        return;
      }
      if (draw.ps.hash != 0 && rec.decoded.rasterization && rec.decoded.pipeline.ps_hash != 0) {
        if (opt_const_alpha_ && rec.decoded.ps_options.alpha_func < 7u) {
          auto it = ps_alpha_cache_.find(draw.ps.hash);
          if (it == ps_alpha_cache_.end()) {
            it = ps_alpha_cache_
                     .emplace(draw.ps.hash,
                              AnalyzePixelShaderConstantAlpha(draw.ps.ucode, draw.ps.dwords))
                     .first;
          }
          bool always_kill = false;
          if (TryFoldConstantAlphaTest(rec.decoded, it->second, always_kill) && always_kill) {
            draws.pop_back();
            return;
          }
        }
        ps_tr = lookup(draw.ps, rec.decoded.ps_options, rec.decoded.pipeline.ps_options_hash, last_ps_tr_);
        if (!ps_tr || !ps_tr->result.ok) {
          draws.pop_back();
          LogGameSkipOnce("pixel shader translation failed");
          return;
        }
        ps_exports = ps_tr->result.color_exports;
        ps_writes_depth = ps_tr->result.writes_depth;
      }
      if (ps_exports != 0xFu || ps_writes_depth) {
        RefineDrawStateForPixelExports(rec.decoded, draw.state.regs, ps_exports, ps_writes_depth);
        if (rec.decoded.skip) {
          draws.pop_back();
          return;
        }
      }
      last_sh_valid_ = true;
      last_vs_tr_ = vs_tr;
      last_ps_tr_ = ps_tr;
      last_ps_exports_ = ps_exports;
      last_ps_writes_depth_ = ps_writes_depth;
      last_refined_valid_ = true;
      last_refined_decoded_ = rec.decoded;
      // A full decode hit only replaces the primitive. Store the hash with
      // the refined state before any failure path in the upload steps.
      last_sys_hash_ = HashBytes64(&rec.decoded.sys_constants, sizeof(rec.decoded.sys_constants));
    }
    rec.sys_hash = last_sys_hash_;

    // 3. Snapshot ephemeral guest memory (vertices, indices, trimmed constants) per LIFETIME rule.
    //    All three backing buffers grow cleanly if full so no draw is ever skipped.
    rec.vs_tr = vs_tr;
    rec.ps_tr = ps_tr;
    rec.base_vertex = draw.base_vertex;

    const uint32_t vb_gen = vertex_cache_.Generation();
    if (last_vb_valid_ && draw.state.fetch.version != 0 &&
        draw.state.fetch.version == last_vb_fetch_ver_ && vb_gen == last_vb_gen_ &&
        vs_tr->result.vertex_fetch_slots[0] == last_vb_slots_[0] &&
        vs_tr->result.vertex_fetch_slots[1] == last_vb_slots_[1] &&
        vs_tr->result.vertex_fetch_slots[2] == last_vb_slots_[2]) {
      std::memcpy(rec.fetch, last_vb_patched_, sizeof(rec.fetch));
      rec.fetch_hash = last_vb_fetch_hash_;
    } else {
      if (draw.state.fetch.data) {
        std::memcpy(rec.fetch, draw.state.fetch.data, sizeof(rec.fetch));
      } else {
        std::memset(rec.fetch, 0, sizeof(rec.fetch));
      }
      auto grow_vb = [this](uint64_t new_cap) -> uint8_t* {
        return GrowSharedBuffer(vertex_buf_, vertex_ptr_, new_cap);
      };
      if (!vertex_cache_.CopyAndPatchVertexFetches(config_.memory.physical, config_.memory.size,
                                                   vertex_ptr_, vs_tr->result.vertex_fetch_slots,
                                                   rec.fetch, nullptr, grow_vb)) {
        draws.pop_back();
        LogGameSkipOnce("vertex fetch copy out of range or vertex buffer allocation failed");
        return;
      }
      rec.fetch_hash = HashPatchedFetch(rec.fetch, last_vb_valid_ ? last_vb_patched_ : nullptr,
                                        last_vb_prefix_);
      if (draw.state.fetch.version != 0) {
        last_vb_valid_ = true;
        last_vb_fetch_ver_ = draw.state.fetch.version;
        last_vb_gen_ = vertex_cache_.Generation();
        std::memcpy(last_vb_slots_, vs_tr->result.vertex_fetch_slots, sizeof(last_vb_slots_));
        std::memcpy(last_vb_patched_, rec.fetch, sizeof(last_vb_patched_));
        last_vb_fetch_hash_ = rec.fetch_hash;
      } else {
        last_vb_valid_ = false;
      }
    }

    if (draw.state.bool_loop.data) {
      std::memcpy(rec.bool_loop, draw.state.bool_loop.data, sizeof(rec.bool_loop));
    } else {
      std::memset(rec.bool_loop, 0, sizeof(rec.bool_loop));
    }
    auto grow_cb = [this](uint64_t new_cap) -> uint8_t* {
      return GrowSharedBuffer(const_buf_, const_ptr_, new_cap);
    };
    if (!const_uploader_.Upload(false, vs_tr->key.Hash(), draw.state.vs_float,
                                vs_tr->result.float_constants, vs_tr->result.float_constant_map,
                                const_ptr_, rec.vs_float_offset, grow_cb)) {
      draws.pop_back();
      LogGameSkipOnce("vertex constant ring allocation failed");
      return;
    }
    if (ps_tr) {
      if (!const_uploader_.Upload(true, ps_tr->key.Hash(), draw.state.ps_float,
                                  ps_tr->result.float_constants, ps_tr->result.float_constant_map,
                                  const_ptr_, rec.ps_float_offset, grow_cb)) {
        draws.pop_back();
        LogGameSkipOnce("pixel constant ring allocation failed");
        return;
      }
    } else {
      rec.ps_float_offset = 0;
    }

    rec.bool_loop_hash = (draw.state.bool_loop.version != 0)
                             ? (draw.state.bool_loop.version ^ 0xA5A5A5A5A5A5A5A5ull)
                             : HashBytes64(rec.bool_loop, sizeof(rec.bool_loop));

    if (rec.decoded.primitive.needs_index_conversion) {
      const bool reset_ena =
          (xenos::ReadReg(draw.state.regs, xenos::reg_idx::kPA_SU_SC_MODE_CNTL) & (1u << 21)) != 0;
      const uint32_t reset_idx =
          xenos::ReadReg(draw.state.regs, xenos::reg_idx::kVGT_MULTI_PRIM_IB_RESET_INDX);
      const bool prov_last =
          (xenos::ReadReg(draw.state.regs, xenos::reg_idx::kPA_SU_SC_MODE_CNTL) & (1u << 19)) != 0;
      IndexBufferCache::CachedEntry ib{};
      bool hit = false;
      auto grow_ib = [this](uint64_t new_cap) -> uint8_t* {
        return GrowSharedBuffer(index_buf_, index_ptr_, new_cap);
      };
      if (!index_cache_.Acquire(rec.decoded.primitive,
                                static_cast<xenos::PrimitiveType>(draw.primitive), draw.count,
                                draw.index_format, draw.index_address, config_.memory.physical,
                                config_.memory.size, static_cast<xenos::Endian>(draw.index_endian),
                                reset_ena, reset_idx, prov_last, index_ptr_, ib, hit, grow_ib)) {
        draws.pop_back();
        LogGameSkipOnce("index buffer conversion failed or index buffer allocation failed");
        return;
      }
      if (ib.out_index_count == 0) {
        draws.pop_back();
        return;
      }
      rec.indexed = true;
      rec.index_ring_offset = ib.ring_offset;
      rec.index_count = ib.out_index_count;
      rec.index_32bit = ib.out_32bit;
    }

    // 4. Record draw into RenderTargetTracker (pipelines are matched on the encode thread).
    uint32_t texture_slots = 0;
    for (const auto& tb : vs_tr->result.textures) texture_slots |= 1u << (tb.fetch_slot & 31u);
    if (ps_tr) {
      for (const auto& tb : ps_tr->result.textures) texture_slots |= 1u << (tb.fetch_slot & 31u);
    }
    rec.tex_slot_mask = texture_slots;
    DrawPassHints pass_hints{};
    if (opt_direct_resolve_) {
      pass_hints.valid = true;
      const ColorAttachmentDesc& ca0 = rec.decoded.pipeline.color[0];
      if (ca0.blend_enable) {
        auto reads_da = [](MetalBlendFactor f) {
          return f == MetalBlendFactor::kDstAlpha || f == MetalBlendFactor::kOneMinusDstAlpha ||
                 f == MetalBlendFactor::kSrcAlphaSaturated;
        };
        pass_hints.reads_dst_alpha = reads_da(ca0.src_rgb) || reads_da(ca0.dst_rgb) ||
                                     reads_da(ca0.src_alpha) || reads_da(ca0.dst_alpha);
      } else if (rec.decoded.primitive.rect_list && !rec.indexed && rec.base_vertex == 0 &&
                 !rec.decoded.depth_stencil.depth_enable &&
                 !rec.decoded.depth_stencil.stencil_enable &&
                 !rec.decoded.pipeline.alpha_to_coverage && !(ps_tr && ps_tr->result.kills) &&
                 (ca0.write_mask & 0x7u) == 0x7u) {
        auto vit = vs_rect_cache_.find(draw.vs.hash);
        if (vit == vs_rect_cache_.end()) {
          vit = vs_rect_cache_
                    .emplace(draw.vs.hash, AnalyzePassthroughRectVS(draw.vs.ucode, draw.vs.dwords))
                    .first;
        }
        if (VerifyFullscreenRectCoverage(vit->second, rec.fetch, vertex_ptr_,
                                         vertex_cache_.Capacity(), rec.decoded, render_w_,
                                         render_h_)) {
          pass_hints.full_rgb_overwrite = true;
          pass_hints.full_rgba_overwrite = ((ca0.write_mask & 0xFu) == 0xFu);
        }
      }
    }
    if (tracker_.RecordDraw(draw, draw_idx, ps_exports, texture_slots, pass_hints) == UINT32_MAX) {
      draws.pop_back();
      return;
    }
    rec.valid = true;
  }

  void Clear(const pgr4::gfx::ClearCall& clear) override {
    if (!initialized_) return;
    frame_has_work_ = true;
    tracker_.RecordClear(clear);
  }

  void Resolve(const pgr4::gfx::ResolveCall& resolve) override {
    if (!initialized_) return;
    frame_has_work_ = true;
    tracker_.RecordResolve(resolve, resolve_seq_++);
  }

  void Invalidate(uint32_t address, uint32_t size) override {
    if (!initialized_ || size == 0) return;
    // Requirement 4: vertex & index caches invalidate at once on the game thread;
    // texture & resolved caches are owned by the encode thread and invalidated in call order
    // when this frame packet begins encoding (never touching an in-flight earlier frame).
    vertex_cache_.Invalidate(address, size);
    index_cache_.Invalidate(address, size);
    frame_queue_.RecordingPacket().invalidations.push_back({address, size});
  }

  void PrepareShader(const pgr4::gfx::ShaderRef& shader, bool pixel) override {
    if (initialized_) pipelines_.Prepare(shader, pixel);
  }

  void SetGraphics(const pgr4::gfx::GraphicsSettings& settings) override {
    if (!initialized_) return;
    const pgr4::gfx::GraphicsSettings clean = SanitizeGraphicsSettings(settings);
    if (GraphicsSettingsEqual(clean, pending_graphics_)) return;
    pending_graphics_ = clean;
    pending_graphics_dirty_ = true;
    // Requirement 6: start building main-scene pipelines for the new MSAA sample count in the
    // background immediately so switching does not hitch the race.
    pipelines_.SetSceneMsaa(clean.msaa);
    // If no commands have been recorded for the current frame yet (e.g. right after Init() or
    // between Swap() and frame N+1), apply immediately; mid-frame changes wait for next Swap().
    if (!frame_has_work_) {
      ApplyPendingGraphicsForNextFrame();
    }
  }

  void SetOverlay(std::shared_ptr<const pgr4::gfx::OverlayFrame> overlay) override {
    if (initialized_) frame_queue_.RecordingPacket().overlays.push_back(std::move(overlay));
  }

  void Swap(const pgr4::gfx::SwapCall& swap) override {
    if (!initialized_) return;
    const auto swap_t0 = std::chrono::steady_clock::now();

    const uint64_t frame_id = current_frame_;
    const uint64_t done_before = gpu_state_->completed_frame.load(std::memory_order_acquire);

    FramePacket& pkt = frame_queue_.RecordingPacket();
    pkt.frame_id = frame_id;
    pkt.swap = swap;
    pkt.graphics = active_graphics_;
    const uint32_t front_base_page = (swap.front_fetch[1] >> 12) & 0x1FFFFu;
    pkt.plan = tracker_.FinalizeFrame(front_base_page);
    pkt.surfaces = tracker_.Surfaces();

    // Requirement 3 & 4: apply this frame's queued invalidations to the game-thread residency +
    // shadow-resolved tracker in exact call order, collect budget evictions, and untile every new
    // or dirty guest texture needed by this frame BEFORE Swap() returns!
    for (const InvalidateRange& inv : pkt.invalidations) {
      tex_residency_.Invalidate(inv.address, inv.size);
    }
    pkt.evicted_textures.clear();
    tex_residency_.CollectEvictions(done_before, pkt.evicted_textures);
    pkt.texture_uploads.clear();
    tex_residency_.BeginFrameScan();

    uint64_t last_scan_fetch_hash = 0;
    const TranslatedShader* last_scan_vs = nullptr;
    const TranslatedShader* last_scan_ps = nullptr;
    bool have_last_scan = false;

    for (const FrameOp& op : pkt.plan.ops) {
      if (op.kind == FrameOp::Kind::kResolve) {
        const ResolveOp& rop = pkt.plan.resolves[op.index];
        tex_residency_.RegisterShadowResolve(rop.dest, rop.source_is_depth);
        have_last_scan = false;
        continue;
      }
      const RenderPassPlan& pass = pkt.plan.passes[op.index];
      for (const PassCommand& cmd : pass.commands) {
        if (cmd.kind != PassCommand::Kind::kDraw || cmd.draw_index >= pkt.draws.size()) continue;
#if defined(__clang__) || defined(__GNUC__)
        // Commands normally walk the packet in order. Hint the next records
        // without assuming that order for any of the residency decisions.
        if (size_t(cmd.draw_index) + 8 < pkt.draws.size()) {
          const auto& ahead = pkt.draws[cmd.draw_index + 8];
          __builtin_prefetch(&ahead.valid);
          __builtin_prefetch(ahead.fetch);
          __builtin_prefetch(&ahead.tex_slot_mask);
          __builtin_prefetch(&ahead.ps_tr);
        }
#endif
        const RecordedDraw& rec = pkt.draws[cmd.draw_index];
        if (!rec.valid || rec.tex_slot_mask == 0) continue;
        if (have_last_scan && rec.fetch_hash == last_scan_fetch_hash &&
            rec.vs_tr == last_scan_vs && rec.ps_tr == last_scan_ps) {
          continue;
        }
        if (rec.vs_tr) {
          for (const auto& tb : rec.vs_tr->result.textures) {
            if (tb.fetch_slot >= 32) continue;
            tex_residency_.CheckFetch(rec.fetch + tb.fetch_slot * 6u, tb.kind, frame_id,
                                      pkt.texture_uploads);
          }
        }
        if (rec.ps_tr) {
          for (const auto& tb : rec.ps_tr->result.textures) {
            if (tb.fetch_slot >= 32) continue;
            tex_residency_.CheckFetch(rec.fetch + tb.fetch_slot * 6u, tb.kind, frame_id,
                                      pkt.texture_uploads);
          }
        }
        last_scan_fetch_hash = rec.fetch_hash;
        last_scan_vs = rec.vs_tr;
        last_scan_ps = rec.ps_tr;
        have_last_scan = true;
      }
      for (uint32_t i = 0; i < 4u; ++i) {
        if (pass.color[i].has_tile_resolve) {
          tex_residency_.RegisterShadowResolve(pass.color[i].tile_resolve_dest, false);
          have_last_scan = false;
        }
        if (pass.color[i].has_direct_resolve) {
          tex_residency_.RegisterShadowResolve(pass.color[i].direct_resolve_dest, false);
          have_last_scan = false;
        }
      }
      if (pass.depth.has_tile_resolve) {
        tex_residency_.RegisterShadowResolve(pass.depth.tile_resolve_dest, true);
        have_last_scan = false;
      }
    }
    tex_residency_.CheckFetch(swap.front_fetch, pgr4::gfx::TextureKind::k2D, frame_id,
                              pkt.texture_uploads);

    double untile_ms = 0.0;
    const size_t num_uploads = pkt.texture_uploads.size();
    if (!pkt.texture_uploads.empty()) {
      const auto ut0 = std::chrono::steady_clock::now();
      std::vector<uint8_t*> slab_ptrs;
      if (staging_pool_.AllocateForUploads(frame_id, done_before, pkt.texture_uploads,
                                           pkt.staging_slabs, slab_ptrs)) {
        untile_pool_.Execute(config_.memory, pkt.texture_uploads, slab_ptrs);
      } else {
        tex_residency_.MarkDirty(pkt.texture_uploads);
        pkt.texture_uploads.clear();
        pkt.staging_slabs.clear();
        LogGameSkipOnce("texture staging buffer allocation failed");
      }
      untile_ms =
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ut0).count();
    }

    // Lock vertex/index/constant ring watermarks for `frame_id` and capture strong MTLBuffer refs.
    vertex_cache_.EndFrame(frame_id);
    index_cache_.EndFrame(frame_id);
    const_uploader_.EndFrame(frame_id);

    pkt.vertex_buf = vertex_buf_;
    pkt.index_buf = index_buf_;
    pkt.const_buf = const_buf_;
    pkt.shaders_translated = pipelines_.ShadersTranslated();
    pkt.translate_ms = pipelines_.TranslateMs();
    pkt.game_skipped_draws = game_skipped_draws_;

    // Hand packet to encode thread (waits first if previous frame is still encoding).
    uint64_t wait_ns = 0;
    frame_queue_.Submit(&wait_ns);
    {
      std::lock_guard<std::mutex> lk(stats_mutex_);
      last_stats_.untile_ms += untile_ms;
      last_stats_.submit_wait_ms += double(wait_ns) * 1e-6;
    }

    // Prepare the recycled packet & ring allocators for the next frame on the game thread.
    ++current_frame_;
    const uint64_t done = gpu_state_->completed_frame.load(std::memory_order_acquire);
    vertex_cache_.BeginFrame(current_frame_, done);
    index_cache_.BeginFrame(current_frame_, done);
    const_uploader_.BeginFrame(done);
    staging_pool_.Retire(done);
    retired_buffers_.erase(std::remove_if(retired_buffers_.begin(), retired_buffers_.end(),
                                          [done](const RetiredBuffer& r) {
                                            return r.last_frame <= done;
                                          }),
                           retired_buffers_.end());

    frame_queue_.RecordingPacket().ResetForRecording();
    resolve_seq_ = 0;
    game_skipped_draws_ = 0;
    last_vb_valid_ = false;
    frame_has_work_ = false;
    if (pending_graphics_dirty_) {
      ApplyPendingGraphicsForNextFrame();
    }
    tracker_.BeginFrame();

    const double swap_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - swap_t0)
            .count();
    const double wait_ms = double(wait_ns) * 1e-6;
    if (pacer_) {
      if (current_frame_ % 60 == 0) RequestDisplayRate(metal_layer_);
      pacer_->WaitToBegin(current_frame_, ChoosePace(swap.interval, swap.seconds, display_rate.load(),
                                                     display_variable.load()));
    }
    if (profile_log_ || (num_uploads >= 32 && untile_ms > 5.0)) {
      std::fprintf(stderr,
                   "pgr4-metal: frame %llu swap=%.2f ms (wait=%.2f ms, untile=%.2f ms for %zu "
                   "textures on %u threads)\n",
                   static_cast<unsigned long long>(frame_id), swap_ms, wait_ms, untile_ms,
                   num_uploads, untile_pool_.ThreadCount());
    }
  }

  uint64_t SubmittedFrame() const override {
    return submitted_frame_.load(std::memory_order_acquire);
  }

  uint64_t CompletedFrame() const override {
    return gpu_state_->completed_frame.load(std::memory_order_acquire);
  }

  bool ReadFrame(std::vector<uint8_t>& rgba, uint32_t& width, uint32_t& height) override {
    if (!initialized_) return false;
    bool ok = false;
    frame_queue_.RunOnEncodeThread([&] {
      if (last_cb_) {
        [last_cb_ waitUntilCompleted];
      }

      if (metal_layer_ != nil && last_front_tex_ != nil) {
        const uint32_t out_w = std::max<uint32_t>(uint32_t(last_front_tex_.width), 1u);
        const uint32_t out_h = std::max<uint32_t>(uint32_t(last_front_tex_.height), 1u);
        EnsureOffscreenTarget(out_w, out_h);
        if (!offscreen_rgba_) return;
        @autoreleasepool {
          id<MTLCommandBuffer> cb = [queue_ commandBuffer];
          pgr4::gfx::GraphicsSettings bilinear_only{};
          EncodePresentPass(cb, last_front_tex_, offscreen_rgba_, last_swap_w_, last_swap_h_,
                            bilinear_only, nullptr, last_front_exp_scale_, last_front_present_flags_);
          [cb commit];
          [cb waitUntilCompleted];
        }
      }

      if (!offscreen_rgba_) return;
      width = uint32_t(offscreen_rgba_.width);
      height = uint32_t(offscreen_rgba_.height);
      rgba.resize(size_t(width) * height * 4u);
      [offscreen_rgba_ getBytes:rgba.data()
                    bytesPerRow:size_t(width) * 4u
                     fromRegion:MTLRegionMake2D(0, 0, width, height)
                    mipmapLevel:0];
      ok = true;
    });
    return ok;
  }

  pgr4::gfx::BackendStats Stats() const override {
    std::lock_guard<std::mutex> lk(stats_mutex_);
    pgr4::gfx::BackendStats s = last_stats_;
    s.gpu_ms = static_cast<double>(gpu_state_->last_gpu_ns.load(std::memory_order_relaxed)) * 1e-6;
    if (pacer_) {
      const FramePacer::Counters c = pacer_->Read();
      s.shown = c.shown, s.late = c.late, s.pace_wait_ms = c.wait_ms;
    }
    return s;
  }

 private:
  void Shutdown() {
    if (!initialized_) return;
    if (pacer_) pacer_->Stop();
    if (drawable_probe_) {
      // Signal cancellation atomically before joining the encode thread; do NOT mutate the
      // drawable_probe_ shared_ptr itself while the encode thread may still read it.
      drawable_probe_->cancelled.store(true, std::memory_order_release);
    }
    // Drain and join the encode thread (waiting for last GPU command buffer on the encode thread).
    frame_queue_.Shutdown([this] {
      if (last_cb_) {
        [last_cb_ waitUntilCompleted];
        last_cb_ = nil;
      }
    });
    if (drawable_probe_) {
      {
        std::lock_guard<std::mutex> lk(drawable_probe_->mutex);
        drawable_probe_->cancelled.store(true, std::memory_order_release);
        drawable_probe_->drawable = nil;
      }
      drawable_probe_.reset();
    }
    untile_pool_.Shutdown();
    textures_.CloseHdPack();
    // Both game and encode threads have stopped: safe to shut down MetalPipelineCache.
    pipelines_.Shutdown();
    frame_queue_.PacketAt(0).ResetForRecording();
    frame_queue_.PacketAt(1).ResetForRecording();
    staging_pool_.Shutdown();
    surfaces_.clear();
    frame_psos_.clear();
    pass_tex_bindings_.clear();
    for (auto& e : pass_tex_cache_) {
      e.tex = nil;
      e.samp = nil;
      e.gen = 0;
    }
    retired_buffers_.clear();
    metalfx_scaler_ = nil;
    metalfx_out_ = nil;
    offscreen_rgba_ = nil;
    last_front_tex_ = nil;
    initialized_ = false;
  }

  // Game thread: commits pending_graphics_ at frame boundary so mid-frame calls take effect cleanly
  // after Swap() without tearing a frame, and flags the next packet so the encode thread releases
  // stale surfaces, resolved images, samplers, and pipelines (Requirement 5).
  void ApplyPendingGraphicsForNextFrame() {
    const pgr4::gfx::GraphicsSettings next = pending_graphics_;
    const bool scale_changed = (next.render_scale != active_graphics_.render_scale);
    const bool msaa_changed = (next.msaa != active_graphics_.msaa);
    const bool aniso_changed = (next.anisotropy != active_graphics_.anisotropy);
    active_graphics_ = next;
    pending_graphics_dirty_ = false;

    tracker_.SetGraphics(active_graphics_);
    FramePacket& rec = frame_queue_.RecordingPacket();
    if (scale_changed || msaa_changed) {
      tracker_.Reset();
      rec.reset_surfaces = true;
    }
    if (scale_changed) rec.scale_changed = true;
    if (msaa_changed) rec.msaa_changed = true;
    if (aniso_changed) rec.aniso_changed = true;
  }

  void LogGameSkipOnce(const char* reason) {
    ++game_skipped_draws_;
    if (game_logged_skips_.insert(reason).second) {
      std::fprintf(stderr, "pgr4-metal: skipped draw: %s\n", reason);
    }
  }

  void LogEncodeSkipOnce(const char* reason, uint32_t& encode_skipped) {
    ++encode_skipped;
    if (encode_logged_skips_.insert(reason).second) {
      std::fprintf(stderr, "pgr4-metal: skipped draw: %s\n", reason);
    }
  }

  // Game thread: allocates a larger shared MTLBuffer, copies [0, old_len) so all existing offsets
  // stay valid, and keeps the old MTLBuffer alive until earlier in-flight GPU frames finish.
  uint8_t* GrowSharedBuffer(id<MTLBuffer> __strong& buf, uint8_t*& ptr, uint64_t new_cap) {
    MTLResourceOptions shared =
        MTLResourceStorageModeShared;  // cached: growing reads it back, 64 MB took 226 ms uncached
    id<MTLBuffer> next = [device_ newBufferWithLength:new_cap options:shared];
    if (!next) return nullptr;
    uint8_t* next_ptr = static_cast<uint8_t*>(next.contents);
    if (buf && ptr) {
      const uint64_t copy_bytes = std::min<uint64_t>(buf.length, new_cap);
      const auto t0 = std::chrono::steady_clock::now();
      std::memcpy(next_ptr, ptr, copy_bytes);
      std::fprintf(
          stderr, "pgr4-metal: buffer grown to %llu MB, copy took %.1f ms\n",
          static_cast<unsigned long long>(new_cap >> 20),
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
      retired_buffers_.push_back({buf, current_frame_});
    }
    buf = next;
    ptr = next_ptr;
    return next_ptr;
  }

  // Encode thread: the next drawable, or nil when the window is covered or minimized. Waits at
  // most kDrawableWait, once; after that frames are only encoded until a drawable arrives.
  id<CAMetalDrawable> AcquireDrawableForPresent() {
    if (!metal_layer_ || !drawable_probe_) return nil;
    std::shared_ptr<DrawableProbeState> probe = drawable_probe_;
    if (probe->cancelled.load(std::memory_order_acquire)) return nil;

    std::unique_lock<std::mutex> lk(probe->mutex);
    if (probe->drawable == nil && !probe->active) {
      probe->active = true;
      dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
        @autoreleasepool {
          id<CAMetalDrawable> d = nil;
          if (!probe->cancelled.load(std::memory_order_acquire)) d = [probe->layer nextDrawable];
          std::lock_guard<std::mutex> probe_lk(probe->mutex);
          if (!probe->cancelled.load(std::memory_order_acquire)) probe->drawable = d;
          probe->active = false;
          probe->cv.notify_all();
        }
      });
    }
    if (probe->drawable == nil && !probe->occluded) {
      probe->cv.wait_for(lk, kDrawableWait,
                         [&] { return probe->drawable != nil || !probe->active; });
    }
    id<CAMetalDrawable> d = probe->drawable;
    probe->drawable = nil;
    probe->occluded = (d == nil);
    return d;
  }

  // Encode thread. SDL's Metal view keeps the drawable at the window's real pixels and follows every change
  // of size and display (SDL_cocoametalview.m), so nothing here writes drawableSize: this only looks.
  void LogScreen(id<MTLTexture> drawable, id<MTLTexture> front) {
    const uint32_t w = uint32_t(drawable.width), h = uint32_t(drawable.height);
    g_screen.drawable.store(uint64_t(w) << 32 | h, std::memory_order_relaxed);
    const PicturePlacement place = PlacePicture(last_swap_w_, last_swap_h_, w, h,
                                                g_screen.fill.load(std::memory_order_relaxed));
    const CGSize points = metal_layer_.bounds.size;
    ScreenShape shape;
    shape.points_w = points.width, shape.points_h = points.height;
    shape.scale = metal_layer_.contentsScale;
    shape.drawable_w = w, shape.drawable_h = h;
    shape.picture_w = place.width, shape.picture_h = place.height;
    shape.rendered_w = front ? uint32_t(front.width) : 0, shape.rendered_h = front ? uint32_t(front.height) : 0;
    if (screen_log_.Changed(shape)) std::fprintf(stderr, "%s\n", shape.Line().c_str());
  }

  static double MsSince(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
  }

  // Encode thread: encodes and commits one complete FramePacket.
  void EncodeFrame(FramePacket& pkt) {
    const auto enc_t0 = std::chrono::steady_clock::now();
    const uint64_t frame_id = pkt.frame_id;
    uint32_t encode_skipped = 0;
    @autoreleasepool {
      RunDeferredFront(pkt.plan);
    }

    // 0. Release stale resources after settings changes (Requirement 5).
    //    Old MTLTextures / MTLSamplerStates / MTLRenderPipelineStates already bound on earlier
    //    in-flight MTLCommandBuffers are retained by Metal/ARC until the GPU finishes them.
    if (pkt.reset_surfaces) {
      surfaces_.clear();
    }
    // Resolved images stay until they are resolved again (see ResolvedImageRegistry), only old views go.
    if (pkt.scale_changed) textures_.ClearResolvedViews();
    if (pkt.msaa_changed) {
      has_pending_pipeline_prune_ = true;
      pending_pipeline_prune_after_frame_ = (frame_id > 1u) ? (frame_id - 1u) : 0u;
      pending_pipeline_prune_msaa_ = pkt.graphics.msaa;
    }
    if (pkt.aniso_changed) {
      has_pending_sampler_prune_ = true;
      pending_sampler_prune_after_frame_ = (frame_id > 1u) ? (frame_id - 1u) : 0u;
    }
    const uint64_t done_gpu = gpu_state_->completed_frame.load(std::memory_order_acquire);
    if (has_pending_pipeline_prune_ && done_gpu >= pending_pipeline_prune_after_frame_) {
      pipelines_.PruneUnusedMsaaPipelines(pending_pipeline_prune_msaa_);
      has_pending_pipeline_prune_ = false;
    }
    if (has_pending_sampler_prune_ && done_gpu >= pending_sampler_prune_after_frame_) {
      textures_.ClearSamplers();
      has_pending_sampler_prune_ = false;
    }
    if (pkt.graphics.upscaler != pgr4::gfx::GraphicsSettings::Upscaler::kMetalFXSpatial) {
      metalfx_scaler_ = nil;
      metalfx_out_ = nil;
    }

    // 1. Apply queued Invalidates and texture evictions at the exact call-order point (start of
    //    frame, after previous frame finished encoding and before this frame's passes/resolves).
    for (const InvalidateRange& inv : pkt.invalidations) {
      resolver_.Invalidate(inv.address, inv.size);
      const uint64_t front = uint64_t(deferred_front_.op.dest.texture_key.base_page) << 12;
      if (front >= inv.address && front < uint64_t(inv.address) + inv.size) deferred_front_ = {};
    }
    textures_.ApplyEvictions(pkt.evicted_textures);

    // 2. Match every draw's PipelineStateDesc & DepthStencilStateDesc to its finalized pass's
    //    exact attachment formats and host sample count from pkt.surfaces, update texture_scale,
    //    then warm PSOs on workers (encode thread per metal_pipelines.h THREADS contract).
    frame_psos_.assign(pkt.draws.size(), nil);
    bool have_last_req_pso = false;
    PipelineStateDesc last_req_desc{};
    id<MTLRenderPipelineState> last_req_pso = nil;
    for (const RenderPassPlan& pass : pkt.plan.passes) {
      MetalPixelFormat cfmts[4]{};
      MetalPixelFormat dfmt = MetalPixelFormat::kInvalid;
      GetPassAttachmentFormatsFromSnapshot(pkt.surfaces, pass, cfmts, dfmt);
      for (const PassCommand& cmd : pass.commands) {
        if (cmd.kind != PassCommand::Kind::kDraw || cmd.draw_index >= pkt.draws.size()) {
          continue;
        }
        RecordedDraw& rec = pkt.draws[cmd.draw_index];
        if (!rec.valid || !rec.vs_tr) continue;
        MatchPipelineToPass(rec.decoded.pipeline, rec.decoded.depth_stencil, cfmts, dfmt,
                            pass.host_samples);
        if (rec.decoded.sys_constants.texture_scale[0] != pass.scale_x ||
            rec.decoded.sys_constants.texture_scale[1] != pass.scale_y) {
          rec.decoded.sys_constants.texture_scale[0] = pass.scale_x;
          rec.decoded.sys_constants.texture_scale[1] = pass.scale_y;
          rec.sys_hash = HashBytes64(&rec.decoded.sys_constants, sizeof(rec.decoded.sys_constants));
        }
        if (opt_encode_ && have_last_req_pso && rec.decoded.pipeline == last_req_desc) {
          frame_psos_[cmd.draw_index] = last_req_pso;
        } else {
          id<MTLRenderPipelineState> pso =
              pipelines_.RequestPipeline(rec.decoded.pipeline, *rec.vs_tr, rec.ps_tr);
          frame_psos_[cmd.draw_index] = pso;
          if (opt_encode_) {
            last_req_desc = rec.decoded.pipeline;
            last_req_pso = pso;
            have_last_req_pso = true;
          }
        }
      }
    }

    // 3. Throttle to kMaxFramesInFlight on the encode thread (never stalling the game thread).
    const auto gpu_t0 = std::chrono::steady_clock::now();
    dispatch_semaphore_wait(in_flight_sem_, DISPATCH_TIME_FOREVER);
    const double gpu_wait_ms = MsSince(gpu_t0);
    double drawable_wait_ms = 0;

    @autoreleasepool {
      id<MTLCommandBuffer> cb = [queue_ commandBuffer];

      // 4. Upload all pre-untiled guest textures for this frame in ONE batched blit encoder.
      if (!pkt.texture_uploads.empty()) {
        textures_.ApplyPreparedUploads(pkt.texture_uploads, pkt.staging_slabs, cb, frame_id);
      }

      textures_.UpdateHd(cb, frame_id, pkt.graphics.hd_textures);

      // 5. Execute all render passes and resolves in guest order.
      // Check if the final standalone 1x color resolve into the front buffer can be folded
      // directly into EncodePresentPass (saves a full 1080p compute pass + 25 MB R/W).
      bool fold_last_present = false;
      float present_exp_scale = 1.0f;
      uint32_t present_flags = 0u;
      id<MTLTexture> folded_front_tex = nil;
      if (opt_present_fold_ &&
          pkt.graphics.upscaler != pgr4::gfx::GraphicsSettings::Upscaler::kMetalFXSpatial &&
          !pkt.plan.ops.empty() && pkt.plan.ops.back().kind == FrameOp::Kind::kResolve) {
        const ResolveOp& last_rop = pkt.plan.resolves[pkt.plan.ops.back().index];
        TextureKey fkey{};
        if (!last_rop.source_is_depth && last_rop.kind != ResolveKind::kTileStoreAction &&
            last_rop.kind != ResolveKind::kDirectRender && last_rop.host_source_samples == 1u &&
            last_rop.dest.dst_level == 0u && last_rop.dest.dst_slice == 0u &&
            last_rop.dest.dst_x == 0u && last_rop.dest.dst_y == 0u &&
            last_rop.dest.host_dst_x == 0u && last_rop.dest.host_dst_y == 0u &&
            last_rop.src_rect.x == 0 && last_rop.src_rect.y == 0 &&
            last_rop.host_src_rect.x == 0 && last_rop.host_src_rect.y == 0 &&
            last_rop.source_surface < pkt.surfaces.size() &&
            TextureKeyFromFetch(pkt.swap.front_fetch, &fkey) &&
            fkey.dimension == xenos::DataDimension::k2DOrStacked && fkey.array_size() <= 1u &&
            fkey.base_page == last_rop.dest.texture_key.base_page &&
            fkey.width == last_rop.dest.width && fkey.height == last_rop.dest.height) {
          const SurfaceDesc& sdesc = pkt.surfaces[last_rop.source_surface];
          const uint32_t sw_host = sdesc.host_width ? sdesc.host_width : sdesc.width;
          const uint32_t sh_host = sdesc.host_height ? sdesc.host_height : sdesc.height;
          const MetalHostFormat* fhost = GetMetalHostFormat(fkey.format);
          if (fhost && uint32_t(last_rop.host_src_rect.width) == sw_host &&
              uint32_t(last_rop.host_src_rect.height) == sh_host) {
            xenos::TextureFetch ftf{};
            std::memcpy(&ftf, pkt.swap.front_fetch, sizeof(ftf));
            const Swizzle4 sw = ComposeSwizzle(ftf.swizzle, fhost->host_swizzle);
            const bool is_rgb = (sw.r == SwizzleChannel::kRed && sw.g == SwizzleChannel::kGreen &&
                                 sw.b == SwizzleChannel::kBlue);
            const bool is_bgr = (sw.r == SwizzleChannel::kBlue && sw.g == SwizzleChannel::kGreen &&
                                 sw.b == SwizzleChannel::kRed);
            if (is_rgb || is_bgr) {
              fold_last_present = true;
              const bool eff_swap = is_bgr ? !last_rop.swap_rb : last_rop.swap_rb;
              const bool is_unorm =
                  last_rop.dest.metal_format == MetalPixelFormat::kRGBA8Unorm ||
                  last_rop.dest.metal_format == MetalPixelFormat::kBGRA8Unorm ||
                  last_rop.dest.metal_format == MetalPixelFormat::kRGB10A2Unorm ||
                  last_rop.dest.metal_format == MetalPixelFormat::kRGBA16Unorm;
              present_exp_scale = std::exp2(float(last_rop.exp_bias));
              present_flags = (eff_swap ? 1u : 0u) | (is_unorm ? 2u : 0u);
            }
          }
        }
      }

      const size_t op_limit =
          fold_last_present ? (pkt.plan.ops.size() - 1u) : pkt.plan.ops.size();
      for (size_t oi = 0; oi < op_limit; ++oi) {
        const FrameOp& op = pkt.plan.ops[oi];
        if (op.kind == FrameOp::Kind::kRenderPass) {
          EncodeRenderPass(cb, pkt, pkt.plan.passes[op.index], encode_skipped);
        } else {
          const ResolveOp& rop = pkt.plan.resolves[op.index];
          id<MTLTexture> src_tex = EnsureSurfaceTexture(pkt.surfaces, rop.source_surface, cb);
          if (src_tex) {
            resolver_.ExecuteResolve(cb, rop, src_tex);
          }
        }
      }

      bool reuse_front = false;
      if (fold_last_present) {
        const ResolveOp& last_rop = pkt.plan.resolves[pkt.plan.ops.back().index];
        folded_front_tex = EnsureSurfaceTexture(pkt.surfaces, last_rop.source_surface, cb);
        if (!folded_front_tex) {
          fold_last_present = false;
          present_exp_scale = 1.0f;
          present_flags = 0u;
        } else {
          deferred_front_ = {folded_front_tex, last_rop, present_exp_scale, present_flags};
        }
      } else if (deferred_front_.texture && pkt.plan.ops.empty() &&
                 ((pkt.swap.front_fetch[1] >> 12) & 0x1FFFFu) ==
                     deferred_front_.op.dest.texture_key.base_page) {
        // Nothing drawn since: the same image again.
        reuse_front = true;
        folded_front_tex = deferred_front_.texture;
        present_exp_scale = deferred_front_.exp_scale;
        present_flags = deferred_front_.flags;
      }

      // 6. Present the guest front buffer (skipping cleanly when window is covered/minimized).
      id<MTLTexture> front_tex =
          fold_last_present || reuse_front
              ? folded_front_tex
              : textures_.GetTexture(pkt.swap.front_fetch, pgr4::gfx::TextureKind::k2D, frame_id);
      if (last_front_tex_ && front_tex == textures_.FallbackTexture(pgr4::gfx::TextureKind::k2D)) {
        // No source for this image: the last one again instead of black.
        front_tex = last_front_tex_;
        present_exp_scale = last_front_exp_scale_;
        present_flags = last_front_present_flags_;
      }
      last_front_tex_ = front_tex;
      last_front_exp_scale_ = present_exp_scale;
      last_front_present_flags_ = present_flags;
      last_swap_w_ = std::max(pkt.swap.width, 1u);
      last_swap_h_ = std::max(pkt.swap.height, 1u);
      overlay_.ApplyTextures(device_, pkt.overlays);
      const pgr4::gfx::OverlayFrame* overlay = pkt.overlays.empty() ? nullptr : pkt.overlays.back().get();

      if (metal_layer_ != nil) {
        const auto drawable_t0 = std::chrono::steady_clock::now();
        id<CAMetalDrawable> drawable = AcquireDrawableForPresent();
        drawable_wait_ms = MsSince(drawable_t0);
        if (pacer_ && !(drawable && drawable.texture)) pacer_->NotShown(frame_id);
        if (drawable && drawable.texture) {
          if (screen_log_.Due()) LogScreen(drawable.texture, front_tex);
          if (pacer_) {
            std::shared_ptr<FramePacer> pacer = pacer_;
            [drawable addPresentedHandler:^(id<MTLDrawable> d) {
              pacer->Shown(frame_id, d.presentedTime);
            }];
          }
          EncodePresentPass(cb, front_tex, drawable.texture, last_swap_w_, last_swap_h_,
                            pkt.graphics, overlay, present_exp_scale, present_flags);
          // Only the chosen rate holds a frame longer. GPU time cannot decide it: at 30 the GPU
          // lowers its clock and takes twice as long for the same frame, so the rate never came back.
          const Pace pace = ChoosePace(pkt.swap.interval, pkt.swap.seconds, display_rate.load());
          if (pace.hold > 0) {
            [cb presentDrawable:drawable afterMinimumDuration:pace.hold];
          } else {
            [cb presentDrawable:drawable];
          }
        }
      } else {
        const uint32_t out_w =
            front_tex ? std::max<uint32_t>(uint32_t(front_tex.width), 1u) : last_swap_w_;
        const uint32_t out_h =
            front_tex ? std::max<uint32_t>(uint32_t(front_tex.height), 1u) : last_swap_h_;
        EnsureOffscreenTarget(out_w, out_h);
        if (offscreen_rgba_) {
          EncodePresentPass(cb, front_tex, offscreen_rgba_, last_swap_w_, last_swap_h_,
                            pkt.graphics, overlay, present_exp_scale, present_flags);
        }
      }

      // 7. Completion callback tracks GPU frame time and advances completed_frame.
      dispatch_semaphore_t sem = in_flight_sem_;
      std::shared_ptr<GpuTimingState> gs = gpu_state_;
      [cb addCompletedHandler:^(id<MTLCommandBuffer> done_cb) {
        if (done_cb.GPUEndTime > done_cb.GPUStartTime) {
          double ns = (done_cb.GPUEndTime - done_cb.GPUStartTime) * 1e9;
          uint64_t us = static_cast<uint64_t>(ns * 1e-3);
          gs->last_gpu_ns.store(static_cast<uint64_t>(ns), std::memory_order_relaxed);
        }
        gs->completed_frame.store(frame_id, std::memory_order_release);
        dispatch_semaphore_signal(sem);
      }];

      submitted_frame_.store(frame_id, std::memory_order_release);
      [cb commit];
      last_cb_ = cb;
    }

    // Release strong buffer and per-frame cache refs now that the command buffer retains them.
    pkt.vertex_buf = nil;
    pkt.index_buf = nil;
    pkt.const_buf = nil;
    pkt.staging_slabs.clear();
    frame_psos_.clear();
    pass_tex_bindings_.clear();
    for (auto& e : pass_tex_cache_) {
      e.tex = nil;
      e.samp = nil;
    }

    g_screen.frame_draws.store(uint32_t(pkt.draws.size()), std::memory_order_relaxed);
    // 8. Publish frame stats safely under stats_mutex_.
    {
      std::lock_guard<std::mutex> lk(stats_mutex_);
      last_stats_.gpu_ms =
          static_cast<double>(gpu_state_->last_gpu_ns.load(std::memory_order_relaxed)) * 1e-6;
      last_stats_.draws = static_cast<uint32_t>(pkt.draws.size());
      last_stats_.passes = pkt.plan.stats.render_passes;
      last_stats_.pipelines_built = pipelines_.PipelinesBuilt();
      last_stats_.textures_loaded = textures_.TexturesLoaded();
      last_stats_.shaders_translated = pkt.shaders_translated;
      last_stats_.translate_ms = pkt.translate_ms;
      last_stats_.skipped_draws = pkt.game_skipped_draws + encode_skipped;
      last_stats_.gpu_wait_ms += gpu_wait_ms;
      last_stats_.drawable_wait_ms += drawable_wait_ms;
      last_stats_.encode_ms += MsSince(enc_t0) - gpu_wait_ms - drawable_wait_ms;
    }

    if (profile_log_) {
      const double enc_ms =
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - enc_t0)
              .count();
      std::fprintf(stderr, "pgr4-metal: frame %llu encode=%.2f ms (%zu draws, %u passes)\n",
                   static_cast<unsigned long long>(frame_id), enc_ms, pkt.draws.size(),
                   pkt.plan.stats.render_passes);
    }
  }

  id<MTLTexture> EnsureSurfaceTexture(const std::vector<SurfaceDesc>& surface_descs, SurfaceId sid,
                                      id<MTLCommandBuffer> cb) {
    if (sid >= surface_descs.size()) return nil;
    const SurfaceDesc* desc = &surface_descs[sid];
    if (desc->key.format == MetalPixelFormat::kInvalid) return nil;
    if (sid >= surfaces_.size()) surfaces_.resize(sid + 1);
    SurfaceGpu& gpu = surfaces_[sid];
    const uint32_t w = std::max(desc->host_width ? desc->host_width : desc->width, 1u);
    const uint32_t h = std::max(desc->host_height ? desc->host_height : desc->height, 1u);
    const uint32_t samples = std::max(desc->host_samples ? desc->host_samples : desc->key.samples, 1u);
    // Upgrade from memoryless to Private if surface is no longer memoryless-eligible.
    const bool want_memoryless = desc->memoryless_eligible && (!gpu.texture || gpu.memoryless);

    if (gpu.texture && gpu.width == w && gpu.height == h && gpu.samples == samples &&
        gpu.format == desc->key.format && (!gpu.memoryless || want_memoryless)) {
      return gpu.texture;
    }

    MTLTextureDescriptor* td = [[MTLTextureDescriptor alloc] init];
    td.textureType = (samples > 1u) ? MTLTextureType2DMultisample : MTLTextureType2D;
    td.pixelFormat = ToMTLPixelFormat(desc->key.format);
    td.width = w;
    td.height = h;
    td.sampleCount = samples;
    td.mipmapLevelCount = 1;
    if (want_memoryless) {
      td.storageMode = MTLStorageModeMemoryless;
      td.usage = MTLTextureUsageRenderTarget;
    } else {
      td.storageMode = MTLStorageModePrivate;
      td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    }
    id<MTLTexture> next_tex = [device_ newTextureWithDescriptor:td];
    if (!next_tex) return nil;

    // Review Point 7: preserve existing surface contents when growing a non-memoryless surface.
    if (gpu.texture && !gpu.memoryless && !want_memoryless && gpu.samples == samples &&
        gpu.format == desc->key.format && cb != nil) {
      const uint32_t copy_w = std::min(gpu.width, w);
      const uint32_t copy_h = std::min(gpu.height, h);
      if (copy_w > 0 && copy_h > 0) {
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromTexture:gpu.texture
                  sourceSlice:0
                  sourceLevel:0
                 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(copy_w, copy_h, 1)
                    toTexture:next_tex
             destinationSlice:0
             destinationLevel:0
            destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
      }
    }

    gpu.texture = next_tex;
    gpu.width = w;
    gpu.height = h;
    gpu.samples = samples;
    gpu.format = desc->key.format;
    gpu.memoryless = want_memoryless;
    return gpu.texture;
  }

  void RunDeferredFront(const FramePlan& plan) {
    if (!deferred_front_.texture || plan.ops.empty()) return;
    bool resolved_again = false;
    for (const FrameOp& op : plan.ops) {
      resolved_again |= op.kind == FrameOp::Kind::kResolve &&
                        plan.resolves[op.index].dest.texture_key.base_page ==
                            deferred_front_.op.dest.texture_key.base_page;
    }
    if (plan.samples_last_front || !resolved_again) {
      id<MTLCommandBuffer> cb = [queue_ commandBuffer];
      resolver_.ExecuteResolve(cb, deferred_front_.op, deferred_front_.texture);
      [cb commit];
      ++deferred_front_runs_;
      if (profile_log_ && deferred_front_runs_ % 60 == 1)
        std::fprintf(stderr, "pgr4-metal: front buffer copies caught up: %u\n", deferred_front_runs_);
    }
    deferred_front_ = {};
  }

  void EnsureOffscreenTarget(uint32_t w, uint32_t h) {
    if (offscreen_rgba_ && offscreen_rgba_.width == w && offscreen_rgba_.height == h) return;
    MTLTextureDescriptor* td = [[MTLTextureDescriptor alloc] init];
    td.textureType = MTLTextureType2D;
    td.pixelFormat = MTLPixelFormatRGBA8Unorm;
    td.width = w;
    td.height = h;
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    offscreen_rgba_ = [device_ newTextureWithDescriptor:td];
  }

  void EncodeRenderPass(id<MTLCommandBuffer> cb, const FramePacket& pkt, const RenderPassPlan& pass,
                        uint32_t& encode_skipped) {
    const uint64_t frame_id = pkt.frame_id;
    const auto& draws = pkt.draws;

    // 1. Resolve texture views & samplers for every draw in this pass (all guest textures were
    //    already uploaded at frame start by ApplyPreparedUploads; resolved images come from
    //    resolver_). A 256-slot per-pass cache avoids redundant hash lookups for textures reused
    //    across non-consecutive draws within the same pass (immutable until after endEncoding).
    pass_tex_bindings_.clear();
    pass_cmd_ranges_.resize(pass.commands.size());
    if (++pass_tex_cache_gen_ == 0u) {
      for (auto& e : pass_tex_cache_) {
        e.gen = 0;
        e.tex = nil;
        e.samp = nil;
      }
      pass_tex_cache_gen_ = 1u;
    }
    const uint32_t tex_cache_gen = pass_tex_cache_gen_;
    auto lookup_tex_samp = [&](const uint32_t* f, const pgr4::gfx::TextureBinding& tb,
                               bool allow_hd, ResolvedTexBinding& rb) {
      if (opt_encode_) {
        const uint8_t kind_u8 = static_cast<uint8_t>(tb.kind);
        const uint8_t hd_u8 = allow_hd ? 1u : 0u;
        uint64_t h = HashBytes64(f, 24u);
        h ^= (uint64_t(kind_u8) * 0x9E3779B97F4A7C15ull) ^ (uint64_t(hd_u8) << 8) ^
             (uint64_t(tb.mag_filter) << 1) ^ (uint64_t(tb.min_filter) << 3) ^
             (uint64_t(tb.mip_filter) << 5) ^ (uint64_t(tb.aniso_filter) << 7);
        PassTexCacheEntry& e = pass_tex_cache_[(h ^ (h >> 8)) & 255u];
        if (e.gen == tex_cache_gen && e.kind == kind_u8 && e.allow_hd == hd_u8 &&
            e.mag == tb.mag_filter && e.min == tb.min_filter && e.mip == tb.mip_filter &&
            e.aniso == tb.aniso_filter && std::memcmp(e.fetch, f, 24u) == 0) {
          rb.tex = e.tex;
          rb.samp = e.samp;
          return;
        }
        uint32_t hd_levels = 0;
        rb.tex = textures_.GetTexture(f, tb.kind, frame_id, allow_hd ? &hd_levels : nullptr);
        rb.samp = textures_.GetSampler(f, tb.mag_filter, tb.min_filter, tb.mip_filter,
                                       tb.aniso_filter, pkt.graphics.anisotropy, hd_levels);
        e.gen = tex_cache_gen;
        std::memcpy(e.fetch, f, 24u);
        e.kind = kind_u8;
        e.allow_hd = hd_u8;
        e.mag = tb.mag_filter;
        e.min = tb.min_filter;
        e.mip = tb.mip_filter;
        e.aniso = tb.aniso_filter;
        e.tex = rb.tex;
        e.samp = rb.samp;
      } else {
        uint32_t hd_levels = 0;
        rb.tex = textures_.GetTexture(f, tb.kind, frame_id, allow_hd ? &hd_levels : nullptr);
        rb.samp = textures_.GetSampler(f, tb.mag_filter, tb.min_filter, tb.mip_filter,
                                       tb.aniso_filter, pkt.graphics.anisotropy, hd_levels);
      }
    };

    uint64_t last_tb_fetch = 0;
    const TranslatedShader* last_tb_vs = nullptr;
    const TranslatedShader* last_tb_ps = nullptr;
    CmdTexRange last_tb_range{};
    bool have_last_tb = false;

    for (size_t ci = 0; ci < pass.commands.size(); ++ci) {
      const PassCommand& cmd = pass.commands[ci];
      CmdTexRange& range = pass_cmd_ranges_[ci];
      range.start = static_cast<uint32_t>(pass_tex_bindings_.size());
      range.count = 0;
      if (cmd.kind != PassCommand::Kind::kDraw || cmd.draw_index >= draws.size()) {
        continue;
      }
      const RecordedDraw& rec = draws[cmd.draw_index];
      if (!rec.valid || rec.tex_slot_mask == 0u) continue;
      if (opt_encode_ && have_last_tb && rec.fetch_hash == last_tb_fetch &&
          rec.vs_tr == last_tb_vs && rec.ps_tr == last_tb_ps) {
        range = last_tb_range;
        continue;
      }
      if (rec.vs_tr) {
        for (const auto& tb : rec.vs_tr->result.textures) {
          if (tb.fetch_slot >= 32 || tb.metal_index >= 32) continue;
          const uint32_t* f = rec.fetch + tb.fetch_slot * 6u;
          ResolvedTexBinding rb{};
          rb.is_pixel = false;
          rb.metal_index = tb.metal_index;
          const bool allow_hd = (rec.vs_tr->fixed_size_textures >> tb.metal_index & 1u) == 0u;
          lookup_tex_samp(f, tb, allow_hd, rb);
          pass_tex_bindings_.push_back(rb);
          ++range.count;
        }
      }
      if (rec.ps_tr) {
        for (const auto& tb : rec.ps_tr->result.textures) {
          if (tb.fetch_slot >= 32 || tb.metal_index >= 32) continue;
          const uint32_t* f = rec.fetch + tb.fetch_slot * 6u;
          ResolvedTexBinding rb{};
          rb.is_pixel = true;
          rb.metal_index = tb.metal_index;
          const bool allow_hd = (rec.ps_tr->fixed_size_textures >> tb.metal_index & 1u) == 0u;
          lookup_tex_samp(f, tb, allow_hd, rb);
          pass_tex_bindings_.push_back(rb);
          ++range.count;
        }
      }
      last_tb_fetch = rec.fetch_hash;
      last_tb_vs = rec.vs_tr;
      last_tb_ps = rec.ps_tr;
      last_tb_range = range;
      have_last_tb = true;
    }

    // 2. Build MTLRenderPassDescriptor with attachments, clears, and tile-folded MSAA resolves.
    MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    MTLPixelFormat color_fmts[4] = {MTLPixelFormatInvalid, MTLPixelFormatInvalid,
                                    MTLPixelFormatInvalid, MTLPixelFormatInvalid};
    MTLPixelFormat depth_fmt = MTLPixelFormatInvalid;
    MTLPixelFormat stencil_fmt = MTLPixelFormatInvalid;
    id<MTLTexture> tile_resolve_color[4] = {nil, nil, nil, nil};
    id<MTLTexture> direct_resolve_color[4] = {nil, nil, nil, nil};
    id<MTLTexture> tile_resolve_depth = nil;

    for (uint32_t i = 0; i < 4u; ++i) {
      const ColorAttachmentPlan& ca = pass.color[i];
      if (ca.surface == kInvalidSurface) continue;
      id<MTLTexture> tex = nil;
      if (ca.has_direct_resolve) {
        direct_resolve_color[i] =
            ca.direct_resolve_needs_fresh_tex
                ? resolver_.GetFreshDestTexture(ca.direct_resolve_dest, false)
                : resolver_.GetOrCreateDestTexture(ca.direct_resolve_dest, false, false);
        tex = direct_resolve_color[i];
      }
      if (!tex) {
        tex = EnsureSurfaceTexture(pkt.surfaces, ca.surface, cb);
      }
      if (!tex) continue;
      color_fmts[i] = tex.pixelFormat;
      MTLRenderPassColorAttachmentDescriptor* cad = rpd.colorAttachments[i];
      cad.texture = tex;
      cad.loadAction = ToMTLLoadAction(ca.load_action);
      cad.storeAction =
          direct_resolve_color[i] ? MTLStoreActionStore : ToMTLStoreAction(ca.store_action);
      cad.clearColor = MTLClearColorMake(ca.clear_color[0], ca.clear_color[1], ca.clear_color[2],
                                         ca.clear_color[3]);
      if (ca.has_tile_resolve) {
        tile_resolve_color[i] =
            resolver_.GetOrCreateDestTexture(ca.tile_resolve_dest, false, false);
        cad.resolveTexture = tile_resolve_color[i];
        cad.resolveSlice = ca.tile_resolve_dest.dst_slice;
        cad.resolveLevel = ca.tile_resolve_dest.dst_level;
      }
    }

    if (pass.depth.surface != kInvalidSurface) {
      id<MTLTexture> dtex = EnsureSurfaceTexture(pkt.surfaces, pass.depth.surface, cb);
      if (dtex) {
        depth_fmt = dtex.pixelFormat;
        rpd.depthAttachment.texture = dtex;
        rpd.depthAttachment.loadAction = ToMTLLoadAction(pass.depth.depth_load_action);
        rpd.depthAttachment.storeAction = ToMTLStoreAction(pass.depth.depth_store_action);
        rpd.depthAttachment.clearDepth = pass.depth.clear_depth;
        if (pass.depth.has_tile_resolve) {
          tile_resolve_depth =
              resolver_.GetOrCreateDestTexture(pass.depth.tile_resolve_dest, true, false);
          rpd.depthAttachment.resolveTexture = tile_resolve_depth;
          rpd.depthAttachment.resolveSlice = pass.depth.tile_resolve_dest.dst_slice;
          rpd.depthAttachment.resolveLevel = pass.depth.tile_resolve_dest.dst_level;
          rpd.depthAttachment.depthResolveFilter = MTLMultisampleDepthResolveFilterSample0;
        }
        if (dtex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8) {
          stencil_fmt = dtex.pixelFormat;
          rpd.stencilAttachment.texture = dtex;
          rpd.stencilAttachment.loadAction = ToMTLLoadAction(pass.depth.stencil_load_action);
          rpd.stencilAttachment.storeAction = ToMTLStoreAction(pass.depth.stencil_store_action);
          rpd.stencilAttachment.clearStencil = pass.depth.clear_stencil;
        }
      }
    }

    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) return;

    // Bind this frame packet's backing buffers once per pass:
    //   - kBufferMemory (slot 4): pkt.vertex_buf
    //   - kBufferFloat  (slot 1): pkt.const_buf (subsequent draws use cheaper set*BufferOffset:)
    [enc setVertexBuffer:pkt.vertex_buf offset:0 atIndex:pgr4::gfx::kBufferMemory];
    [enc setFragmentBuffer:pkt.vertex_buf offset:0 atIndex:pgr4::gfx::kBufferMemory];
    [enc setVertexBuffer:pkt.const_buf offset:0 atIndex:pgr4::gfx::kBufferFloat];
    [enc setFragmentBuffer:pkt.const_buf offset:0 atIndex:pgr4::gfx::kBufferFloat];

    // Redundant-state filter caches for this render command encoder.
    id<MTLRenderPipelineState> bound_pso = nil;
    id<MTLDepthStencilState> bound_dss = nil;
    bool have_dss_desc = false;
    DepthStencilStateDesc last_dss_desc{};
    bool have_dyn = false;
    DynamicDrawState last_dyn{};
    uint64_t last_vs_float = 0;
    uint64_t last_ps_float = 0;
    uint64_t last_sys_hash = 0;
    uint64_t last_bl_hash = 0;
    uint64_t last_vs_fetch_hash = 0;
    uint64_t last_ps_fetch_hash = 0;
    bool have_sys = false, have_bl = false, have_vs_fetch = false, have_ps_fetch = false;
    enum class PsFetchMode : uint8_t { kUnset, kZeroBuf, kInlineBytes };
    PsFetchMode ps_fetch_mode = PsFetchMode::kUnset;
    std::array<id<MTLTexture>, 32> bound_vs_tex{};
    std::array<id<MTLSamplerState>, 32> bound_vs_samp{};
    std::array<id<MTLTexture>, 32> bound_ps_tex{};
    std::array<id<MTLSamplerState>, 32> bound_ps_samp{};

    const uint32_t guest_w = std::max(pass.width, 1u);
    const uint32_t guest_h = std::max(pass.height, 1u);
    const uint32_t pass_w = std::max(pass.host_width ? pass.host_width : pass.width, 1u);
    const uint32_t pass_h = std::max(pass.host_height ? pass.host_height : pass.height, 1u);

    for (size_t ci = 0; ci < pass.commands.size(); ++ci) {
      const PassCommand& cmd = pass.commands[ci];
      if (cmd.kind == PassCommand::Kind::kPartialClear) {
        EncodePartialClear(enc, pass, cmd.partial_clear, color_fmts, depth_fmt, stencil_fmt,
                           guest_w, guest_h, pass_w, pass_h);
        bound_pso = nil;
        bound_dss = nil;
        have_dss_desc = false;
        have_dyn = false;
        have_sys = false;
        continue;
      }

      if (cmd.draw_index >= draws.size()) continue;
      const RecordedDraw& rec = draws[cmd.draw_index];
      if (!rec.valid) continue;

      const DynamicDrawState& dyn = rec.decoded.dynamic;
      uint32_t sc_x = dyn.scissor.x;
      uint32_t sc_y = dyn.scissor.y;
      uint32_t sc_w = dyn.scissor.width;
      uint32_t sc_h = dyn.scissor.height;
      if (pass.scaled) {
        const int32_t x0 =
            std::clamp(ScaleEdge(int32_t(dyn.scissor.x), pass_w, guest_w), 0, int32_t(pass_w));
        const int32_t y0 =
            std::clamp(ScaleEdge(int32_t(dyn.scissor.y), pass_h, guest_h), 0, int32_t(pass_h));
        const int32_t x1 = std::clamp(
            ScaleEdge(int32_t(dyn.scissor.x + dyn.scissor.width), pass_w, guest_w), x0,
            int32_t(pass_w));
        const int32_t y1 = std::clamp(
            ScaleEdge(int32_t(dyn.scissor.y + dyn.scissor.height), pass_h, guest_h), y0,
            int32_t(pass_h));
        sc_x = uint32_t(x0);
        sc_y = uint32_t(y0);
        sc_w = uint32_t(x1 - x0);
        sc_h = uint32_t(y1 - y0);
      }
      if (sc_x >= pass_w || sc_y >= pass_h || sc_w == 0 || sc_h == 0) {
        continue;
      }

      // Never skip a draw because its pipeline is still compiling: wait on the encode thread.
      // Reuse the handle already resolved during EncodeFrame step 2 when available.
      id<MTLRenderPipelineState> pso =
          (opt_encode_ && cmd.draw_index < frame_psos_.size()) ? frame_psos_[cmd.draw_index] : nil;
      if (!pso && rec.vs_tr) {
        pso = pipelines_.GetOrWaitPipeline(rec.decoded.pipeline, *rec.vs_tr, rec.ps_tr);
      }
      if (!pso) {
        LogEncodeSkipOnce("pipeline compilation failed", encode_skipped);
        continue;
      }
      if (pso != bound_pso) {
        [enc setRenderPipelineState:pso];
        bound_pso = pso;
      }

      if (!opt_encode_ || !have_dss_desc || !(rec.decoded.depth_stencil == last_dss_desc)) {
        id<MTLDepthStencilState> dss = pipelines_.GetDepthStencilState(rec.decoded.depth_stencil);
        if (dss != bound_dss) {
          [enc setDepthStencilState:dss];
          bound_dss = dss;
        }
        last_dss_desc = rec.decoded.depth_stencil;
        have_dss_desc = true;
      }

      if (!have_dyn || std::memcmp(&dyn.viewport, &last_dyn.viewport, sizeof(dyn.viewport)) != 0) {
        MTLViewport vp{};
        vp.originX = double(dyn.viewport.x) * double(pass.scale_x);
        vp.originY = double(dyn.viewport.y) * double(pass.scale_y);
        vp.width = std::max(double(dyn.viewport.width) * double(pass.scale_x), 1.0);
        vp.height = std::max(double(dyn.viewport.height) * double(pass.scale_y), 1.0);
        vp.znear = dyn.viewport.z_min;
        vp.zfar = dyn.viewport.z_max;
        [enc setViewport:vp];
      }
      if (!have_dyn || std::memcmp(&dyn.scissor, &last_dyn.scissor, sizeof(dyn.scissor)) != 0) {
        MTLScissorRect sc{};
        sc.x = sc_x;
        sc.y = sc_y;
        sc.width = std::min<NSUInteger>(sc_w, pass_w - sc_x);
        sc.height = std::min<NSUInteger>(sc_h, pass_h - sc_y);
        [enc setScissorRect:sc];
      }
      if (!have_dyn || dyn.cull_mode != last_dyn.cull_mode) {
        [enc setCullMode:ToMTLCullMode(dyn.cull_mode)];
      }
      if (!have_dyn || dyn.front_winding != last_dyn.front_winding) {
        [enc setFrontFacingWinding:ToMTLWinding(dyn.front_winding)];
      }
      if (!have_dyn || dyn.fill_mode != last_dyn.fill_mode) {
        [enc setTriangleFillMode:ToMTLFillMode(dyn.fill_mode)];
      }
      if (!have_dyn || dyn.depth_clip != last_dyn.depth_clip) {
        [enc setDepthClipMode:dyn.depth_clip ? MTLDepthClipModeClip : MTLDepthClipModeClamp];
      }
      if (!have_dyn || dyn.depth_bias != last_dyn.depth_bias ||
          dyn.slope_scale_depth_bias != last_dyn.slope_scale_depth_bias) {
        [enc setDepthBias:dyn.depth_bias slopeScale:dyn.slope_scale_depth_bias clamp:0.0f];
      }
      if (!have_dyn || std::memcmp(dyn.blend_color, last_dyn.blend_color, 16) != 0) {
        [enc setBlendColorRed:dyn.blend_color[0]
                        green:dyn.blend_color[1]
                         blue:dyn.blend_color[2]
                        alpha:dyn.blend_color[3]];
      }
      if (!have_dyn || dyn.stencil_ref_front != last_dyn.stencil_ref_front ||
          dyn.stencil_ref_back != last_dyn.stencil_ref_back) {
        [enc setStencilFrontReferenceValue:dyn.stencil_ref_front
                        backReferenceValue:dyn.stencil_ref_back];
      }
      last_dyn = dyn;
      have_dyn = true;

      if (!have_sys || rec.sys_hash != last_sys_hash) {
        [enc setVertexBytes:&rec.decoded.sys_constants
                     length:sizeof(rec.decoded.sys_constants)
                    atIndex:pgr4::gfx::kBufferSystem];
        [enc setFragmentBytes:&rec.decoded.sys_constants
                       length:sizeof(rec.decoded.sys_constants)
                      atIndex:pgr4::gfx::kBufferSystem];
        last_sys_hash = rec.sys_hash;
        have_sys = true;
      }
      if (rec.vs_float_offset != last_vs_float) {
        [enc setVertexBufferOffset:rec.vs_float_offset atIndex:pgr4::gfx::kBufferFloat];
        last_vs_float = rec.vs_float_offset;
      }
      if (rec.ps_float_offset != last_ps_float) {
        [enc setFragmentBufferOffset:rec.ps_float_offset atIndex:pgr4::gfx::kBufferFloat];
        last_ps_float = rec.ps_float_offset;
      }
      if (!have_bl || rec.bool_loop_hash != last_bl_hash) {
        [enc setVertexBytes:rec.bool_loop
                     length:sizeof(rec.bool_loop)
                    atIndex:pgr4::gfx::kBufferBoolLoop];
        [enc setFragmentBytes:rec.bool_loop
                       length:sizeof(rec.bool_loop)
                      atIndex:pgr4::gfx::kBufferBoolLoop];
        last_bl_hash = rec.bool_loop_hash;
        have_bl = true;
      }
      if (opt_encode_) {
        // VS only reads ft[2*slot..2*slot+1] for its vertex_fetch_slots and masked exp/bias bits
        // of its texture slots. Hashing only those fields prevents PS texture changes from forcing
        // redundant 768-byte setVertexBytes copies.
        bool vs_needs_fetch = false;
        uint64_t vs_fh = 0xCBF29CE484222325ull;
        if (rec.vs_tr) {
          for (uint32_t w = 0; w < 3u; ++w) {
            uint32_t mask = rec.vs_tr->result.vertex_fetch_slots[w];
            while (mask != 0u) {
              const uint32_t bit = static_cast<uint32_t>(__builtin_ctz(mask));
              mask &= mask - 1u;
              const uint32_t slot = w * 32u + bit;
              vs_needs_fetch = true;
              vs_fh ^= slot;
              vs_fh *= 0x100000001B3ull;
              vs_fh ^= (uint64_t(rec.fetch[slot * 2u + 1u]) << 32) | uint64_t(rec.fetch[slot * 2u]);
              vs_fh *= 0x100000001B3ull;
            }
          }
          for (const auto& tb : rec.vs_tr->result.textures) {
            if (tb.fetch_slot >= 32u) continue;
            vs_needs_fetch = true;
            const uint32_t d3 = rec.fetch[tb.fetch_slot * 6u + 3u] & 0x0007E000u;
            const uint32_t d4 = rec.fetch[tb.fetch_slot * 6u + 4u] & 0x003FF001u;
            vs_fh ^= 0x100u + tb.fetch_slot;
            vs_fh *= 0x100000001B3ull;
            vs_fh ^= (uint64_t(d4) << 32) | uint64_t(d3);
            vs_fh *= 0x100000001B3ull;
          }
        }
        if (vs_needs_fetch && (!have_vs_fetch || vs_fh != last_vs_fetch_hash)) {
          [enc setVertexBytes:rec.fetch
                       length:sizeof(rec.fetch)
                      atIndex:pgr4::gfx::kBufferFetch];
          last_vs_fetch_hash = vs_fh;
          have_vs_fetch = true;
        }

        // PS only reads texScale (d3 bits 13..18), lodBias (d4 bits 12..21) and array z-filter
        // (d4 bit 0) from ft[]. When all of them are 0 (~92-95% of draws), bind const_buf offset 0
        // (4 KB of permanent zeros) once instead of copying 768 inline bytes per draw.
        if (rec.ps_tr) {
          const bool ps_has_vfetch =
              (rec.ps_tr->result.vertex_fetch_slots[0] | rec.ps_tr->result.vertex_fetch_slots[1] |
               rec.ps_tr->result.vertex_fetch_slots[2]) != 0u;
          if (ps_has_vfetch) {
            if (ps_fetch_mode != PsFetchMode::kInlineBytes || rec.fetch_hash != last_ps_fetch_hash) {
              [enc setFragmentBytes:rec.fetch
                             length:sizeof(rec.fetch)
                            atIndex:pgr4::gfx::kBufferFetch];
              last_ps_fetch_hash = rec.fetch_hash;
              ps_fetch_mode = PsFetchMode::kInlineBytes;
            }
          } else if (!rec.ps_tr->result.textures.empty()) {
            bool all_zero = true;
            uint64_t ps_fh = 0xCBF29CE484222325ull;
            for (const auto& tb : rec.ps_tr->result.textures) {
              if (tb.fetch_slot >= 32u) continue;
              const uint32_t d3 = rec.fetch[tb.fetch_slot * 6u + 3u] & 0x0007E000u;
              const uint32_t d4 = rec.fetch[tb.fetch_slot * 6u + 4u] & 0x003FF001u;
              all_zero &= ((d3 | d4) == 0u);
              ps_fh ^= 0x100u + tb.fetch_slot;
              ps_fh *= 0x100000001B3ull;
              ps_fh ^= (uint64_t(d4) << 32) | uint64_t(d3);
              ps_fh *= 0x100000001B3ull;
            }
            if (all_zero) {
              if (ps_fetch_mode != PsFetchMode::kZeroBuf) {
                [enc setFragmentBuffer:pkt.const_buf offset:0 atIndex:pgr4::gfx::kBufferFetch];
                ps_fetch_mode = PsFetchMode::kZeroBuf;
              }
            } else if (ps_fetch_mode != PsFetchMode::kInlineBytes || ps_fh != last_ps_fetch_hash) {
              [enc setFragmentBytes:rec.fetch
                             length:sizeof(rec.fetch)
                            atIndex:pgr4::gfx::kBufferFetch];
              last_ps_fetch_hash = ps_fh;
              ps_fetch_mode = PsFetchMode::kInlineBytes;
            }
          }
        }
      } else {
        if (!have_vs_fetch || rec.fetch_hash != last_vs_fetch_hash) {
          [enc setVertexBytes:rec.fetch
                       length:sizeof(rec.fetch)
                      atIndex:pgr4::gfx::kBufferFetch];
          last_vs_fetch_hash = rec.fetch_hash;
          have_vs_fetch = true;
        }
        if (!have_ps_fetch || rec.fetch_hash != last_ps_fetch_hash) {
          [enc setFragmentBytes:rec.fetch
                         length:sizeof(rec.fetch)
                        atIndex:pgr4::gfx::kBufferFetch];
          last_ps_fetch_hash = rec.fetch_hash;
          have_ps_fetch = true;
        }
      }

      const CmdTexRange& tr = pass_cmd_ranges_[ci];
      for (uint32_t bi = 0; bi < tr.count; ++bi) {
        const ResolvedTexBinding& rb = pass_tex_bindings_[tr.start + bi];
        const uint32_t idx = rb.metal_index;
        if (!rb.is_pixel) {
          if (rb.tex && rb.tex != bound_vs_tex[idx]) {
            [enc setVertexTexture:rb.tex atIndex:idx];
            bound_vs_tex[idx] = rb.tex;
          }
          if (rb.samp && rb.samp != bound_vs_samp[idx]) {
            [enc setVertexSamplerState:rb.samp atIndex:idx];
            bound_vs_samp[idx] = rb.samp;
          }
        } else {
          if (rb.tex && rb.tex != bound_ps_tex[idx]) {
            [enc setFragmentTexture:rb.tex atIndex:idx];
            bound_ps_tex[idx] = rb.tex;
          }
          if (rb.samp && rb.samp != bound_ps_samp[idx]) {
            [enc setFragmentSamplerState:rb.samp atIndex:idx];
            bound_ps_samp[idx] = rb.samp;
          }
        }
      }

      const PrimitivePlan& pp = rec.decoded.primitive;
      const MTLPrimitiveType mtl_prim = ToMTLPrimitiveType(pp.metal_primitive);
      if (pp.mode == DrawDispatchMode::kInstancedQuad) {
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip
                vertexStart:0
                vertexCount:4
              instanceCount:pp.instance_count
               baseInstance:0];
      } else if (rec.indexed) {
        const MTLIndexType itype = rec.index_32bit ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16;
        [enc drawIndexedPrimitives:mtl_prim
                        indexCount:rec.index_count
                         indexType:itype
                       indexBuffer:pkt.index_buf
                 indexBufferOffset:rec.index_ring_offset
                     instanceCount:1
                        baseVertex:rec.base_vertex
                      baseInstance:0];
      } else {
        const NSUInteger vstart = rec.base_vertex > 0 ? NSUInteger(rec.base_vertex) : 0u;
        [enc drawPrimitives:mtl_prim
                vertexStart:vstart
                vertexCount:pp.output_count
              instanceCount:1
               baseInstance:0];
      }
    }

    [enc endEncoding];

    // Register tile-memory MSAA/depth resolve and direct-render outputs so subsequent passes bind
    // them directly.
    for (uint32_t i = 0; i < 4u; ++i) {
      if (pass.color[i].has_tile_resolve && tile_resolve_color[i]) {
        resolver_.RegisterTileResolved(pass.color[i].tile_resolve_dest, false,
                                       tile_resolve_color[i]);
      }
      if (pass.color[i].has_direct_resolve && direct_resolve_color[i]) {
        resolver_.RegisterTileResolved(pass.color[i].direct_resolve_dest, false,
                                       direct_resolve_color[i]);
      }
    }
    if (pass.depth.has_tile_resolve && tile_resolve_depth) {
      resolver_.RegisterTileResolved(pass.depth.tile_resolve_dest, true, tile_resolve_depth);
    }
  }

  void EncodePartialClear(id<MTLRenderCommandEncoder> enc, const RenderPassPlan& pass,
                          const PartialClearOp& op, const MTLPixelFormat color_fmts[4],
                          MTLPixelFormat depth_fmt, MTLPixelFormat stencil_fmt, uint32_t guest_w,
                          uint32_t guest_h, uint32_t pass_w, uint32_t pass_h) {
    uint8_t color_mask = 0;
    if (op.clear_color && !op.is_depth) {
      for (uint32_t i = 0; i < 4u; ++i) {
        if (pass.color[i].surface == op.surface) color_mask |= static_cast<uint8_t>(1u << i);
      }
    }
    id<MTLRenderPipelineState> pso = pipelines_.GetPartialClearPipeline(
        color_fmts, depth_fmt, stencil_fmt, pass.host_samples, color_mask);
    if (!pso) return;

    MTLViewport vp{0.0, 0.0, double(pass_w), double(pass_h), 0.0, 1.0};
    MTLScissorRect sc{0, 0, pass_w, pass_h};
    [enc setRenderPipelineState:pso];
    [enc setDepthStencilState:pipelines_.GetPartialClearDepthStencil(op.clear_depth,
                                                                     op.clear_stencil)];
    [enc setStencilReferenceValue:op.stencil_value];
    [enc setViewport:vp];
    [enc setScissorRect:sc];
    [enc setCullMode:MTLCullModeNone];
    [enc setTriangleFillMode:MTLTriangleFillModeFill];
    [enc setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
    [enc setDepthClipMode:MTLDepthClipModeClamp];

    // Normalize guest clear rect by guest pass dimensions into NDC [-1, 1]; the host viewport
    // (pass_w x pass_h) scales it cleanly to exact host pixels.
    const float x0 = (2.0f * float(op.rect.x) / float(guest_w)) - 1.0f;
    const float x1 = (2.0f * float(op.rect.x + op.rect.width) / float(guest_w)) - 1.0f;
    const float y0 = 1.0f - (2.0f * float(op.rect.y + op.rect.height) / float(guest_h));
    const float y1 = 1.0f - (2.0f * float(op.rect.y) / float(guest_h));

    PartialClearUniforms u{};
    for (int i = 0; i < 4; ++i) u.color[i] = op.rgba[i];
    u.rect_ndc[0] = x0;
    u.rect_ndc[1] = y0;
    u.rect_ndc[2] = x1;
    u.rect_ndc[3] = y1;
    u.depth = op.depth_value;

    [enc setVertexBytes:&u length:sizeof(u) atIndex:0];
    [enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
  }

  // Encode thread: runs MetalFX spatial upscaling into a private output texture when requested
  // and supported; logs once and returns nil (bilinear fallback) if unsupported.
  id<MTLTexture> ApplyMetalFXSpatial(id<MTLCommandBuffer> cb, id<MTLTexture> src_tex,
                                     uint32_t out_w, uint32_t out_h) {
    if (!src_tex || out_w == 0u || out_h == 0u) return nil;
    if (![MTLFXSpatialScalerDescriptor supportsDevice:device_]) {
      if (!metalfx_fallback_logged_) {
        metalfx_fallback_logged_ = true;
        std::fprintf(
            stderr,
            "pgr4-metal: MetalFX spatial upscaler is not supported on this device; falling back "
            "to bilinear\n");
      }
      return nil;
    }

    const uint32_t in_w = uint32_t(src_tex.width);
    const uint32_t in_h = uint32_t(src_tex.height);
    const MTLPixelFormat in_fmt = src_tex.pixelFormat;
    const MTLPixelFormat out_fmt = MTLPixelFormatBGRA8Unorm;

    if (!metalfx_scaler_ || !metalfx_out_ || metalfx_in_w_ != in_w || metalfx_in_h_ != in_h ||
        metalfx_out_w_ != out_w || metalfx_out_h_ != out_h || metalfx_in_fmt_ != in_fmt) {
      metalfx_scaler_ = nil;
      metalfx_out_ = nil;

      MTLFXSpatialScalerDescriptor* desc = [[MTLFXSpatialScalerDescriptor alloc] init];
      desc.inputWidth = in_w;
      desc.inputHeight = in_h;
      desc.outputWidth = out_w;
      desc.outputHeight = out_h;
      desc.colorTextureFormat = in_fmt;
      desc.outputTextureFormat = out_fmt;
      desc.colorProcessingMode = MTLFXSpatialScalerColorProcessingModePerceptual;

      id<MTLFXSpatialScaler> scaler = [desc newSpatialScalerWithDevice:device_];
      if (!scaler) {
        if (!metalfx_fallback_logged_) {
          metalfx_fallback_logged_ = true;
          std::fprintf(
              stderr,
              "pgr4-metal: MetalFX spatial scaler creation failed (%ux%u -> %ux%u); falling back "
              "to bilinear\n",
              in_w, in_h, out_w, out_h);
        }
        return nil;
      }

      MTLTextureDescriptor* td = [[MTLTextureDescriptor alloc] init];
      td.textureType = MTLTextureType2D;
      td.pixelFormat = out_fmt;
      td.width = out_w;
      td.height = out_h;
      td.mipmapLevelCount = 1;
      td.storageMode = MTLStorageModePrivate;
      td.usage =
          scaler.outputTextureUsage | MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
      id<MTLTexture> out_tex = [device_ newTextureWithDescriptor:td];
      if (!out_tex) return nil;

      metalfx_scaler_ = scaler;
      metalfx_out_ = out_tex;
      metalfx_in_w_ = in_w;
      metalfx_in_h_ = in_h;
      metalfx_out_w_ = out_w;
      metalfx_out_h_ = out_h;
      metalfx_in_fmt_ = in_fmt;
    }

    if ((src_tex.usage & metalfx_scaler_.colorTextureUsage) != metalfx_scaler_.colorTextureUsage) {
      if (!metalfx_fallback_logged_) {
        metalfx_fallback_logged_ = true;
        std::fprintf(
            stderr,
            "pgr4-metal: front texture lacks MetalFX required usage; falling back to bilinear\n");
      }
      return nil;
    }

    metalfx_scaler_.colorTexture = src_tex;
    metalfx_scaler_.inputContentWidth = in_w;
    metalfx_scaler_.inputContentHeight = in_h;
    metalfx_scaler_.outputTexture = metalfx_out_;
    [metalfx_scaler_ encodeToCommandBuffer:cb];
    return metalfx_out_;
  }

  void EncodePresentPass(id<MTLCommandBuffer> cb, id<MTLTexture> src_tex, id<MTLTexture> dst_tex,
                         uint32_t src_w, uint32_t src_h,
                         const pgr4::gfx::GraphicsSettings& graphics,
                         const pgr4::gfx::OverlayFrame* overlay = nullptr,
                         float exp_scale = 1.0f, uint32_t present_flags = 0u) {
    id<MTLRenderPipelineState> pso = pipelines_.GetPresentPipeline(dst_tex.pixelFormat);
    if (!pso || (!src_tex && !overlay)) return;

    const PicturePlacement place =
        PlacePicture(src_w, src_h, uint32_t(dst_tex.width), uint32_t(dst_tex.height),
                     g_screen.fill.load(std::memory_order_relaxed));
    const uint32_t rendered_w = src_tex ? uint32_t(src_tex.width) : 0;
    bool upscaled_picture = false;
    if (src_tex && present_flags == 0u && exp_scale == 1.0f &&
        ShouldUseMetalFXSpatial(graphics, uint32_t(src_tex.width), uint32_t(src_tex.height),
                                place.width, place.height)) {
      if (id<MTLTexture> upscaled = ApplyMetalFXSpatial(cb, src_tex, place.width, place.height)) {
        src_tex = upscaled;
        upscaled_picture = true;
      }
    }

    MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = dst_tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);

    PresentUniforms u{};
    u.scale[0] = place.scale[0], u.scale[1] = place.scale[1];
    u.offset[0] = place.offset[0], u.offset[1] = place.offset[1];
    u.gamma = 1.0f;
    u.exp_scale = exp_scale;
    u.flags = present_flags;
    if (upscaled_picture) u.flags |= 4u;
    if (rendered_w > src_w) u.edge = UncoveredEdge(uint32_t(src_tex.width), src_w, upscaled_picture);

    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (src_tex) {
      [enc setRenderPipelineState:pso];
      [enc setVertexBytes:&u length:sizeof(u) atIndex:0];
      [enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
      [enc setFragmentTexture:src_tex atIndex:0];
      [enc setFragmentSamplerState:pipelines_.PresentSampler() atIndex:0];
      [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    if (overlay) {
      overlay_.Draw(enc, *overlay, dst_tex.pixelFormat, uint32_t(dst_tex.width), uint32_t(dst_tex.height));
    }
    [enc endEncoding];
  }

  struct ResolvedTexBinding {
    bool is_pixel = false;
    uint8_t metal_index = 0;
    id<MTLTexture> tex = nil;
    id<MTLSamplerState> samp = nil;
  };
  struct CmdTexRange {
    uint32_t start = 0;
    uint32_t count = 0;
  };
  struct PassTexCacheEntry {
    uint32_t gen = 0;
    uint32_t fetch[6]{};
    uint8_t kind = 0;
    uint8_t allow_hd = 0;
    uint8_t mag = 0;
    uint8_t min = 0;
    uint8_t mip = 0;
    uint8_t aniso = 0;
    id<MTLTexture> tex = nil;
    id<MTLSamplerState> samp = nil;
  };

  // --- Immutable after Init() (until Shutdown() after threads join) ---
  bool initialized_ = false;
  pgr4::gfx::BackendConfig config_{};
  uint32_t render_w_ = 1280;
  uint32_t render_h_ = 720;
  bool use_encode_thread_ = false;
  bool profile_log_ = false;
  bool opt_swizzle_resolve_ = true;
  bool opt_present_fold_ = true;
  bool opt_encode_ = true;

  id<MTLDevice> device_ = nil;
  id<MTLCommandQueue> queue_ = nil;
  CAMetalLayer* metal_layer_ = nil;
  dispatch_semaphore_t in_flight_sem_ = nil;

  // --- Game thread only ---
  id<MTLBuffer> vertex_buf_ = nil;
  id<MTLBuffer> index_buf_ = nil;
  id<MTLBuffer> const_buf_ = nil;
  uint8_t* vertex_ptr_ = nullptr;
  uint8_t* index_ptr_ = nullptr;
  uint8_t* const_ptr_ = nullptr;
  std::vector<RetiredBuffer> retired_buffers_;

  DrawStateCache state_cache_;
  bool opt_const_alpha_ = true;
  bool opt_direct_resolve_ = true;
  std::unordered_map<uint64_t, PixelAlphaKind> ps_alpha_cache_;
  std::unordered_map<uint64_t, PassthroughRectVS> vs_rect_cache_;
  uint64_t last_sys_hash_ = 0;
  bool last_sh_valid_ = false;
  const TranslatedShader* last_vs_tr_ = nullptr;
  const TranslatedShader* last_ps_tr_ = nullptr;
  uint32_t last_ps_exports_ = 0;
  bool last_ps_writes_depth_ = false;
  bool last_refined_valid_ = false;
  DecodedDrawState last_refined_decoded_{};
  bool last_vb_valid_ = false;
  uint64_t last_vb_fetch_ver_ = 0;
  uint32_t last_vb_gen_ = 0;
  uint32_t last_vb_slots_[3]{};
  uint32_t last_vb_patched_[192]{};
  uint64_t last_vb_fetch_hash_ = 0;
  uint64_t last_vb_prefix_ = 0;

  VertexRangeCache vertex_cache_;
  IndexBufferCache index_cache_;
  ConstantRingUploader const_uploader_;
  RenderTargetTracker tracker_;
  TextureResidencyTracker tex_residency_;
  MetalStagingPool staging_pool_;
  TextureUntilePool untile_pool_;  // workers run strictly inside Swap() before Swap() returns
  uint32_t resolve_seq_ = 0;
  uint64_t current_frame_ = 1;
  uint32_t game_skipped_draws_ = 0;
  std::unordered_set<std::string> game_logged_skips_;
  pgr4::gfx::GraphicsSettings active_graphics_{};
  pgr4::gfx::GraphicsSettings pending_graphics_{};
  bool pending_graphics_dirty_ = false;
  bool frame_has_work_ = false;

  // --- Cross-thread synchronization ---
  FrameQueue<FramePacket> frame_queue_;
  MetalPipelineCache pipelines_;  // per metal_pipelines.h THREADS contract
  std::shared_ptr<DrawableProbeState> drawable_probe_;
  std::shared_ptr<FramePacer> pacer_;  // null: off screen
  std::atomic<uint64_t> submitted_frame_{0};
  std::shared_ptr<GpuTimingState> gpu_state_ = std::make_shared<GpuTimingState>();
  mutable std::mutex stats_mutex_;
  pgr4::gfx::BackendStats last_stats_{};

  // --- Encode thread only ---
  MetalTextureCache textures_;
  MetalResolver resolver_;
  MetalOverlay overlay_;
  ScreenLog screen_log_;
  std::vector<SurfaceGpu> surfaces_;
  std::vector<id<MTLRenderPipelineState>> frame_psos_;
  std::vector<ResolvedTexBinding> pass_tex_bindings_;
  std::vector<CmdTexRange> pass_cmd_ranges_;
  std::array<PassTexCacheEntry, 256> pass_tex_cache_{};
  uint32_t pass_tex_cache_gen_ = 0;
  id<MTLTexture> offscreen_rgba_ = nil;
  id<MTLTexture> last_front_tex_ = nil;
  float last_front_exp_scale_ = 1.0f;
  // The resolve into the front buffer that the last present did itself. RunDeferredFront catches up
  // on it when the game still needs the image in memory.
  struct DeferredFront {
    id<MTLTexture> texture = nil;
    ResolveOp op{};
    float exp_scale = 1.0f;
    uint32_t flags = 0;
  } deferred_front_;
  uint32_t last_front_present_flags_ = 0u;
  uint32_t deferred_front_runs_ = 0;
  uint32_t last_swap_w_ = 1280;
  uint32_t last_swap_h_ = 720;
  id<MTLCommandBuffer> last_cb_ = nil;
  std::unordered_set<std::string> encode_logged_skips_;
  bool has_pending_pipeline_prune_ = false;
  uint64_t pending_pipeline_prune_after_frame_ = 0;
  uint8_t pending_pipeline_prune_msaa_ = 0;
  bool has_pending_sampler_prune_ = false;
  uint64_t pending_sampler_prune_after_frame_ = 0;
  id<MTLFXSpatialScaler> metalfx_scaler_ = nil;
  id<MTLTexture> metalfx_out_ = nil;
  uint32_t metalfx_in_w_ = 0;
  uint32_t metalfx_in_h_ = 0;
  uint32_t metalfx_out_w_ = 0;
  uint32_t metalfx_out_h_ = 0;
  MTLPixelFormat metalfx_in_fmt_ = MTLPixelFormatInvalid;
  bool metalfx_fallback_logged_ = false;
};

}  // namespace

}  // namespace pgr4::metal

namespace pgr4::gfx {

std::unique_ptr<IBackend> CreateMetalBackend() {
  return std::make_unique<pgr4::metal::MetalBackend>();
}

}  // namespace pgr4::gfx
