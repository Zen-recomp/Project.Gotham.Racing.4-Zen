// Portable register -> Metal pipeline, depth-stencil, sampler, viewport/scissor,
// SystemConstants, and ShaderOptions extraction.
//
// Register decoding, viewport/scissor math, color masks, polygon offset, and blend rules
// are derived from Xenia / ReXGlue (BSD-3-Clause) and pgr4-native (MIT License).
// Plain C++20, no platform headers.
#pragma once

#include <cstdint>

#include "../../frame_api.h"
#include "primitive_conv.h"
#include "texture_layout.h"
#include "xenos_defs.h"

namespace pgr4::metal {

enum class MetalBlendFactor : uint8_t {
  kZero = 0,
  kOne,
  kSrcColor,
  kOneMinusSrcColor,
  kSrcAlpha,
  kOneMinusSrcAlpha,
  kDstColor,
  kOneMinusDstColor,
  kDstAlpha,
  kOneMinusDstAlpha,
  kBlendColor,
  kOneMinusBlendColor,
  kBlendAlpha,
  kOneMinusBlendAlpha,
  kSrcAlphaSaturated,
};

enum class MetalBlendOp : uint8_t {
  kAdd = 0,
  kSubtract,
  kReverseSubtract,
  kMin,
  kMax,
};

enum class MetalCompareFunc : uint8_t {
  kNever = 0,
  kLess,
  kEqual,
  kLessEqual,
  kGreater,
  kNotEqual,
  kGreaterEqual,
  kAlways,
};

enum class MetalStencilOp : uint8_t {
  kKeep = 0,
  kZero,
  kReplace,
  kIncrementClamp,
  kDecrementClamp,
  kInvert,
  kIncrementWrap,
  kDecrementWrap,
};

enum class MetalCullMode : uint8_t {
  kNone = 0,
  kFront,
  kBack,
};

enum class MetalWinding : uint8_t {
  kClockwise = 0,
  kCounterClockwise,
};

enum class MetalFillMode : uint8_t {
  kFill = 0,
  kLines,
};

enum class MetalAddressMode : uint8_t {
  kRepeat = 0,
  kMirrorRepeat,
  kClampToEdge,
  kMirrorClampToEdge,
  kClampToBorderColor,
};

enum class MetalBorderColor : uint8_t {
  kTransparentBlack = 0,
  kOpaqueBlack,
  kOpaqueWhite,
};

enum class MetalFilter : uint8_t {
  kNearest = 0,
  kLinear,
};

enum class MetalMipFilter : uint8_t {
  kNotMipmapped = 0,
  kNearest,
  kLinear,
};

// Maps a Xenos color/depth render target format to a Metal pixel format.
MetalPixelFormat ColorRTFormatToMetal(xenos::ColorRenderTargetFormat fmt);
MetalPixelFormat DepthRTFormatToMetal(xenos::DepthRenderTargetFormat fmt);

// Fast deterministic 64-bit hash (FNV-1a + Murmur3 finalizer) for state keys.
uint64_t HashBytes64(const void* data, size_t size, uint64_t seed = 0xCBF29CE484222325ull);
// previous must be null or the exact block used to compute prefix.
uint64_t HashPatchedFetch(const uint32_t (&fetch)[192], const uint32_t* previous,
                          uint64_t& prefix);

// POD key for MTLRenderPipelineState (zero implicit padding).
struct ColorAttachmentDesc {
  MetalPixelFormat format = MetalPixelFormat::kInvalid;
  uint8_t write_mask = 0;  // bits 0..3 = R,G,B,A
  uint8_t blend_enable = 0;
  MetalBlendFactor src_rgb = MetalBlendFactor::kOne;
  MetalBlendFactor dst_rgb = MetalBlendFactor::kZero;
  MetalBlendOp op_rgb = MetalBlendOp::kAdd;
  MetalBlendFactor src_alpha = MetalBlendFactor::kOne;
  MetalBlendFactor dst_alpha = MetalBlendFactor::kZero;
  MetalBlendOp op_alpha = MetalBlendOp::kAdd;
  uint8_t is_7e3 = 0;  // 1 if guest RT is 2_10_10_10_FLOAT / _AS_16_16_16_16
  uint8_t pad = 0;
};
static_assert(sizeof(ColorAttachmentDesc) == 12);

struct PipelineStateDesc {
  uint64_t vs_hash = 0;
  uint64_t ps_hash = 0;
  uint64_t vs_options_hash = 0;
  uint64_t ps_options_hash = 0;
  ColorAttachmentDesc color[4]{};
  MetalPixelFormat depth_format = MetalPixelFormat::kInvalid;
  MetalPixelFormat stencil_format = MetalPixelFormat::kInvalid;
  uint8_t sample_count = 1;
  uint8_t rasterization_enabled = 1;
  uint8_t alpha_to_coverage = 0;
  uint8_t color_target_mask = 0;  // bit i = attachment i bound
  uint8_t rt_7e3_mask = 0;        // bit i = attachment i requires 7e3 clamping
  uint8_t pad[7]{};

  uint64_t Hash() const { return HashBytes64(this, sizeof(*this)); }
  bool operator==(const PipelineStateDesc& o) const;
};
static_assert(sizeof(PipelineStateDesc) == 96);

// POD key for MTLDepthStencilState (zero implicit padding).
struct StencilFaceDesc {
  MetalCompareFunc compare = MetalCompareFunc::kAlways;
  MetalStencilOp fail_op = MetalStencilOp::kKeep;
  MetalStencilOp depth_fail_op = MetalStencilOp::kKeep;
  MetalStencilOp pass_op = MetalStencilOp::kKeep;
  uint8_t read_mask = 0xFF;
  uint8_t write_mask = 0xFF;
  uint8_t pad[2]{};
};
static_assert(sizeof(StencilFaceDesc) == 8);

struct DepthStencilStateDesc {
  MetalCompareFunc depth_compare = MetalCompareFunc::kAlways;
  uint8_t depth_write = 0;
  uint8_t depth_enable = 0;
  uint8_t stencil_enable = 0;
  StencilFaceDesc front{};
  StencilFaceDesc back{};

  uint64_t Hash() const { return HashBytes64(this, sizeof(*this)); }
  bool operator==(const DepthStencilStateDesc& o) const;
};
static_assert(sizeof(DepthStencilStateDesc) == 20);

// POD key for MTLSamplerState (zero implicit padding).
struct SamplerStateDesc {
  MetalAddressMode address_u = MetalAddressMode::kClampToEdge;
  MetalAddressMode address_v = MetalAddressMode::kClampToEdge;
  MetalAddressMode address_w = MetalAddressMode::kClampToEdge;
  MetalBorderColor border_color = MetalBorderColor::kOpaqueBlack;
  MetalFilter min_filter = MetalFilter::kNearest;
  MetalFilter mag_filter = MetalFilter::kNearest;
  MetalMipFilter mip_filter = MetalMipFilter::kNotMipmapped;
  uint8_t max_anisotropy = 1;
  uint8_t lod_min = 0;
  uint8_t lod_max = 15;
  int16_t lod_bias_fixed = 0;  // 5 fractional bits from fetch.lod_bias

  uint64_t Hash() const { return HashBytes64(this, sizeof(*this)); }
  bool operator==(const SamplerStateDesc& o) const;
};
static_assert(sizeof(SamplerStateDesc) == 12);

struct ViewportDesc {
  float x = 0.0f;
  float y = 0.0f;
  float width = 0.0f;
  float height = 0.0f;
  float z_min = 0.0f;
  float z_max = 1.0f;
  float ndc_scale[3] = {1.0f, 1.0f, 1.0f};
  float ndc_offset[3] = {0.0f, 0.0f, 0.0f};
};

struct ScissorDesc {
  uint32_t x = 0;
  uint32_t y = 0;
  uint32_t width = 0;
  uint32_t height = 0;
};

struct DynamicDrawState {
  ViewportDesc viewport{};
  ScissorDesc scissor{};
  MetalCullMode cull_mode = MetalCullMode::kNone;
  MetalWinding front_winding = MetalWinding::kCounterClockwise;
  MetalFillMode fill_mode = MetalFillMode::kFill;
  bool depth_clip = true;
  float depth_bias = 0.0f;
  float slope_scale_depth_bias = 0.0f;
  float blend_color[4] = {};
  uint32_t stencil_ref_front = 0;
  uint32_t stencil_ref_back = 0;
};

struct DecodedDrawState {
  bool valid = false;
  bool rasterization = false;
  bool skip = false;
  const char* error = nullptr;
  PrimitivePlan primitive{};
  PipelineStateDesc pipeline{};
  DepthStencilStateDesc depth_stencil{};
  DynamicDrawState dynamic{};
  pgr4::gfx::SystemConstants sys_constants{};
  pgr4::gfx::ShaderOptions vs_options{};
  pgr4::gfx::ShaderOptions ps_options{};
};

// Decodes a texture fetch constant + optional shader instruction overrides into a sampler desc.
// Override defaults (3 = kUseFetchConst for filters, 7 = kUseFetchConst for aniso) match
// pgr4::gfx::TextureBinding.
// `anisotropy_setting`: 0 = game default, 1..16 = override max_anisotropy ONLY for linearly
// filtered samplers on mipmapped 2D textures.
SamplerStateDesc DecodeSamplerFromFetch(const uint32_t fetch_dwords[6], uint8_t mag_override = 3,
                                        uint8_t min_override = 3, uint8_t mip_override = 3,
                                        uint8_t aniso_override = 7,
                                        uint8_t anisotropy_setting = 0);

// Computes a stable 64-bit hash of pgr4::gfx::ShaderOptions (for shader/pipeline caching).
uint64_t HashShaderOptions(const pgr4::gfx::ShaderOptions& opts);

// Extracts full Metal pipeline, depth-stencil, dynamic state, SystemConstants, and ShaderOptions
// from a guest DrawCall.
// ps_color_exports: bitmask of RTs the pixel shader exports (default 0xF if unknown before
// translation). ps_writes_depth: true if pixel shader exports oDepth.
DecodedDrawState DecodeDrawState(const pgr4::gfx::DrawCall& draw, uint32_t render_width,
                                 uint32_t render_height, uint32_t ps_color_exports = 0xFu,
                                 bool ps_writes_depth = false);

// Fast post-translation refinement: updates pipeline color write masks and viewport depth range
// once exact pixel-shader exports are known, avoiding a full second DecodeDrawState() call.
void RefineDrawStateForPixelExports(DecodedDrawState& state, const pgr4::gfx::ConstantBlock& regs,
                                    uint32_t ps_color_exports, bool ps_writes_depth);

// Aligns a draw's PipelineStateDesc and DepthStencilStateDesc to match the exact attachments
// of its finalized Metal render pass (Review Point 2):
//   - unused color attachments bound by the pass get the pass's format with write_mask = 0
//   - draws without depth inside a pass with depth get the pass's depth/stencil format with
//     depth/stencil test and writes disabled.
void MatchPipelineToPass(PipelineStateDesc& pipe, DepthStencilStateDesc& ds,
                         const MetalPixelFormat pass_color_fmts[4],
                         MetalPixelFormat pass_depth_fmt, uint32_t pass_samples);

// Helper functions also useful standalone / in RT tracker.
bool IsRasterizationPotentiallyDone(const pgr4::gfx::ConstantBlock& regs, bool polygonal);
uint32_t GetNormalizedColorMask(const pgr4::gfx::ConstantBlock& regs, uint32_t ps_color_exports);
xenos::RB_DEPTHCONTROL GetNormalizedDepthControl(const pgr4::gfx::ConstantBlock& regs);
ViewportDesc ComputeViewport(const pgr4::gfx::ConstantBlock& regs, bool ps_writes_depth);
ScissorDesc ComputeScissor(const pgr4::gfx::ConstantBlock& regs);

// Provable constant-alpha classification for a Xenos pixel shader's col0.w export.
enum class PixelAlphaKind : uint8_t {
  kUnknown = 0,
  kConstZero = 1,
  kConstOne = 2,
};

// Statically proves whether a Xenos pixel shader unconditionally exports a constant
// col0.w (0.0f or 1.0f) across all non-killed exit paths. Conservative: returns kUnknown
// for calls, loops, backward jumps, or any variable/conditional write to col0.w.
PixelAlphaKind AnalyzePixelShaderConstantAlpha(const uint32_t* ucode, uint32_t dwords);

// When a pixel shader exports provably constant col0.w and alpha test is enabled
// (ps_options.alpha_func != 7), evaluates the exact IEEE-754 comparison against
// sys_constants.alpha_ref.
//   - If always true: folds ps_options.alpha_func to 7 (kAlways, removing discard_fragment()
//     so Apple Silicon TBDR keeps Hardware HSR / Early-Z), updates pipeline.ps_options_hash,
//     sets always_kill_out = false, and returns true.
//   - If always false: sets always_kill_out = true and returns true.
//   - If alpha_kind == kUnknown or alpha_ref is NaN (for pass folding): returns false.
bool TryFoldConstantAlphaTest(DecodedDrawState& state, PixelAlphaKind alpha_kind,
                              bool& always_kill_out);

// Describes a simple passthrough 2D vertex shader (single 32_32_FLOAT vfetch -> o.pos.xy)
// whose 3 rectangle-list vertices can be inspected directly to prove full [-1, 1] coverage.
struct PassthroughRectVS {
  bool valid = false;
  uint8_t vfetch_slot = 0;
  uint8_t stride_dwords = 0;
  int32_t offset_dwords = 0;
};
PassthroughRectVS AnalyzePassthroughRectVS(const uint32_t* ucode, uint32_t dwords);

// Verifies from already-copied host vertex memory (patched fetch constants + vertex ring)
// that a 3-vertex kRectangleList using `vs` covers the entire [-1, 1] x [-1, 1] NDC square.
bool VerifyFullscreenRectCoverage(const PassthroughRectVS& vs, const uint32_t patched_fetch[192],
                                  const uint8_t* vertex_ring_base, uint64_t vertex_ring_size,
                                  const DecodedDrawState& state, uint32_t pass_w, uint32_t pass_h);

// Fast multi-level cache for DecodeDrawState() keyed by guest ConstantBlock::version.
class DrawStateCache {
 public:
  void Reset() {
    last_valid_ = false;
    for (auto& e : regs_cache_) e.valid = false;
    for (auto& e : fetch_cache_) e.valid = false;
    for (auto& e : opts_hash_cache_) e.valid = false;
  }

  // Returns a reference to the decoded state (valid until the next Decode() call on this cache).
  // `full_hit_out` is true when all shader options and register state matched the previous draw.
  const DecodedDrawState& Decode(const pgr4::gfx::DrawCall& draw, uint32_t render_width,
                                 uint32_t render_height, bool* full_hit_out = nullptr);

 private:
  struct RegsEntry {
    bool valid = false;
    uint64_t version = 0;
    uint8_t polygonal = 0;
    uint8_t reset_ena = 0;
    uint32_t reset_idx = 0;
    bool rasterization = false;
    bool depth_only_mode = false;
    bool empty_scissor = false;
    uint32_t color_mask_full = 0;
    bool depth_used = false;
    uint8_t color_targets = 0;
    uint8_t float10_targets = 0;
    uint8_t samples = 1;
    uint8_t alpha_to_coverage = 0;
    ColorAttachmentDesc color[4]{};
    MetalPixelFormat depth_format = MetalPixelFormat::kInvalid;
    MetalPixelFormat stencil_format = MetalPixelFormat::kInvalid;
    DepthStencilStateDesc depth_stencil{};
    DynamicDrawState dynamic{};
    pgr4::gfx::SystemConstants sys_constants{};
    pgr4::gfx::ShaderOptions vs_opts_base{};
    pgr4::gfx::ShaderOptions ps_opts_base{};
    bool color_format_valid = true;
  };

  struct FetchTexEntry {
    bool valid = false;
    uint64_t version = 0;
    pgr4::gfx::TextureKind texture_kind[32]{};
    uint8_t texture_signs[32]{};
  };

  struct OptsHashEntry {
    bool valid = false;
    uint64_t regs_ver = 0;
    uint64_t fetch_ver = 0;
    uint8_t flags = 0;  // bit 0: rect_list, bit 1: point_sprite, bit 2: ps_bound
    uint64_t vs_opts_hash = 0;
    uint64_t ps_opts_hash = 0;
  };

  static constexpr size_t kCacheSlots = 16;
  static constexpr size_t kOptsHashSlots = 64;
  RegsEntry regs_cache_[kCacheSlots]{};
  FetchTexEntry fetch_cache_[kCacheSlots]{};
  OptsHashEntry opts_hash_cache_[kOptsHashSlots]{};

  bool last_valid_ = false;
  uint64_t last_regs_ver_ = 0;
  uint64_t last_fetch_ver_ = 0;
  uint64_t last_vs_hash_ = 0;
  uint64_t last_ps_hash_ = 0;
  uint32_t last_prim_ = 0;
  pgr4::gfx::IndexFormat last_ifmt_ = pgr4::gfx::IndexFormat::kNone;
  bool last_reset_ena_ = false;
  uint32_t last_reset_idx_ = 0;
  DecodedDrawState current_{};
};

}  // namespace pgr4::metal
