// Portable EDRAM render target tracker and tile-based render pass planner (Milestone 2).
//
// Pure C++20 logic with zero Metal dependencies:
//   - Tracks distinct guest EDRAM surfaces (base, pitch, MSAA, Metal pixel format)
//   - Shares storage across blending-precision variants (2_10_10_10_FLOAT <-> _AS_16_16_16_16)
//   - Handles EDRAM surface reuse, format changes, and EDRAM clear residue propagation
//   - Merges consecutive compatible draws into minimal render passes
//   - Folds full-surface clears (including post-resolve clears) into LoadAction::kClear
//   - Folds compatible MSAA / depth resolves into tile-memory StoreAction::kMultisampleResolve
//   - Runs backward liveness analysis to downgrade dead stores to kDontCare and identify
//     memoryless-eligible surfaces (0 RAM on Apple Silicon TBDR)
//
// EDRAM aliasing and clear-residue rules are informed by pgr4-native/src/native/render_targets.cpp
// (MIT License, Copyright 2026 the pgr4-native authors).
#pragma once

#include <array>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "../../frame_api.h"
#include "graphics_settings.h"
#include "pipeline_state.h"
#include "texture_layout.h"
#include "xenos_defs.h"

namespace pgr4::metal {

using SurfaceId = uint32_t;
inline constexpr SurfaceId kInvalidSurface = UINT32_MAX;

enum class LoadAction : uint8_t {
  kDontCare = 0,
  kLoad,
  kClear,
};

enum class StoreAction : uint8_t {
  kDontCare = 0,
  kStore,
  kMultisampleResolve,
  kStoreAndMultisampleResolve,
};

struct SurfaceKey {
  bool is_depth = false;
  uint32_t edram_base = 0;  // 12-bit tile offset
  uint32_t pitch = 0;       // pixels (RB_SURFACE_INFO::surface_pitch)
  uint32_t samples = 1;     // 1, 2, or 4
  MetalPixelFormat format = MetalPixelFormat::kInvalid;

  bool operator==(const SurfaceKey&) const = default;
  uint64_t Hash() const;
};

struct SurfaceKeyHasher {
  size_t operator()(const SurfaceKey& k) const { return static_cast<size_t>(k.Hash()); }
};

struct SurfaceDesc {
  SurfaceId id = kInvalidSurface;
  SurfaceKey key{};
  uint32_t width = 0;               // guest pixels
  uint32_t height = 0;              // guest pixels
  uint32_t host_width = 0;          // host pixels (scaled if `scaled` && render_scale != 1)
  uint32_t host_height = 0;         // host pixels
  uint32_t host_samples = 1;        // host MSAA samples (may override key.samples on main scene)
  uint32_t last_guest_format = 0;   // ColorRenderTargetFormat or DepthRenderTargetFormat
  bool is_7e3 = false;
  bool scaled = false;              // result of ShouldScaleSurface()
  bool memoryless_eligible = false;  // computed by FinalizeFrame()
  uint32_t format_alias_count = 0;   // times another format reused the same EDRAM tiles
};

struct Rect2D {
  int32_t x = 0, y = 0, width = 0, height = 0;
  bool empty() const { return width <= 0 || height <= 0; }
  bool covers(uint32_t w, uint32_t h) const {
    return x <= 0 && y <= 0 && width >= int32_t(w) && height >= int32_t(h);
  }
  bool operator==(const Rect2D&) const = default;
};

struct ResolveDestDesc {
  uint32_t guest_address = 0;  // physical address of target level/slice
  uint32_t width = 0;          // guest level width
  uint32_t height = 0;         // guest level height
  uint32_t host_width = 0;     // host level width
  uint32_t host_height = 0;    // host level height
  uint32_t dst_x = 0;          // guest destination x
  uint32_t dst_y = 0;          // guest destination y
  uint32_t host_dst_x = 0;     // host destination x
  uint32_t host_dst_y = 0;     // host destination y
  uint32_t dst_level = 0;
  uint32_t dst_slice = 0;
  bool scaled = false;
  bool rb_swapped = false;  // hardware MTLTextureSwizzleChannels swaps R<->B on sample instead of compute resolve
  xenos::TextureFormat guest_format = xenos::TextureFormat::k_8_8_8_8;
  MetalPixelFormat metal_format = MetalPixelFormat::kInvalid;
  TextureKey texture_key{};
};

struct ColorAttachmentPlan {
  SurfaceId surface = kInvalidSurface;
  LoadAction load_action = LoadAction::kDontCare;
  StoreAction store_action = StoreAction::kDontCare;
  float clear_color[4] = {};
  bool has_tile_resolve = false;
  ResolveDestDesc tile_resolve_dest{};
  // When true (1x pass whose sole consumer is a matching full-surface resolve and whose surface
  // is not loaded/read elsewhere), Metal renders directly into `direct_resolve_dest`, eliminating
  // the separate resolve copy/compute pass. If `direct_resolve_needs_fresh_tex` is true, the pass
  // also samples an earlier texture at the same guest address, so Metal renders into a ping-pong
  // texture distinct from the sampled one and swaps it into the registry at pass end.
  bool has_direct_resolve = false;
  bool direct_resolve_needs_fresh_tex = false;
  ResolveDestDesc direct_resolve_dest{};
};

struct DepthAttachmentPlan {
  SurfaceId surface = kInvalidSurface;
  LoadAction depth_load_action = LoadAction::kDontCare;
  StoreAction depth_store_action = StoreAction::kDontCare;
  LoadAction stencil_load_action = LoadAction::kDontCare;
  StoreAction stencil_store_action = StoreAction::kDontCare;
  float clear_depth = 1.0f;
  uint8_t clear_stencil = 0;
  bool has_tile_resolve = false;
  ResolveDestDesc tile_resolve_dest{};
};

struct PartialClearOp {
  SurfaceId surface = kInvalidSurface;
  bool is_depth = false;
  bool clear_color = false;
  bool clear_depth = false;
  bool clear_stencil = false;
  float rgba[4] = {};
  float depth_value = 1.0f;
  uint8_t stencil_value = 0;
  Rect2D rect{};
};

// A recorded command inside a render pass (either a draw index into the caller's draw stream,
// or an in-pass partial clear quad).
struct PassCommand {
  enum class Kind : uint8_t { kDraw, kPartialClear };
  Kind kind = Kind::kDraw;
  uint32_t draw_index = 0;  // index of the Draw() call in the frame (0, 1, 2, ...)
  PartialClearOp partial_clear{};
};

struct RenderPassPlan {
  uint32_t pass_index = 0;
  uint32_t width = 0;          // guest pass width
  uint32_t height = 0;         // guest pass height
  uint32_t host_width = 0;     // host pass width
  uint32_t host_height = 0;    // host pass height
  uint32_t samples = 1;        // guest sample count
  uint32_t host_samples = 1;   // host sample count (used for Metal pipelines & attachments)
  float scale_x = 1.0f;        // host_width / width (exact 1.0f when unscaled)
  float scale_y = 1.0f;        // host_height / height (exact 1.0f when unscaled)
  bool scaled = false;
  ColorAttachmentPlan color[4]{};
  DepthAttachmentPlan depth{};
  std::vector<PassCommand> commands;
};

enum class ResolveKind : uint8_t {
  kTileStoreAction = 0,  // folded into preceding RenderPassPlan's store_action (no separate pass)
  kBlitCopy,             // 1x bitwise-identical copy via MTLBlitCommandEncoder
  kComputeResolve,       // general compute resolve (MSAA/depth/7e3/format-conv/bias/swap)
  kDirectRender,         // 1x producer pass renders directly into dest (zero-copy resolve)
};

struct ResolveOp {
  uint32_t resolve_index = 0;  // index of the Resolve() call in the frame
  ResolveKind kind = ResolveKind::kComputeResolve;
  SurfaceId source_surface = kInvalidSurface;
  bool source_is_depth = false;
  uint32_t source_guest_format = 0;
  uint32_t source_samples = 1;
  uint32_t host_source_samples = 1;
  Rect2D src_rect{};       // guest source rect
  Rect2D host_src_rect{};  // host source rect
  ResolveDestDesc dest{};
  xenos::CopySampleSelect sample_select = xenos::CopySampleSelect::k0;
  int32_t exp_bias = 0;
  bool swap_rb = false;
  uint32_t dest_number_format = 0;  // xenos::SurfaceNumberFormat
};

// Top-level ordered GPU operation in a finalized frame.
struct FrameOp {
  enum class Kind : uint8_t { kRenderPass, kResolve };
  Kind kind = Kind::kRenderPass;
  uint32_t index = 0;  // index into FramePlan::passes or FramePlan::resolves
};

struct TrackerStats {
  uint32_t draws_recorded = 0;
  uint32_t draws_skipped = 0;
  uint32_t clears_recorded = 0;
  uint32_t clears_merged_into_load = 0;
  uint32_t clears_dropped_overwritten = 0;
  uint32_t edram_fills_propagated = 0;
  uint32_t resolves_total = 0;
  uint32_t resolves_tile_folded = 0;
  uint32_t resolves_direct_render = 0;
  uint32_t loads_downgraded_dontcare = 0;
  uint32_t resolves_blit = 0;
  uint32_t resolves_compute = 0;
  uint32_t render_passes = 0;
  uint32_t stores_downgraded_dontcare = 0;
  uint32_t memoryless_surfaces = 0;
  uint32_t format_changes = 0;
};

struct FramePlan {
  std::vector<RenderPassPlan> passes;
  std::vector<ResolveOp> resolves;
  std::vector<FrameOp> ops;
  TrackerStats stats{};
  // Some draw samples the image the frame before put on screen.
  bool samples_last_front = false;
};

// Optional explicit resolve overrides when hooks supply them outside RB_COPY_* shadow regs.
struct ResolveOverrides {
  bool valid = false;
  xenos::CopySampleSelect sample_select = xenos::CopySampleSelect::k0;
  int32_t exp_bias = 0;
  bool swap_rb = false;
};

// Optional per-draw hints from DecodedDrawState so the tracker can prove fullscreen overwrites
// and destination-alpha independence without re-decoding pipeline state.
struct DrawPassHints {
  bool valid = false;
  bool full_rgba_overwrite = false;  // opaque fullscreen kRectangleList, wmask 0xF, no z/st/kill
  bool full_rgb_overwrite = false;   // same, wmask has RGB (0x7)
  bool reads_dst_alpha = false;      // blend factors reference DST_ALPHA / SRC_ALPHA_SATURATED
};

class RenderTargetTracker {
 public:
  RenderTargetTracker() = default;

  // Sets the game's nominal screen dimensions (default 1280x720) used by ShouldScaleSurface().
  void SetRenderDimensions(uint32_t render_width, uint32_t render_height);

  // Applies sanitized GraphicsSettings (render_scale and msaa) for subsequent frames.
  void SetGraphics(const pgr4::gfx::GraphicsSettings& settings);

  // Independent optimization switches (default true; disable via PGR4_OPT_DIRECT_RESOLVE=0 /
  // PGR4_OPT_SWIZZLE_RESOLVE=0 for A/B testing).
  void SetDirectResolveEnabled(bool enabled) { opt_direct_resolve_ = enabled; }
  void SetSwizzleResolveEnabled(bool enabled) { opt_swizzle_resolve_ = enabled; }

  // Starts a new frame (clears per-frame pass list, preserves surface pool across frames).
  void BeginFrame();

  // Records a DrawCall (index = caller's draw sequence number).
  // ps_color_exports: bitmask of color targets written by PS (0xF if unknown).
  // texture_slots: fetch slots the shaders really sample (all if unknown). A pass must not resolve
  // into a texture its own draws sample: tiles are written back while others still read it.
  // Returns the assigned draw_index if included in a pass, or UINT32_MAX if skipped.
  uint32_t RecordDraw(const pgr4::gfx::DrawCall& draw, uint32_t draw_index,
                      uint32_t ps_color_exports = 0xFu, uint32_t texture_slots = ~0u,
                      const DrawPassHints& hints = {});

  // Records a ClearCall. Full-surface clears are deferred and merged into LoadAction::kClear.
  void RecordClear(const pgr4::gfx::ClearCall& clear);

  // Records a ResolveCall. Attempts tile-memory store-action folding before falling back to
  // blit or compute resolve. Defers post-resolve clears onto the source surface.
  void RecordResolve(const pgr4::gfx::ResolveCall& resolve, uint32_t resolve_index,
                     const ResolveOverrides& overrides = {});

  // Closes any open render pass, runs backward liveness optimization (StoreAction::kDontCare
  // downgrades and memoryless eligibility), and returns the completed FramePlan.
  // Optional `front_base_page`: base_page of SwapCall::front_fetch (enables proving that alpha
  // on the final pass before presentation is ignored by present_ps).
  FramePlan FinalizeFrame(uint32_t front_base_page = 0);

  // Access tracked surface descriptors (indexed by SurfaceId).
  const std::vector<SurfaceDesc>& Surfaces() const { return surfaces_; }
  const SurfaceDesc* GetSurface(SurfaceId id) const {
    return id < surfaces_.size() ? &surfaces_[id] : nullptr;
  }

  // Extracts the Metal pixel formats of a finalized RenderPassPlan's attachments (Review Point 2).
  void GetPassAttachmentFormats(const RenderPassPlan& pass, MetalPixelFormat color_fmts[4],
                                MetalPixelFormat& depth_fmt) const {
    for (uint32_t i = 0; i < 4u; ++i) {
      color_fmts[i] = (pass.color[i].surface != kInvalidSurface &&
                       pass.color[i].surface < surfaces_.size())
                          ? surfaces_[pass.color[i].surface].key.format
                          : MetalPixelFormat::kInvalid;
    }
    depth_fmt = (pass.depth.surface != kInvalidSurface && pass.depth.surface < surfaces_.size())
                    ? surfaces_[pass.depth.surface].key.format
                    : MetalPixelFormat::kInvalid;
  }

  // Resets all surfaces and EDRAM state (e.g., on shutdown or test reset).
  void Reset();

 private:
  struct PendingClear {
    bool has_color = false;
    bool has_depth = false;
    bool has_stencil = false;
    float rgba[4] = {};
    float depth_value = 1.0f;
    uint8_t stencil_value = 0;
    std::vector<PartialClearOp> partials;
  };

  struct EdramFill {
    uint64_t seq = 0;
    uint32_t base_tile = 0;
    uint32_t pitch_tiles = 1;
    uint32_t first_tile = 0;
    uint32_t end_tile = 0;
    uint32_t storage_format = 0;  // GetStorageColorFormat(guest_format)
    float color[4] = {};
    Rect2D rect_pixels{};
    uint32_t src_samples = 1;
    bool src_64bpp = false;
  };

  struct SurfaceState {
    SurfaceId id = kInvalidSurface;
    bool has_valid_contents = false;
    uint64_t fill_seq = 0;
    PendingClear pending{};
    // Last guest physical address this surface was resolved to (for hazard tracking).
    uint32_t last_resolve_addr = 0;
  };

  SurfaceId GetOrCreateSurface(bool is_depth, uint32_t surface_info, uint32_t rt_info,
                               uint32_t width_hint, uint32_t height_hint);
  void UpdateSurfaceHostMetrics(SurfaceDesc& desc) const;
  void SyncPassMetrics(RenderPassPlan& pass) const;
  Rect2D ComputeHostSrcRect(const SurfaceDesc& src, const Rect2D& guest_rect) const;
  void CloseActivePass();
  bool CanMergeDrawIntoActivePass(const SurfaceId color_ids[4], uint32_t color_mask,
                                  SurfaceId depth_id, uint32_t samples, uint32_t host_samples,
                                  uint32_t width, uint32_t height) const;
  void StartPassForDraw(const SurfaceId color_ids[4], uint32_t color_mask, SurfaceId depth_id,
                        uint32_t samples, uint32_t host_samples, uint32_t width, uint32_t height);
  void BindAttachmentToPass(RenderPassPlan& pass, uint32_t slot, SurfaceId sid);
  void BindDepthToPass(RenderPassPlan& pass, SurfaceId sid);
  void ApplyPendingClearsToPass(RenderPassPlan& pass, SurfaceId sid, bool is_depth);
  void RecordEdramFill(SurfaceId sid, const Rect2D& rect, const float rgba[4]);
  void DropEdramFillsOver(SurfaceId sid, uint32_t rows);
  void SyncEdramFills(SurfaceId sid);
  void DeferClearOnSurface(SurfaceId sid, bool is_depth, bool clear_color, bool clear_depth,
                           bool clear_stencil, const float rgba[4], float depth_val,
                           uint8_t stencil_val, const Rect2D& rect);
  bool CanFoldTileResolve(const RenderPassPlan& pass, uint32_t source_slot, bool is_depth,
                          SurfaceId src_sid, const ResolveDestDesc& dest,
                          const Rect2D& src_rect, const Rect2D& host_src_rect,
                          xenos::CopySampleSelect sample_select, int32_t exp_bias,
                          bool swap_rb) const;
  // Whether a resolve that exchanges red and blue may leave them as they are and mark the image
  // (ResolveDestDesc::rb_swapped). Not for the front buffer, which MetalFX reads, and only for
  // images of one level and slice, so all parts of an image have the same order.
  bool MaySwizzle(const ResolveDestDesc& dest) const;
  void MaterializePendingClearsForRead(SurfaceId sid, bool is_depth, const Rect2D& read_rect);
  void NoteSampledTextures(const pgr4::gfx::ConstantBlock& fetch, uint32_t slots);
  static bool Samples(const std::vector<uint64_t>& pages, const ResolveDestDesc& dest);
  bool DrawSamplesUnflushedResolve(const pgr4::gfx::DrawCall& draw) const;

  uint32_t render_width_ = 1280;
  uint32_t render_height_ = 720;
  float render_scale_ = 1.0f;
  uint8_t msaa_override_ = 0;
  bool opt_direct_resolve_ = true;
  bool opt_swizzle_resolve_ = true;
  uint32_t last_front_page_ = 0;
  uint32_t older_front_page_ = 0;  // the game may alternate between two

  struct PassDrawMeta {
    bool first_cmd_full_rgba = false;
    bool first_cmd_full_rgb = false;
    bool any_reads_dst_alpha = false;
  };
  PassDrawMeta active_pass_meta_{};
  std::vector<PassDrawMeta> pass_draw_meta_;

  std::vector<SurfaceDesc> surfaces_;
  std::vector<SurfaceState> surface_states_;
  std::unordered_map<SurfaceKey, SurfaceId, SurfaceKeyHasher> surface_map_;
  // Tracks which SurfaceId last owned an EDRAM base tile (for format-change detection).
  std::unordered_map<uint32_t, SurfaceId> edram_base_owner_;
  std::vector<EdramFill> edram_fills_;
  uint64_t fill_seq_ = 0;

  // Per-frame state.
  FramePlan frame_{};
  bool has_active_pass_ = false;
  RenderPassPlan active_pass_{};
  // Guest physical addresses written by tile-folded resolves in the currently open pass.
  std::vector<uint32_t> active_pass_resolve_addrs_;

  // Guest pages sampled by the draws of MSAA passes, one bit each: the open pass, and the closed
  // ones by pass index (empty for passes without MSAA, which never fold a resolve).
  std::vector<uint64_t> sampled_pages_;
  std::vector<std::vector<uint64_t>> pass_sampled_pages_;
  uint64_t last_sampled_fetch_ver_ = 0;
  uint32_t last_sampled_slots_ = 0;

  // Fast consecutive-draw cache (invalidated whenever pass/clears/resolves change).
  bool last_draw_valid_ = false;
  uint64_t last_draw_regs_ver_ = 0;
  uint32_t last_draw_ps_exports_ = 0;
  bool last_draw_ps_bound_ = false;
  bool last_draw_polygonal_ = false;
  SurfaceId last_draw_color_ids_[4] = {kInvalidSurface, kInvalidSurface, kInvalidSurface,
                                       kInvalidSurface};
  SurfaceId last_draw_depth_id_ = kInvalidSurface;
  uint32_t last_draw_height_hint_ = 0;
};

}  // namespace pgr4::metal
