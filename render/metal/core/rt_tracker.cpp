// Portable EDRAM render target tracker and tile-based render pass planner (Milestone 2).
#include "rt_tracker.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <unordered_set>

namespace pgr4::metal {

namespace {

using xenos::ColorRenderTargetFormat;
using xenos::CopySampleSelect;
using xenos::DepthRenderTargetFormat;
using xenos::ReadReg;
using xenos::ReadRegFloat;
using xenos::TextureFetch;
using xenos::TextureFormat;
namespace ri = xenos::reg_idx;

constexpr uint32_t kMaxSurfaceHeight = 2048u;
constexpr size_t kMaxEdramFills = 32u;

struct EdramGrid {
  uint32_t base_tile;
  uint32_t pitch_tiles;
  uint32_t dx;
  uint32_t dy;
};

EdramGrid GridOf(const SurfaceDesc& s) {
  const bool wide = !s.key.is_depth &&
                    xenos::IsColorRenderTargetFormat64bpp(
                        static_cast<ColorRenderTargetFormat>(s.last_guest_format));
  EdramGrid g{};
  g.base_tile = s.key.edram_base;
  g.dx = (s.key.samples >= 4u ? 2u : 1u) * (wide ? 2u : 1u);
  g.dy = s.key.samples >= 2u ? 2u : 1u;
  g.pitch_tiles = std::max(1u, (s.key.pitch * g.dx + 79u) / 80u);
  return g;
}

uint32_t GridEndTile(const EdramGrid& g, uint32_t rows) {
  return g.base_tile + ((rows * g.dy + 15u) / 16u) * g.pitch_tiles;
}

uint32_t StorageFormatOf(uint32_t guest_color_fmt) {
  return static_cast<uint32_t>(
      xenos::GetStorageColorFormat(static_cast<ColorRenderTargetFormat>(guest_color_fmt)));
}

// Guest D3D mapping from texture fetch format to copy destination format (pgr4-native).
TextureFormat ResolveDestFormatFromFetch(TextureFormat f) {
  switch (f) {
    case TextureFormat::k_2_10_10_10_AS_16_16_16_16:
      return TextureFormat::k_2_10_10_10;
    case TextureFormat::k_10_11_11_AS_16_16_16_16:
      return TextureFormat::k_10_11_11;
    case TextureFormat::k_11_11_10_AS_16_16_16_16:
      return TextureFormat::k_11_11_10;
    case TextureFormat::k_16_EXPAND:
      return TextureFormat::k_16_FLOAT;
    case TextureFormat::k_16_16_EXPAND:
      return TextureFormat::k_16_16_FLOAT;
    case TextureFormat::k_16_16_16_16_EXPAND:
      return TextureFormat::k_16_16_16_16_FLOAT;
    case TextureFormat::k_8_8_8_8_AS_16_16_16_16:
    case TextureFormat::k_8_8_8_8_GAMMA_EDRAM:
    case TextureFormat::k_8_8_8_8_A:
      return TextureFormat::k_8_8_8_8;
    default:
      return xenos::GetBaseFormat(f);
  }
}

void InferSizeFromRegs(const pgr4::gfx::ConstantBlock& regs, uint32_t fallback_w,
                       uint32_t fallback_h, uint32_t& out_w, uint32_t& out_h) {
  out_w = (fallback_w > 0 && fallback_w <= 16384u) ? fallback_w : 0u;
  out_h = (fallback_h > 0 && fallback_h <= kMaxSurfaceHeight) ? fallback_h : 0u;
  if (out_w > 0 && out_h > 0) return;

  xenos::PA_CL_VTE_CNTL vte{ReadReg(regs, ri::kPA_CL_VTE_CNTL)};
  if (out_w == 0 && vte.vport_x_scale_ena) {
    float xs = ReadRegFloat(regs, ri::kPA_CL_VPORT_XSCALE);
    float xo = ReadRegFloat(regs, ri::kPA_CL_VPORT_XOFFSET);
    float vp_right = std::fabs(xs) + xo;
    if (vp_right > 0.0f && vp_right <= 16384.0f) {
      out_w = uint32_t(std::ceil(vp_right));
    }
  }
  if (out_h == 0 && vte.vport_y_scale_ena) {
    float ys = ReadRegFloat(regs, ri::kPA_CL_VPORT_YSCALE);
    float yo = ReadRegFloat(regs, ri::kPA_CL_VPORT_YOFFSET);
    float vp_bottom = std::fabs(ys) + yo;
    if (vp_bottom > 0.0f && vp_bottom <= float(kMaxSurfaceHeight)) {
      out_h = uint32_t(std::ceil(vp_bottom));
    }
  }

  ScissorDesc sc = ComputeScissor(regs);
  if (out_w == 0 && sc.width > 0 && sc.x + sc.width <= 16384u && sc.width < 16000u) {
    out_w = sc.x + sc.width;
  }
  if (out_h == 0 && sc.height > 0 && sc.y + sc.height <= kMaxSurfaceHeight) {
    out_h = sc.y + sc.height;
  }
}

bool RectsOverlap(const Rect2D& a, const Rect2D& b) {
  if (a.empty() || b.empty()) return false;
  return a.x < b.x + b.width && b.x < a.x + a.width && a.y < b.y + b.height &&
         b.y < a.y + a.height;
}

bool RectContains(const Rect2D& outer, const Rect2D& inner) {
  return outer.x <= inner.x && outer.y <= inner.y &&
         outer.x + outer.width >= inner.x + inner.width &&
         outer.y + outer.height >= inner.y + inner.height;
}

bool TryMergeRects(const Rect2D& a, const Rect2D& b, Rect2D& out) {
  if (RectContains(a, b)) {
    out = a;
    return true;
  }
  if (RectContains(b, a)) {
    out = b;
    return true;
  }
  // Vertically adjacent or overlapping with identical horizontal span.
  if (a.x == b.x && a.width == b.width && a.y <= b.y + b.height && b.y <= a.y + a.height) {
    int32_t y0 = std::min(a.y, b.y);
    int32_t y1 = std::max(a.y + a.height, b.y + b.height);
    out = {a.x, y0, a.width, y1 - y0};
    return true;
  }
  // Horizontally adjacent or overlapping with identical vertical span.
  if (a.y == b.y && a.height == b.height && a.x <= b.x + b.width && b.x <= a.x + a.width) {
    int32_t x0 = std::min(a.x, b.x);
    int32_t x1 = std::max(a.x + a.width, b.x + b.width);
    out = {x0, a.y, x1 - x0, a.height};
    return true;
  }
  return false;
}

bool SamePartialClearValue(const PartialClearOp& a, const PartialClearOp& b) {
  if (a.surface != b.surface || a.is_depth != b.is_depth || a.clear_color != b.clear_color ||
      a.clear_depth != b.clear_depth || a.clear_stencil != b.clear_stencil) {
    return false;
  }
  if (a.clear_color && std::memcmp(a.rgba, b.rgba, sizeof(a.rgba)) != 0) return false;
  if (a.clear_depth && a.depth_value != b.depth_value) return false;
  if (a.clear_stencil && a.stencil_value != b.stencil_value) return false;
  return true;
}

}  // namespace

uint64_t SurfaceKey::Hash() const {
  uint64_t v = (uint64_t(is_depth) << 63) | (uint64_t(samples) << 58) |
               (uint64_t(edram_base & 0xFFFu) << 44) | (uint64_t(pitch & 0x3FFFu) << 28) |
               uint64_t(format);
  return HashBytes64(&v, sizeof(v));
}

void RenderTargetTracker::SetRenderDimensions(uint32_t render_width, uint32_t render_height) {
  render_width_ = std::max(render_width, 1u);
  render_height_ = std::max(render_height, 1u);
  for (SurfaceDesc& desc : surfaces_) {
    UpdateSurfaceHostMetrics(desc);
  }
}

void RenderTargetTracker::SetGraphics(const pgr4::gfx::GraphicsSettings& settings) {
  const pgr4::gfx::GraphicsSettings clean = SanitizeGraphicsSettings(settings);
  render_scale_ = clean.render_scale;
  msaa_override_ = clean.msaa;
  for (SurfaceDesc& desc : surfaces_) {
    UpdateSurfaceHostMetrics(desc);
  }
}

void RenderTargetTracker::UpdateSurfaceHostMetrics(SurfaceDesc& desc) const {
  desc.scaled =
      ShouldScaleSurface(desc.key.pitch, desc.width, desc.height, render_width_, render_height_);
  if (desc.scaled && render_scale_ != 1.0f) {
    desc.host_width = ScaleExtent(desc.width, render_scale_);
    desc.host_height = ScaleExtent(desc.height, render_scale_);
  } else {
    desc.host_width = desc.width;
    desc.host_height = desc.height;
  }
  desc.host_samples = ResolveHostSampleCount(desc.key.samples, desc.scaled, msaa_override_);
}

void RenderTargetTracker::SyncPassMetrics(RenderPassPlan& pass) const {
  uint32_t min_w = UINT32_MAX, min_h = UINT32_MAX;
  uint32_t min_hw = UINT32_MAX, min_hh = UINT32_MAX;
  uint32_t hs = pass.host_samples;
  bool any_scaled = false;
  auto visit = [&](SurfaceId sid) {
    if (sid == kInvalidSurface || sid >= surfaces_.size()) return;
    const SurfaceDesc& s = surfaces_[sid];
    min_w = std::min(min_w, s.width);
    min_h = std::min(min_h, s.height);
    min_hw = std::min(min_hw, s.host_width);
    min_hh = std::min(min_hh, s.host_height);
    hs = s.host_samples;
    if (s.scaled) any_scaled = true;
  };
  for (uint32_t i = 0; i < 4u; ++i) visit(pass.color[i].surface);
  visit(pass.depth.surface);
  if (min_w != UINT32_MAX) {
    pass.width = min_w;
    pass.height = min_h;
    pass.host_width = min_hw;
    pass.host_height = min_hh;
    pass.host_samples = std::max(hs, 1u);
    pass.scaled = any_scaled && (pass.host_width != pass.width || pass.host_height != pass.height);
    pass.scale_x = (pass.width > 0u && pass.host_width != pass.width)
                       ? (float(pass.host_width) / float(pass.width))
                       : 1.0f;
    pass.scale_y = (pass.height > 0u && pass.host_height != pass.height)
                       ? (float(pass.host_height) / float(pass.height))
                       : 1.0f;
  }
}

Rect2D RenderTargetTracker::ComputeHostSrcRect(const SurfaceDesc& src,
                                               const Rect2D& guest_rect) const {
  if (!src.scaled || (src.host_width == src.width && src.host_height == src.height)) {
    return guest_rect;
  }
  const int32_t x0 = ScaleEdge(guest_rect.x, src.host_width, src.width);
  const int32_t y0 = ScaleEdge(guest_rect.y, src.host_height, src.height);
  const int32_t x1 = ScaleEdge(guest_rect.x + guest_rect.width, src.host_width, src.width);
  const int32_t y1 = ScaleEdge(guest_rect.y + guest_rect.height, src.host_height, src.height);
  return {x0, y0, std::max(x1 - x0, 0), std::max(y1 - y0, 0)};
}

void RenderTargetTracker::Reset() {
  surfaces_.clear();
  surface_states_.clear();
  surface_map_.clear();
  edram_base_owner_.clear();
  edram_fills_.clear();
  fill_seq_ = 0;
  frame_ = {};
  has_active_pass_ = false;
  active_pass_ = {};
  active_pass_meta_ = {};
  active_pass_resolve_addrs_.clear();
  sampled_pages_.clear();
  pass_sampled_pages_.clear();
  pass_draw_meta_.clear();
  last_draw_valid_ = false;
}

void RenderTargetTracker::BeginFrame() {
  frame_ = {};
  has_active_pass_ = false;
  active_pass_ = {};
  active_pass_meta_ = {};
  active_pass_resolve_addrs_.clear();
  sampled_pages_.clear();
  pass_sampled_pages_.clear();
  pass_draw_meta_.clear();
  last_draw_valid_ = false;
  // Review Point 8: EDRAM surfaces do not carry live contents across frames (frames resolve
  // outputs into texture memory), so first use in a new frame uses kClear or kDontCare.
  for (SurfaceState& st : surface_states_) {
    st.has_valid_contents = false;
  }
}

SurfaceId RenderTargetTracker::GetOrCreateSurface(bool is_depth, uint32_t surface_info,
                                                  uint32_t rt_info, uint32_t width_hint,
                                                  uint32_t height_hint) {
  const uint32_t pitch = surface_info & 0x3FFFu;
  if (pitch == 0) return kInvalidSurface;
  const uint32_t samples = xenos::SurfaceSamples(surface_info);
  const uint32_t base = rt_info & 0xFFFu;

  MetalPixelFormat mfmt = MetalPixelFormat::kInvalid;
  uint32_t guest_fmt = 0;
  bool is_7e3 = false;
  bool wide = false;
  if (is_depth) {
    guest_fmt = (rt_info >> 16) & 1u;
    mfmt = DepthRTFormatToMetal(static_cast<DepthRenderTargetFormat>(guest_fmt));
  } else {
    guest_fmt = (rt_info >> 16) & 0xFu;
    auto cfmt = static_cast<ColorRenderTargetFormat>(guest_fmt);
    mfmt = ColorRTFormatToMetal(cfmt);
    is_7e3 = xenos::IsColorRenderTargetFormat7e3(cfmt);
    wide = xenos::IsColorRenderTargetFormat64bpp(cfmt);
  }
  if (mfmt == MetalPixelFormat::kInvalid) return kInvalidSurface;

  // Review Point 7: size surfaces to the drawn width/height (NOT the rest of EDRAM, and NEVER
  // clamping below height_hint by EdramRows because hooks undo Xbox 360 predicated tiling).
  // Preserve existing contents when a surface grows.
  (void)wide;
  const uint32_t want_w = (width_hint > 0) ? std::min(width_hint, pitch) : pitch;
  const uint32_t want_h =
      (height_hint > 0) ? std::clamp(height_hint, 1u, kMaxSurfaceHeight) : 0u;

  SurfaceKey key{is_depth, base, pitch, samples, mfmt};
  auto it = surface_map_.find(key);

  SurfaceId sid = kInvalidSurface;
  if (it != surface_map_.end()) {
    sid = it->second;
    SurfaceDesc& desc = surfaces_[sid];
    desc.last_guest_format = guest_fmt;
    desc.is_7e3 = is_7e3;
    if (width_hint > 0 && want_w > desc.width) {
      desc.width = want_w;
    }
    if (want_h > desc.height) {
      desc.height = want_h;
    }
    UpdateSurfaceHostMetrics(desc);
  } else {
    sid = static_cast<SurfaceId>(surfaces_.size());
    SurfaceDesc desc{};
    desc.id = sid;
    desc.key = key;
    desc.width = std::max(want_w, 1u);
    desc.height = (want_h > 0) ? want_h : std::min(pitch, render_height_);
    desc.last_guest_format = guest_fmt;
    desc.is_7e3 = is_7e3;
    UpdateSurfaceHostMetrics(desc);
    surfaces_.push_back(desc);
    SurfaceState st{};
    st.id = sid;
    surface_states_.push_back(st);
    surface_map_.emplace(key, sid);
  }

  // Detect EDRAM base-tile format/surface reuse (aliasing).
  auto owner_it = edram_base_owner_.find(base);
  if (owner_it != edram_base_owner_.end() && owner_it->second != sid) {
    const SurfaceDesc& prev = surfaces_[owner_it->second];
    if (prev.key.format != key.format || prev.key.is_depth != key.is_depth ||
        prev.key.samples != key.samples || prev.key.pitch != key.pitch) {
      ++surfaces_[sid].format_alias_count;
      ++frame_.stats.format_changes;
    }
  }
  edram_base_owner_[base] = sid;

  return sid;
}

void RenderTargetTracker::CloseActivePass() {
  last_draw_valid_ = false;
  if (!has_active_pass_) return;
  uint32_t pass_idx = static_cast<uint32_t>(frame_.passes.size());
  active_pass_.pass_index = pass_idx;
  frame_.passes.push_back(std::move(active_pass_));
  frame_.ops.push_back({FrameOp::Kind::kRenderPass, pass_idx});
  pass_sampled_pages_.resize(pass_idx + 1u);
  pass_sampled_pages_[pass_idx] = std::move(sampled_pages_);
  sampled_pages_.clear();
  pass_draw_meta_.resize(pass_idx + 1u);
  pass_draw_meta_[pass_idx] = active_pass_meta_;
  active_pass_meta_ = {};
  has_active_pass_ = false;
  active_pass_ = {};
  active_pass_resolve_addrs_.clear();
}

void RenderTargetTracker::RecordEdramFill(SurfaceId sid, const Rect2D& rect, const float rgba[4]) {
  const SurfaceDesc& s = surfaces_[sid];
  if (s.key.is_depth) return;
  const EdramGrid g = GridOf(s);
  uint32_t y0 = uint32_t(std::max(rect.y, 0));
  uint32_t y1 = uint32_t(std::min<int32_t>(rect.y + rect.height, int32_t(s.height)));
  if (y1 <= y0) return;

  EdramFill f{};
  f.seq = ++fill_seq_;
  f.base_tile = g.base_tile;
  f.pitch_tiles = g.pitch_tiles;
  f.first_tile = g.base_tile + (y0 * g.dy / 16u) * g.pitch_tiles;
  f.end_tile = GridEndTile(g, y1);
  f.storage_format = StorageFormatOf(s.last_guest_format);
  std::memcpy(f.color, rgba, sizeof(f.color));
  f.rect_pixels = rect;
  f.src_samples = s.key.samples;
  f.src_64bpp = xenos::IsColorRenderTargetFormat64bpp(
      static_cast<ColorRenderTargetFormat>(s.last_guest_format));

  // Drop older fills fully covered by this fill.
  edram_fills_.erase(std::remove_if(edram_fills_.begin(), edram_fills_.end(),
                                    [&](const EdramFill& o) {
                                      return o.first_tile >= f.first_tile &&
                                             o.end_tile <= f.end_tile;
                                    }),
                     edram_fills_.end());
  if (edram_fills_.size() >= kMaxEdramFills) {
    edram_fills_.erase(edram_fills_.begin());
  }
  edram_fills_.push_back(f);
  surface_states_[sid].fill_seq = fill_seq_;
}

void RenderTargetTracker::DropEdramFillsOver(SurfaceId sid, uint32_t rows) {
  if (edram_fills_.empty()) return;
  const SurfaceDesc& s = surfaces_[sid];
  const EdramGrid g = GridOf(s);
  const uint32_t begin = g.base_tile;
  const uint32_t end = GridEndTile(g, std::min(rows, s.height));
  edram_fills_.erase(std::remove_if(edram_fills_.begin(), edram_fills_.end(),
                                    [&](const EdramFill& f) {
                                      return f.first_tile < end && f.end_tile > begin;
                                    }),
                     edram_fills_.end());
}

void RenderTargetTracker::SyncEdramFills(SurfaceId sid) {
  SurfaceState& st = surface_states_[sid];
  const SurfaceDesc& s = surfaces_[sid];
  if (s.key.is_depth || st.fill_seq == fill_seq_) return;
  const uint64_t since = st.fill_seq;
  st.fill_seq = fill_seq_;

  const EdramGrid g = GridOf(s);
  const uint32_t end_tile = GridEndTile(g, s.height);
  const uint32_t storage_fmt = StorageFormatOf(s.last_guest_format);

  for (const EdramFill& f : edram_fills_) {
    if (f.seq <= since || f.first_tile >= end_tile || f.end_tile <= g.base_tile) continue;
    if (f.storage_format != storage_fmt) continue;

    // Map overlapping tile range to pixel rows on this surface.
    uint32_t ov_first = std::max(f.first_tile, g.base_tile);
    uint32_t ov_end = std::min(f.end_tile, end_tile);
    if (ov_end <= ov_first) continue;

    uint32_t tile_row_start = (ov_first - g.base_tile) / g.pitch_tiles;
    uint32_t tile_row_end = (ov_end - g.base_tile + g.pitch_tiles - 1u) / g.pitch_tiles;
    uint32_t px_y0 = (tile_row_start * 16u) / g.dy;
    uint32_t px_y1 = std::min((tile_row_end * 16u) / g.dy, s.height);
    if (px_y1 <= px_y0) continue;

    Rect2D mapped{0, int32_t(px_y0), int32_t(s.width), int32_t(px_y1 - px_y0)};
    if (mapped.covers(s.width, s.height)) {
      st.pending.has_color = true;
      std::memcpy(st.pending.rgba, f.color, sizeof(st.pending.rgba));
      st.pending.partials.clear();
    } else {
      PartialClearOp pop{};
      pop.surface = sid;
      pop.is_depth = false;
      pop.clear_color = true;
      std::memcpy(pop.rgba, f.color, sizeof(pop.rgba));
      pop.rect = mapped;
      st.pending.partials.push_back(pop);
    }
    ++frame_.stats.edram_fills_propagated;
  }
}

void RenderTargetTracker::DeferClearOnSurface(SurfaceId sid, bool is_depth, bool clear_color,
                                              bool clear_depth, bool clear_stencil,
                                              const float rgba[4], float depth_val,
                                              uint8_t stencil_val, const Rect2D& rect) {
  last_draw_valid_ = false;
  const SurfaceDesc& desc = surfaces_[sid];
  SurfaceState& st = surface_states_[sid];
  const bool whole = rect.empty() || rect.covers(desc.width, desc.height);

  // If this surface is currently open in an active pass that ALREADY has commands,
  // check whether we can handle the clear in-pass without spilling color attachments to RAM.
  if (has_active_pass_) {
    bool in_active = false;
    bool has_active_color = false;
    for (uint32_t i = 0; i < 4u; ++i) {
      if (active_pass_.color[i].surface != kInvalidSurface) has_active_color = true;
      if (!is_depth && active_pass_.color[i].surface == sid) in_active = true;
    }
    if (is_depth && active_pass_.depth.surface == sid) in_active = true;
    if (in_active) {
      if (whole && active_pass_.commands.empty()) {
        // Active pass has no draws yet: fold directly into active pass load action!
        if (!is_depth && clear_color) {
          for (uint32_t i = 0; i < 4u; ++i) {
            if (active_pass_.color[i].surface == sid) {
              active_pass_.color[i].load_action = LoadAction::kClear;
              std::memcpy(active_pass_.color[i].clear_color, rgba, 16);
              ++frame_.stats.clears_merged_into_load;
            }
          }
          RecordEdramFill(sid, {0, 0, int32_t(desc.width), int32_t(desc.height)}, rgba);
          return;
        }
        if (is_depth) {
          if (clear_depth) {
            active_pass_.depth.depth_load_action = LoadAction::kClear;
            active_pass_.depth.clear_depth = std::clamp(depth_val, 0.0f, 1.0f);
            ++frame_.stats.clears_merged_into_load;
          }
          if (clear_stencil) {
            active_pass_.depth.stencil_load_action = LoadAction::kClear;
            active_pass_.depth.clear_stencil = stencil_val;
            ++frame_.stats.clears_merged_into_load;
          }
          DropEdramFillsOver(sid, desc.height);
          return;
        }
      }
      // Mid-pass depth-only clear while a color attachment is open: keep the color target in
      // on-chip tile memory by emitting an in-pass depth/stencil clear quad instead of splitting
      // the pass (saves a full color store + load round-trip on TBDR GPUs!).
      // A depth surface larger than the pass is cleared by its own load action instead.
      if (!whole || (is_depth && has_active_color && desc.width <= active_pass_.width &&
                     desc.height <= active_pass_.height)) {
        PartialClearOp pop{};
        pop.surface = sid;
        pop.is_depth = is_depth;
        pop.clear_color = clear_color;
        pop.clear_depth = clear_depth;
        pop.clear_stencil = clear_stencil;
        std::memcpy(pop.rgba, rgba, sizeof(pop.rgba));
        pop.depth_value = std::clamp(depth_val, 0.0f, 1.0f);
        pop.stencil_value = stencil_val;
        pop.rect = whole ? Rect2D{0, 0, int32_t(active_pass_.width), int32_t(active_pass_.height)}
                         : rect;
        // Drop any immediately preceding in-pass partial clear on the same surface that is
        // completely overwritten by this clear (no draws in between).
        while (!active_pass_.commands.empty() &&
               active_pass_.commands.back().kind == PassCommand::Kind::kPartialClear) {
          const PartialClearOp& prev = active_pass_.commands.back().partial_clear;
          if (prev.surface == pop.surface && prev.is_depth == pop.is_depth &&
              (!prev.clear_color || pop.clear_color) &&
              (!prev.clear_depth || pop.clear_depth) &&
              (!prev.clear_stencil || pop.clear_stencil) &&
              RectContains(pop.rect, prev.rect)) {
            active_pass_.commands.pop_back();
            ++frame_.stats.clears_dropped_overwritten;
          } else {
            break;
          }
        }
        PassCommand cmd{};
        cmd.kind = PassCommand::Kind::kPartialClear;
        cmd.partial_clear = pop;
        active_pass_.commands.push_back(cmd);
        if (!is_depth && clear_color) RecordEdramFill(sid, pop.rect, rgba);
        if (is_depth) DropEdramFillsOver(sid, uint32_t(pop.rect.y + pop.rect.height));
        return;
      }
      CloseActivePass();
    }
  }

  auto promote_whole = [&](bool cc, bool cd, bool cs, const float col[4], float dv, uint8_t sv) {
    if (!is_depth && cc) {
      if (st.pending.has_color) ++frame_.stats.clears_dropped_overwritten;
      st.pending.has_color = true;
      std::memcpy(st.pending.rgba, col, sizeof(st.pending.rgba));
      st.pending.partials.clear();
      RecordEdramFill(sid, {0, 0, int32_t(desc.width), int32_t(desc.height)}, col);
    }
    if (is_depth) {
      if (cd) {
        if (st.pending.has_depth) ++frame_.stats.clears_dropped_overwritten;
        st.pending.has_depth = true;
        st.pending.depth_value = std::clamp(dv, 0.0f, 1.0f);
      }
      if (cs) {
        if (st.pending.has_stencil) ++frame_.stats.clears_dropped_overwritten;
        st.pending.has_stencil = true;
        st.pending.stencil_value = sv;
      }
      for (PartialClearOp& o : st.pending.partials) {
        o.clear_depth &= !cd;
        o.clear_stencil &= !cs;
      }
      std::erase_if(st.pending.partials, [](const PartialClearOp& o) {
        return !o.clear_depth && !o.clear_stencil;
      });
      DropEdramFillsOver(sid, desc.height);
    }
  };

  if (whole) {
    promote_whole(clear_color, clear_depth, clear_stencil, rgba, depth_val, stencil_val);
  } else {
    // If a pending whole-surface clear already sets the exact same value(s) on this surface
    // (e.g. a brand-new surface grew from the top band to full height as the bottom band arrived),
    // the partial clear is completely redundant and can be dropped without emitting a quad,
    // unless a newer rectangle changed some of those pixels.
    const bool untouched =
        std::none_of(st.pending.partials.begin(), st.pending.partials.end(),
                     [&](const PartialClearOp& o) { return RectsOverlap(o.rect, rect); });
    const float clamped_dv = std::clamp(depth_val, 0.0f, 1.0f);
    if (untouched && !is_depth && clear_color && st.pending.has_color &&
        std::memcmp(st.pending.rgba, rgba, 16) == 0) {
      RecordEdramFill(sid, rect, rgba);
      ++frame_.stats.clears_dropped_overwritten;
      return;
    }
    if (untouched && is_depth && (!clear_depth || (st.pending.has_depth &&
                                      std::memcmp(&st.pending.depth_value, &clamped_dv, 4) == 0)) &&
        (!clear_stencil ||
         (st.pending.has_stencil && st.pending.stencil_value == stencil_val))) {
      DropEdramFillsOver(sid, uint32_t(rect.y + rect.height));
      ++frame_.stats.clears_dropped_overwritten;
      return;
    }

    PartialClearOp pop{};
    pop.surface = sid;
    pop.is_depth = is_depth;
    pop.clear_color = clear_color;
    pop.clear_depth = clear_depth;
    pop.clear_stencil = clear_stencil;
    std::memcpy(pop.rgba, rgba, sizeof(pop.rgba));
    pop.depth_value = clamped_dv;
    pop.stencil_value = stencil_val;
    pop.rect = rect;

    // Coalesce adjacent/overlapping pending partial clears with identical values, and drop any
    // older partial clears fully covered by `pop` (exact for tiled band clears like 480 + 240!).
    bool merged_any = true;
    while (merged_any) {
      merged_any = false;
      for (size_t i = 0; i < st.pending.partials.size(); ++i) {
        const PartialClearOp& o = st.pending.partials[i];
        Rect2D combined{};
        // The merged rectangle is drawn last, so nothing newer may overlap the older one.
        const bool newest = std::none_of(
            st.pending.partials.begin() + static_cast<ptrdiff_t>(i) + 1, st.pending.partials.end(),
            [&](const PartialClearOp& n) { return RectsOverlap(n.rect, o.rect); });
        if (newest && SamePartialClearValue(o, pop) && TryMergeRects(o.rect, pop.rect, combined)) {
          pop.rect = combined;
          st.pending.partials.erase(st.pending.partials.begin() + static_cast<ptrdiff_t>(i));
          merged_any = true;
          break;
        }
        if (o.is_depth == pop.is_depth && o.clear_color == pop.clear_color &&
            o.clear_depth == pop.clear_depth && o.clear_stencil == pop.clear_stencil &&
            RectContains(pop.rect, o.rect)) {
          st.pending.partials.erase(st.pending.partials.begin() + static_cast<ptrdiff_t>(i));
          ++frame_.stats.clears_dropped_overwritten;
          merged_any = true;
          break;
        }
      }
    }

    if (pop.rect.covers(desc.width, desc.height)) {
      promote_whole(pop.clear_color, pop.clear_depth, pop.clear_stencil, pop.rgba, pop.depth_value,
                    pop.stencil_value);
    } else {
      st.pending.partials.push_back(pop);
      if (!is_depth && clear_color) RecordEdramFill(sid, pop.rect, rgba);
      if (is_depth) DropEdramFillsOver(sid, uint32_t(pop.rect.y + pop.rect.height));
    }
  }
}

void RenderTargetTracker::RecordClear(const pgr4::gfx::ClearCall& clear) {
  ++frame_.stats.clears_recorded;
  const pgr4::gfx::ConstantBlock& regs = clear.state.regs;
  const uint32_t surface_info = ReadReg(regs, ri::kRB_SURFACE_INFO);
  const Rect2D rect{clear.x, clear.y, clear.width, clear.height};
  const uint32_t rect_right = (!rect.empty()) ? uint32_t(std::max(rect.x + rect.width, 0)) : 0u;
  const uint32_t rect_bottom = (!rect.empty()) ? uint32_t(std::max(rect.y + rect.height, 0)) : 0u;
  uint32_t width_hint = 0, height_hint = 0;
  InferSizeFromRegs(regs, rect_right, rect_bottom, width_hint, height_hint);

  if (clear.color_mask) {
    for (uint32_t i = 0; i < 4u; ++i) {
      if (!(clear.color_mask & (1u << i))) continue;
      uint32_t ci = ReadReg(regs, ri::kColorInfoRegs[i]);
      SurfaceId sid = GetOrCreateSurface(false, surface_info, ci, width_hint, height_hint);
      if (sid != kInvalidSurface) {
        DeferClearOnSurface(sid, false, true, false, false, clear.rgba, 0.0f, 0, rect);
      }
    }
  }

  if (clear.depth || clear.stencil) {
    uint32_t di = ReadReg(regs, ri::kRB_DEPTH_INFO);
    SurfaceId sid = GetOrCreateSurface(true, surface_info, di, width_hint, height_hint);
    if (sid != kInvalidSurface) {
      DeferClearOnSurface(sid, true, false, clear.depth, clear.stencil, clear.rgba,
                          clear.depth_value, uint8_t(clear.stencil_value & 0xFFu), rect);
    }
  }
}

void RenderTargetTracker::ApplyPendingClearsToPass(RenderPassPlan& pass, SurfaceId sid,
                                                   bool is_depth) {
  if (!is_depth) SyncEdramFills(sid);
  SurfaceState& st = surface_states_[sid];

  if (!is_depth) {
    for (uint32_t i = 0; i < 4u; ++i) {
      if (pass.color[i].surface != sid) continue;
      if (st.pending.has_color) {
        pass.color[i].load_action = LoadAction::kClear;
        std::memcpy(pass.color[i].clear_color, st.pending.rgba, 16);
        st.pending.has_color = false;
        ++frame_.stats.clears_merged_into_load;
      } else {
        pass.color[i].load_action =
            st.has_valid_contents ? LoadAction::kLoad : LoadAction::kDontCare;
      }
      pass.color[i].store_action = StoreAction::kStore;
    }
  } else {
    if (st.pending.has_depth) {
      pass.depth.depth_load_action = LoadAction::kClear;
      pass.depth.clear_depth = st.pending.depth_value;
      st.pending.has_depth = false;
      ++frame_.stats.clears_merged_into_load;
    } else {
      pass.depth.depth_load_action =
          st.has_valid_contents ? LoadAction::kLoad : LoadAction::kDontCare;
    }
    if (st.pending.has_stencil) {
      pass.depth.stencil_load_action = LoadAction::kClear;
      pass.depth.clear_stencil = st.pending.stencil_value;
      st.pending.has_stencil = false;
      ++frame_.stats.clears_merged_into_load;
    } else {
      pass.depth.stencil_load_action =
          st.has_valid_contents ? LoadAction::kLoad : LoadAction::kDontCare;
    }
    pass.depth.depth_store_action = StoreAction::kStore;
    pass.depth.stencil_store_action = StoreAction::kStore;
  }

  for (const PartialClearOp& pop : st.pending.partials) {
    PassCommand cmd{};
    cmd.kind = PassCommand::Kind::kPartialClear;
    cmd.partial_clear = pop;
    pass.commands.push_back(cmd);
  }
  st.pending.partials.clear();
  st.has_valid_contents = true;
}

void RenderTargetTracker::BindAttachmentToPass(RenderPassPlan& pass, uint32_t slot, SurfaceId sid) {
  pass.color[slot].surface = sid;
  ApplyPendingClearsToPass(pass, sid, false);
}

void RenderTargetTracker::BindDepthToPass(RenderPassPlan& pass, SurfaceId sid) {
  pass.depth.surface = sid;
  ApplyPendingClearsToPass(pass, sid, true);
}

bool RenderTargetTracker::CanMergeDrawIntoActivePass(const SurfaceId color_ids[4],
                                                     uint32_t color_mask, SurfaceId depth_id,
                                                     uint32_t samples, uint32_t host_samples,
                                                     uint32_t width, uint32_t height) const {
  if (!has_active_pass_) return false;
  if (active_pass_.samples != samples || active_pass_.host_samples != host_samples) return false;

  // Depth compatibility: either same depth surface, or draw does not use depth,
  // or pass didn't bind depth yet and has same dimensions.
  if (depth_id != kInvalidSurface) {
    if (active_pass_.depth.surface != kInvalidSurface && active_pass_.depth.surface != depth_id) {
      return false;
    }
    if (active_pass_.depth.surface == kInvalidSurface &&
        (surfaces_[depth_id].width != active_pass_.width ||
         surfaces_[depth_id].height != active_pass_.height ||
         surfaces_[depth_id].host_width != active_pass_.host_width ||
         surfaces_[depth_id].host_height != active_pass_.host_height ||
         surfaces_[depth_id].host_samples != active_pass_.host_samples)) {
      return false;
    }
    // Don't attach a brand-new cleared depth buffer mid-pass if draws already ran without it
    // (we can attach it only if it has no partial clears that must precede earlier draws).
    if (active_pass_.depth.surface == kInvalidSurface &&
        !surface_states_[depth_id].pending.partials.empty()) {
      return false;
    }
  }

  for (uint32_t i = 0; i < 4u; ++i) {
    if (!(color_mask & (1u << i))) continue;
    SurfaceId sid = color_ids[i];
    if (active_pass_.color[i].surface != kInvalidSurface) {
      if (active_pass_.color[i].surface != sid) return false;
      // If a pending clear arrived on this surface since pass start, cannot merge.
      if (surface_states_[sid].pending.has_color ||
          !surface_states_[sid].pending.partials.empty()) {
        return false;
      }
    } else {
      // Newly added RT slot mid-pass must match pass dimensions and have no partial clears.
      if (surfaces_[sid].width != active_pass_.width ||
          surfaces_[sid].height != active_pass_.height ||
          surfaces_[sid].host_width != active_pass_.host_width ||
          surfaces_[sid].host_height != active_pass_.host_height ||
          surfaces_[sid].host_samples != active_pass_.host_samples) {
        return false;
      }
      if (!surface_states_[sid].pending.partials.empty()) return false;
    }
  }

  (void)width;
  (void)height;
  return true;
}

void RenderTargetTracker::StartPassForDraw(const SurfaceId color_ids[4], uint32_t color_mask,
                                           SurfaceId depth_id, uint32_t samples,
                                           uint32_t host_samples, uint32_t width, uint32_t height) {
  active_pass_ = {};
  active_pass_meta_ = {};
  active_pass_.samples = samples;
  active_pass_.host_samples = host_samples;
  active_pass_.width = width;
  active_pass_.height = height;
  active_pass_.commands.reserve(128);
  has_active_pass_ = true;

  for (uint32_t i = 0; i < 4u; ++i) {
    if (color_mask & (1u << i)) {
      BindAttachmentToPass(active_pass_, i, color_ids[i]);
    }
  }
  if (depth_id != kInvalidSurface) {
    BindDepthToPass(active_pass_, depth_id);
  }
  SyncPassMetrics(active_pass_);
}

void RenderTargetTracker::NoteSampledTextures(const pgr4::gfx::ConstantBlock& fetch,
                                              uint32_t slots) {
  if ((active_pass_.host_samples <= 1u && !opt_direct_resolve_) || !fetch.data) return;
  if (sampled_pages_.empty()) {
    sampled_pages_.resize((1u << 17) / 64u);
  } else if (fetch.version != 0 && fetch.version == last_sampled_fetch_ver_ &&
             slots == last_sampled_slots_) {
    return;
  }
  last_sampled_fetch_ver_ = fetch.version;
  last_sampled_slots_ = slots;
  for (; slots; slots &= slots - 1u) {
    TextureFetch tf{};
    std::memcpy(&tf, fetch.data + uint32_t(std::countr_zero(slots)) * 6u, sizeof(tf));
    if (static_cast<xenos::FetchConstantType>(tf.type) != xenos::FetchConstantType::kTexture) {
      continue;
    }
    for (uint32_t page : {uint32_t(tf.base_address), uint32_t(tf.mip_address)}) {
      page &= 0x1FFFFu;
      sampled_pages_[page / 64u] |= uint64_t(1) << (page % 64u);
    }
  }
}

bool RenderTargetTracker::Samples(const std::vector<uint64_t>& pages, const ResolveDestDesc& dest) {
  if (pages.empty()) return false;
  for (uint32_t page : {uint32_t(dest.texture_key.base_page), uint32_t(dest.texture_key.mip_page),
                        dest.guest_address >> 12}) {
    page &= 0x1FFFFu;
    if (page && (pages[page / 64u] >> (page % 64u) & 1u)) return true;
  }
  return false;
}

bool RenderTargetTracker::DrawSamplesUnflushedResolve(const pgr4::gfx::DrawCall& draw) const {
  if (active_pass_resolve_addrs_.empty() || !draw.state.fetch.data) return false;
  for (uint32_t slot = 0; slot < 32u; ++slot) {
    TextureFetch tf{};
    std::memcpy(&tf, draw.state.fetch.data + slot * 6u, sizeof(tf));
    if (static_cast<xenos::FetchConstantType>(tf.type) != xenos::FetchConstantType::kTexture) {
      continue;
    }
    uint32_t base_addr = (tf.base_address & 0x1FFFFu) << 12;
    uint32_t mip_addr = (tf.mip_address & 0x1FFFFu) << 12;
    for (uint32_t addr : active_pass_resolve_addrs_) {
      if (addr != 0 && (addr == base_addr || addr == mip_addr)) return true;
    }
  }
  return false;
}

uint32_t RenderTargetTracker::RecordDraw(const pgr4::gfx::DrawCall& draw, uint32_t draw_index,
                                         uint32_t ps_color_exports, uint32_t texture_slots,
                                         const DrawPassHints& hints) {
  const pgr4::gfx::ConstantBlock& regs = draw.state.regs;
  const auto prim = static_cast<xenos::PrimitiveType>(draw.primitive);
  const bool polygonal = IsPrimitivePolygonal(prim);
  const bool has_ps = (draw.ps.hash != 0);

  // Fast consecutive-draw path: when regs.version, ps_color_exports, has_ps, and polygonal match
  // the immediately preceding draw and the pass is already open with no unflushed tile resolves,
  // skip all register decoding and surface map lookups!
  if (last_draw_valid_ && regs.version != 0 && regs.version == last_draw_regs_ver_ &&
      ps_color_exports == last_draw_ps_exports_ && has_ps == last_draw_ps_bound_ &&
      polygonal == last_draw_polygonal_ && draw.count > 0 && draw.vs.hash != 0 &&
      has_active_pass_ && active_pass_resolve_addrs_.empty()) {
    NoteSampledTextures(draw.state.fetch, texture_slots);
    if (hints.valid && hints.reads_dst_alpha) active_pass_meta_.any_reads_dst_alpha = true;
    PassCommand cmd{};
    cmd.kind = PassCommand::Kind::kDraw;
    cmd.draw_index = draw_index;
    active_pass_.commands.push_back(cmd);
    if (!edram_fills_.empty()) {
      for (uint32_t i = 0; i < 4u; ++i) {
        if (last_draw_color_ids_[i] != kInvalidSurface) {
          DropEdramFillsOver(last_draw_color_ids_[i], last_draw_height_hint_);
        }
      }
      if (last_draw_depth_id_ != kInvalidSurface) {
        DropEdramFillsOver(last_draw_depth_id_, last_draw_height_hint_);
      }
    }
    ++frame_.stats.draws_recorded;
    return draw_index;
  }

  if (draw.count == 0 || draw.vs.hash == 0 || !IsRasterizationPotentiallyDone(regs, polygonal)) {
    ++frame_.stats.draws_skipped;
    return UINT32_MAX;
  }

  // Review Point 11: empty scissor skips the draw.
  const ScissorDesc scissor = ComputeScissor(regs);
  if (scissor.width == 0 || scissor.height == 0) {
    ++frame_.stats.draws_skipped;
    return UINT32_MAX;
  }

  const xenos::RB_DEPTHCONTROL dc = GetNormalizedDepthControl(regs);
  const xenos::RB_MODECONTROL mode{ReadReg(regs, ri::kRB_MODECONTROL)};
  const bool depth_only_mode =
      static_cast<xenos::EDRAMMode>(mode.edram_mode) == xenos::EDRAMMode::kDepthOnly;
  const bool ps_bound = has_ps && !depth_only_mode;
  const uint32_t color_mask_nibbles =
      ps_bound ? GetNormalizedColorMask(regs, ps_color_exports) : 0u;
  const bool depth_used = dc.z_enable || dc.stencil_enable;

  uint32_t color_rt_bits = 0;
  for (uint32_t i = 0; i < 4u; ++i) {
    if ((color_mask_nibbles >> (4u * i)) & 0xFu) color_rt_bits |= 1u << i;
  }
  if (!color_rt_bits && !depth_used) {
    ++frame_.stats.draws_skipped;
    return UINT32_MAX;
  }

  // If this draw samples a texture produced by a tile-folded resolve in the active pass,
  // end that pass first so the resolve finishes before sampling.
  if (has_active_pass_ && DrawSamplesUnflushedResolve(draw)) {
    CloseActivePass();
  }

  const uint32_t surface_info = ReadReg(regs, ri::kRB_SURFACE_INFO);
  const uint32_t samples = xenos::SurfaceSamples(surface_info);
  uint32_t width_hint = 0, height_hint = 0;
  InferSizeFromRegs(regs, 0u, 0u, width_hint, height_hint);

  SurfaceId color_ids[4] = {kInvalidSurface, kInvalidSurface, kInvalidSurface, kInvalidSurface};
  uint32_t pass_w = UINT32_MAX, pass_h = UINT32_MAX;
  uint32_t pass_host_samples = samples;
  for (uint32_t i = 0; i < 4u; ++i) {
    if (!(color_rt_bits & (1u << i))) continue;
    uint32_t ci = ReadReg(regs, ri::kColorInfoRegs[i]);
    color_ids[i] = GetOrCreateSurface(false, surface_info, ci, width_hint, height_hint);
    if (color_ids[i] == kInvalidSurface) {
      ++frame_.stats.draws_skipped;
      return UINT32_MAX;
    }
    pass_w = std::min(pass_w, surfaces_[color_ids[i]].width);
    pass_h = std::min(pass_h, surfaces_[color_ids[i]].height);
    pass_host_samples = surfaces_[color_ids[i]].host_samples;
  }

  SurfaceId depth_id = kInvalidSurface;
  if (depth_used) {
    uint32_t di = ReadReg(regs, ri::kRB_DEPTH_INFO);
    depth_id = GetOrCreateSurface(true, surface_info, di, width_hint, height_hint);
    if (depth_id == kInvalidSurface) {
      ++frame_.stats.draws_skipped;
      return UINT32_MAX;
    }
    pass_w = std::min(pass_w, surfaces_[depth_id].width);
    pass_h = std::min(pass_h, surfaces_[depth_id].height);
    pass_host_samples = surfaces_[depth_id].host_samples;
  }

  if (CanMergeDrawIntoActivePass(color_ids, color_rt_bits, depth_id, samples, pass_host_samples,
                                 pass_w, pass_h)) {
    for (uint32_t i = 0; i < 4u; ++i) {
      if ((color_rt_bits & (1u << i)) && active_pass_.color[i].surface == kInvalidSurface) {
        BindAttachmentToPass(active_pass_, i, color_ids[i]);
      }
    }
    if (depth_id != kInvalidSurface && active_pass_.depth.surface == kInvalidSurface) {
      BindDepthToPass(active_pass_, depth_id);
    }
    SyncPassMetrics(active_pass_);
  } else {
    CloseActivePass();
    StartPassForDraw(color_ids, color_rt_bits, depth_id, samples, pass_host_samples, pass_w,
                     pass_h);
  }

  NoteSampledTextures(draw.state.fetch, texture_slots);
  if (hints.valid) {
    if (active_pass_.commands.empty()) {
      active_pass_meta_.first_cmd_full_rgba = hints.full_rgba_overwrite;
      active_pass_meta_.first_cmd_full_rgb = hints.full_rgb_overwrite;
    }
    if (hints.reads_dst_alpha) active_pass_meta_.any_reads_dst_alpha = true;
  }
  PassCommand cmd{};
  cmd.kind = PassCommand::Kind::kDraw;
  cmd.draw_index = draw_index;
  active_pass_.commands.push_back(cmd);

  if (!edram_fills_.empty()) {
    for (uint32_t i = 0; i < 4u; ++i) {
      if (color_ids[i] != kInvalidSurface) DropEdramFillsOver(color_ids[i], height_hint);
    }
    if (depth_id != kInvalidSurface) DropEdramFillsOver(depth_id, height_hint);
  }

  if (regs.version != 0) {
    last_draw_valid_ = true;
    last_draw_regs_ver_ = regs.version;
    last_draw_ps_exports_ = ps_color_exports;
    last_draw_ps_bound_ = has_ps;
    last_draw_polygonal_ = polygonal;
    for (uint32_t i = 0; i < 4u; ++i) last_draw_color_ids_[i] = color_ids[i];
    last_draw_depth_id_ = depth_id;
    last_draw_height_hint_ = height_hint;
  }

  ++frame_.stats.draws_recorded;
  return draw_index;
}

inline bool FormatSupportsRbSwizzle(MetalPixelFormat fmt) {
  switch (fmt) {
    case MetalPixelFormat::kRGBA8Unorm:
    case MetalPixelFormat::kBGRA8Unorm:
    case MetalPixelFormat::kRGB10A2Unorm:
    case MetalPixelFormat::kRGBA16Float:
    case MetalPixelFormat::kRGBA16Unorm:
    case MetalPixelFormat::kRGBA32Float:
      return true;
    default:
      return false;
  }
}

bool RenderTargetTracker::MaySwizzle(const ResolveDestDesc& dest) const {
  if (!opt_swizzle_resolve_ || !FormatSupportsRbSwizzle(dest.metal_format)) return false;
  const TextureKey& k = dest.texture_key;
  if (dest.dst_level != 0u || dest.dst_slice != 0u || k.mip_levels() > 1u || k.array_size() > 1u ||
      k.dimension == xenos::DataDimension::kCube) {
    return false;
  }
  const uint32_t page = (k.base_page ? k.base_page : dest.guest_address >> 12) & 0x1FFFFu;
  return page != (last_front_page_ & 0x1FFFFu) && page != (older_front_page_ & 0x1FFFFu);
}

bool RenderTargetTracker::CanFoldTileResolve(const RenderPassPlan& pass, uint32_t source_slot,
                                             bool is_depth, SurfaceId src_sid,
                                             const ResolveDestDesc& dest, const Rect2D& src_rect,
                                             const Rect2D& host_src_rect,
                                             CopySampleSelect sample_select, int32_t exp_bias,
                                             bool swap_rb) const {
  if (pass.host_samples <= 1u) return false;  // Tile MSAA resolve requires host MSAA > 1x.
  if (exp_bias != 0) return false;
  if (swap_rb && (is_depth || !MaySwizzle(dest))) return false;
  if (src_rect.x != 0 || src_rect.y != 0) return false;
  if (dest.dst_x != 0 || dest.dst_y != 0) return false;
  if (uint32_t(src_rect.width) != pass.width || uint32_t(src_rect.height) != pass.height) {
    return false;
  }
  if (dest.width != pass.width || dest.height != pass.height) return false;
  if (host_src_rect.x != 0 || host_src_rect.y != 0 ||
      uint32_t(host_src_rect.width) != pass.host_width ||
      uint32_t(host_src_rect.height) != pass.host_height) {
    return false;
  }
  if (dest.host_dst_x != 0 || dest.host_dst_y != 0 || dest.host_width != pass.host_width ||
      dest.host_height != pass.host_height) {
    return false;
  }

  const SurfaceDesc& src = surfaces_[src_sid];
  if (is_depth) {
    if (pass.depth.surface != src_sid || pass.depth.has_tile_resolve) return false;
    // Metal supports MTLStoreActionMultisampleResolve for Depth32Float -> R32Float/Depth32Float
    // ONLY when destination is a depth texture with matching pixel format; guest depth resolves
    // into k_24_8 / k_24_8_FLOAT (sampled as R32Float) or k_8_8_8_8 (packed 24+8) need compute!
    return dest.metal_format == src.key.format;
  }

  if (source_slot >= 4u) return false;
  if (pass.color[source_slot].surface != src_sid || pass.color[source_slot].has_tile_resolve) {
    return false;
  }
  // With ShaderOptions::float10_targets clamping 7e3 outputs in the pixel shader, RGBA16F MSAA
  // targets already hold valid [0, 31.875] samples and can fold directly into hardware tile
  // resolve when the destination format matches (e.g. RGBA16F -> RGBA16F, exp_bias == 0).
  if (dest.metal_format != src.key.format) return false;
  // Require full-sample average matching Metal's hardware MSAA box filter.
  const bool full_avg = (pass.host_samples == 2u && sample_select == CopySampleSelect::k01) ||
                        (pass.host_samples == 4u && sample_select == CopySampleSelect::k0123);
  return full_avg;
}

void RenderTargetTracker::MaterializePendingClearsForRead(SurfaceId sid, bool is_depth,
                                                          const Rect2D& read_rect) {
  if (!is_depth) SyncEdramFills(sid);
  SurfaceState& st = surface_states_[sid];
  bool overlaps_partial = false;
  for (const PartialClearOp& pop : st.pending.partials) {
    if (read_rect.empty() || RectsOverlap(pop.rect, read_rect)) {
      overlaps_partial = true;
      break;
    }
  }
  const bool has_pending =
      (!is_depth && (st.pending.has_color || overlaps_partial)) ||
      (is_depth && (st.pending.has_depth || st.pending.has_stencil || overlaps_partial));
  if (!has_pending) return;

  CloseActivePass();
  const SurfaceDesc& desc = surfaces_[sid];
  active_pass_ = {};
  active_pass_.samples = desc.key.samples;
  active_pass_.host_samples = desc.host_samples;
  active_pass_.width = desc.width;
  active_pass_.height = desc.height;
  has_active_pass_ = true;
  if (is_depth) {
    BindDepthToPass(active_pass_, sid);
  } else {
    BindAttachmentToPass(active_pass_, 0, sid);
  }
  SyncPassMetrics(active_pass_);
  CloseActivePass();
}

void RenderTargetTracker::RecordResolve(const pgr4::gfx::ResolveCall& resolve,
                                        uint32_t resolve_index,
                                        const ResolveOverrides& overrides) {
  ++frame_.stats.resolves_total;
  const pgr4::gfx::ConstantBlock& regs = resolve.state.regs;
  const uint32_t surface_info = ReadReg(regs, ri::kRB_SURFACE_INFO);
  const bool is_depth = (resolve.source == 4u);
  const uint32_t slot = resolve.source & 3u;
  const uint32_t rt_info =
      is_depth ? ReadReg(regs, ri::kRB_DEPTH_INFO) : ReadReg(regs, ri::kColorInfoRegs[slot]);

  // Decode destination fetch constant.
  TextureKey dst_key{};
  TextureFetch dst_fetch{};
  std::memcpy(&dst_fetch, resolve.dest_fetch, sizeof(dst_fetch));
  const bool key_ok = TextureKeyFromFetch(resolve.dest_fetch, &dst_key);

  ResolveDestDesc dest{};
  dest.dst_x = uint32_t(std::max(resolve.dst_x, 0));
  dest.dst_y = uint32_t(std::max(resolve.dst_y, 0));
  dest.dst_level = resolve.dst_level;
  dest.dst_slice = resolve.dst_slice;
  if (key_ok) {
    dest.texture_key = dst_key;
    dest.guest_format = ResolveDestFormatFromFetch(static_cast<TextureFormat>(dst_fetch.format));
    const MetalHostFormat* mhf = GetMetalHostFormat(dest.guest_format);
    dest.metal_format = mhf ? mhf->unorm : MetalPixelFormat::kInvalid;
    dest.width = std::max(1u, dst_key.width >> resolve.dst_level);
    dest.height = std::max(1u, dst_key.height >> resolve.dst_level);
    GuestTextureLayout layout = GetGuestLayout(dst_key);
    if (resolve.dest_base != 0) {
      dest.guest_address = resolve.dest_base;
    } else if (resolve.dst_level == 0u) {
      dest.guest_address = (dst_key.base_page << 12) +
                           layout.base.array_slice_stride_bytes * resolve.dst_slice;
    } else {
      uint32_t stored = std::min(resolve.dst_level, layout.packed_level);
      dest.guest_address = (dst_key.mip_page << 12) + layout.mip_offsets_bytes[stored] +
                           layout.mips[stored].array_slice_stride_bytes * resolve.dst_slice;
    }
  } else {
    dest.guest_address = resolve.dest_base;
    dest.width = uint32_t(std::max(resolve.width, 0));
    dest.height = uint32_t(std::max(resolve.height, 0));
  }

  Rect2D src_rect{resolve.src_x, resolve.src_y,
                  resolve.width > 0 ? resolve.width : int32_t(dest.width),
                  resolve.height > 0 ? resolve.height : int32_t(dest.height)};
  const uint32_t width_hint =
      std::max(uint32_t(std::max(src_rect.x + src_rect.width, 0)), dest.width);
  const uint32_t height_hint =
      std::max(uint32_t(std::max(src_rect.y + src_rect.height, 0)), dest.height);

  SurfaceId src_sid = GetOrCreateSurface(is_depth, surface_info, rt_info, width_hint, height_hint);
  if (src_sid == kInvalidSurface) return;

  const SurfaceDesc& src_desc = surfaces_[src_sid];
  // Scale resolved images produced from scaled screen-size surfaces (level-0 2D only;
  // cube faces, arrays, and mip chains are never screen-size targets).
  dest.scaled = src_desc.scaled && dest.dst_level == 0u &&
                dest.texture_key.dimension != xenos::DataDimension::kCube &&
                dest.texture_key.array_size() <= 1u;
  if (dest.scaled && render_scale_ != 1.0f) {
    dest.host_width = ScaleExtent(dest.width, render_scale_);
    dest.host_height = ScaleExtent(dest.height, render_scale_);
    dest.host_dst_x = uint32_t(std::max(0, ScaleEdge(int32_t(dest.dst_x), dest.host_width, dest.width)));
    dest.host_dst_y = uint32_t(std::max(0, ScaleEdge(int32_t(dest.dst_y), dest.host_height, dest.height)));
  } else {
    dest.host_width = dest.width;
    dest.host_height = dest.height;
    dest.host_dst_x = dest.dst_x;
    dest.host_dst_y = dest.dst_y;
  }

  // Read sample_select and exp_bias directly from ResolveCall (per updated frame_api.h);
  // fall back to RB_COPY_DEST_INFO / fetch swizzle for swap_rb.
  xenos::RB_COPY_DEST_INFO cdi{ReadReg(regs, ri::kRB_COPY_DEST_INFO)};
  const uint32_t samples = src_desc.key.samples;
  const uint32_t host_samples = src_desc.host_samples;
  CopySampleSelect guest_sample_sel = overrides.valid
                                          ? overrides.sample_select
                                          : static_cast<CopySampleSelect>(resolve.sample_select & 7u);
  CopySampleSelect sample_sel = RemapResolveSampleSelect(guest_sample_sel, samples, host_samples);
  int32_t exp_bias = overrides.valid ? overrides.exp_bias : resolve.exp_bias;
  bool swap_rb = overrides.valid ? overrides.swap_rb
                                 : (cdi.copy_dest_swap != 0 ||
                                    (!is_depth && cdi.value == 0 && (dst_fetch.swizzle & 7u) == 2u));

  const Rect2D host_src_rect = ComputeHostSrcRect(src_desc, src_rect);

  ResolveOp rop{};
  rop.resolve_index = resolve_index;
  rop.source_surface = src_sid;
  rop.source_is_depth = is_depth;
  rop.source_guest_format = src_desc.last_guest_format;
  rop.source_samples = samples;
  rop.host_source_samples = host_samples;
  rop.src_rect = src_rect;
  rop.host_src_rect = host_src_rect;
  rop.dest = dest;
  rop.sample_select = sample_sel;
  rop.exp_bias = exp_bias;
  rop.swap_rb = swap_rb;
  rop.dest_number_format = cdi.copy_dest_number;

  // 1. Prefer folding MSAA resolve directly into the active render pass's tile-memory store action!
  if (has_active_pass_ && !Samples(sampled_pages_, dest) &&
      CanFoldTileResolve(active_pass_, slot, is_depth, src_sid, dest, src_rect, host_src_rect,
                         sample_sel, exp_bias, swap_rb)) {
    if (swap_rb) {
      dest.rb_swapped = true;
      rop.dest.rb_swapped = true;
    }
    if (is_depth) {
      active_pass_.depth.has_tile_resolve = true;
      active_pass_.depth.tile_resolve_dest = dest;
      active_pass_.depth.depth_store_action = StoreAction::kStoreAndMultisampleResolve;
    } else {
      active_pass_.color[slot].has_tile_resolve = true;
      active_pass_.color[slot].tile_resolve_dest = dest;
      active_pass_.color[slot].store_action = StoreAction::kStoreAndMultisampleResolve;
    }
    rop.kind = ResolveKind::kTileStoreAction;
    if (dest.guest_address != 0) {
      active_pass_resolve_addrs_.push_back(dest.guest_address);
    }
    uint32_t ridx = static_cast<uint32_t>(frame_.resolves.size());
    frame_.resolves.push_back(rop);
    ++frame_.stats.resolves_tile_folded;
    (void)ridx;
    // Close pass after tile resolve if post-resolve clear is requested, or keep pass closed so
    // subsequent passes can immediately sample the resolved texture!
    CloseActivePass();
  } else {
    // 2. Separate resolve: close active pass and materialize any OVERLAPPING pending clears.
    CloseActivePass();
    MaterializePendingClearsForRead(src_sid, is_depth, src_rect);

    const SurfaceDesc& src = surfaces_[src_sid];
    const bool full_level_copy =
        dest.dst_x == 0u && dest.dst_y == 0u && uint32_t(src_rect.width) >= dest.width &&
        uint32_t(src_rect.height) >= dest.height;
    const bool swizzle_ok =
        !swap_rb || (full_level_copy && MaySwizzle(dest));
    const bool can_blit = !is_depth && src.host_samples == 1u && !src.is_7e3 && exp_bias == 0 &&
                          swizzle_ok && dest.metal_format == src.key.format &&
                          dest.metal_format != MetalPixelFormat::kInvalid;
    if (can_blit && swap_rb) {
      rop.dest.rb_swapped = true;
    }
    rop.kind = can_blit ? ResolveKind::kBlitCopy : ResolveKind::kComputeResolve;
    if (can_blit) {
      ++frame_.stats.resolves_blit;
    } else {
      ++frame_.stats.resolves_compute;
    }

    uint32_t ridx = static_cast<uint32_t>(frame_.resolves.size());
    frame_.resolves.push_back(rop);
    frame_.ops.push_back({FrameOp::Kind::kResolve, ridx});
  }

  surface_states_[src_sid].last_resolve_addr = dest.guest_address;

  // 3. Post-resolve clears (deferred onto the surfaces so they merge into the next pass's LoadAction!).
  if (resolve.clear_color) {
    uint32_t ci0 = ReadReg(regs, ri::kColorInfoRegs[is_depth ? 0u : slot]);
    SurfaceId color_sid =
        is_depth ? GetOrCreateSurface(false, surface_info, ci0, width_hint, height_hint) : src_sid;
    if (color_sid != kInvalidSurface) {
      DeferClearOnSurface(color_sid, false, true, false, false, resolve.rgba, 0.0f, 0, src_rect);
    }
  }
  if (resolve.clear_depth) {
    uint32_t di = ReadReg(regs, ri::kRB_DEPTH_INFO);
    SurfaceId depth_sid =
        is_depth ? src_sid : GetOrCreateSurface(true, surface_info, di, width_hint, height_hint);
    if (depth_sid != kInvalidSurface) {
      DeferClearOnSurface(depth_sid, true, false, true, true, resolve.rgba, resolve.depth_value,
                          uint8_t(resolve.stencil_value & 0xFFu), src_rect);
    }
  }
}

FramePlan RenderTargetTracker::FinalizeFrame(uint32_t front_base_page) {
  CloseActivePass();

  // Sampled pages are only noted for every pass with direct resolves on; otherwise assume the worst.
  frame_.samples_last_front = !opt_direct_resolve_;
  const uint32_t last = last_front_page_ & 0x1FFFFu;
  for (const auto& pages : pass_sampled_pages_) {
    if (!pages.empty() && (pages[last / 64u] >> (last % 64u) & 1u)) frame_.samples_last_front = true;
  }
  if (front_base_page != last_front_page_) {
    older_front_page_ = last_front_page_;
    last_front_page_ = front_base_page;
  }
  // A front buffer that was not known as one while recording.
  for (ResolveOp& r : frame_.resolves) {
    if (r.kind == ResolveKind::kBlitCopy && r.dest.rb_swapped && !MaySwizzle(r.dest)) {
      r.dest.rb_swapped = false;
      r.kind = ResolveKind::kComputeResolve;
      --frame_.stats.resolves_blit;
      ++frame_.stats.resolves_compute;
    }
  }

  // Sync every render pass's final dimensions to its attachments' finalized dimensions first,
  // so post-pass tile MSAA resolve folding sees exact texture sizes.
  for (RenderPassPlan& p : frame_.passes) {
    SyncPassMetrics(p);
  }

  // Optimization Pass A0 (Fullscreen Overwrite Load Elimination):
  // If a pass begins with an opaque fullscreen draw covering its whole color0 attachment,
  // downgrade color0.load_action from kLoad to kDontCare when provably exact:
  //   - full RGBA overwrite: always safe regardless of later draws/consumers;
  //   - full RGB overwrite (wmask 0x7): safe when no draw in the pass reads dst alpha AND the
  //     surface is not loaded by any later pass AND its only remaining resolve is the final
  //     presentation front buffer (`front_base_page`), whose present shader ignores alpha.
  if (opt_direct_resolve_) {
    for (size_t i = 0; i < frame_.ops.size(); ++i) {
      if (frame_.ops[i].kind != FrameOp::Kind::kRenderPass) continue;
      const uint32_t pidx = frame_.ops[i].index;
      RenderPassPlan& pass = frame_.passes[pidx];
      if (pass.color[0].surface == kInvalidSurface ||
          pass.color[0].load_action != LoadAction::kLoad) {
        continue;
      }
      if (pidx >= pass_draw_meta_.size()) continue;
      const PassDrawMeta& meta = pass_draw_meta_[pidx];
      bool safe_dontcare = meta.first_cmd_full_rgba;
      if (!safe_dontcare && meta.first_cmd_full_rgb && !meta.any_reads_dst_alpha &&
          front_base_page != 0u) {
        const SurfaceId sid = pass.color[0].surface;
        bool other_consumer = false;
        bool resolves_front = false;
        for (size_t j = i + 1; j < frame_.ops.size(); ++j) {
          if (frame_.ops[j].kind == FrameOp::Kind::kRenderPass) {
            const RenderPassPlan& lp = frame_.passes[frame_.ops[j].index];
            for (uint32_t c = 0; c < 4u; ++c) {
              if (lp.color[c].surface == sid) {
                if (lp.color[c].load_action == LoadAction::kLoad) other_consumer = true;
                break;
              }
            }
            if (other_consumer) break;
          } else {
            const ResolveOp& r = frame_.resolves[frame_.ops[j].index];
            if (!r.source_is_depth && r.source_surface == sid) {
              if (r.dest.texture_key.base_page == front_base_page && r.dest.dst_level == 0u &&
                  r.dest.dst_slice == 0u) {
                resolves_front = true;
              } else {
                other_consumer = true;
                break;
              }
            }
          }
        }
        if (resolves_front && !other_consumer) safe_dontcare = true;
      }
      if (safe_dontcare) {
        pass.color[0].load_action = LoadAction::kDontCare;
        ++frame_.stats.loads_downgraded_dontcare;
      }
    }
  }

  // Optimization Pass A: coalesce consecutive adjacent-band resolves targeting the same
  // subresource with identical parameters (e.g. Xbox 360 predicated-tile bands 0..480 + 480..720).
  for (size_t i = 0; i + 1 < frame_.ops.size();) {
    if (frame_.ops[i].kind == FrameOp::Kind::kResolve &&
        frame_.ops[i + 1].kind == FrameOp::Kind::kResolve) {
      ResolveOp& a = frame_.resolves[frame_.ops[i].index];
      const ResolveOp& b = frame_.resolves[frame_.ops[i + 1].index];
      Rect2D merged{};
      const bool same_cfg =
          a.source_surface == b.source_surface && a.source_is_depth == b.source_is_depth &&
          a.sample_select == b.sample_select && a.exp_bias == b.exp_bias &&
          a.swap_rb == b.swap_rb && a.dest.rb_swapped == b.dest.rb_swapped &&
          a.dest.dst_level == b.dest.dst_level &&
          a.dest.dst_slice == b.dest.dst_slice && a.dest.metal_format == b.dest.metal_format &&
          a.dest.texture_key == b.dest.texture_key &&
          (int32_t(a.dest.dst_x) - a.src_rect.x == int32_t(b.dest.dst_x) - b.src_rect.x) &&
          (int32_t(a.dest.dst_y) - a.src_rect.y == int32_t(b.dest.dst_y) - b.src_rect.y);
      if (same_cfg && TryMergeRects(a.src_rect, b.src_rect, merged)) {
        a.src_rect = merged;
        a.dest.dst_x = std::min(a.dest.dst_x, b.dest.dst_x);
        a.dest.dst_y = std::min(a.dest.dst_y, b.dest.dst_y);
        if (a.source_surface < surfaces_.size()) {
          a.host_src_rect = ComputeHostSrcRect(surfaces_[a.source_surface], a.src_rect);
        }
        if (a.dest.scaled && a.dest.width > 0u && a.dest.height > 0u) {
          a.dest.host_dst_x = uint32_t(
              std::max(0, ScaleEdge(int32_t(a.dest.dst_x), a.dest.host_width, a.dest.width)));
          a.dest.host_dst_y = uint32_t(
              std::max(0, ScaleEdge(int32_t(a.dest.dst_y), a.dest.host_height, a.dest.height)));
        } else {
          a.dest.host_dst_x = a.dest.dst_x;
          a.dest.host_dst_y = a.dest.dst_y;
        }
        if (a.dest.dst_level == 0 && a.dest.dst_slice == 0 && a.dest.texture_key.base_page != 0) {
          a.dest.guest_address = a.dest.texture_key.base_page << 12;
        }
        if (b.kind == ResolveKind::kBlitCopy && frame_.stats.resolves_blit > 0) {
          --frame_.stats.resolves_blit;
        } else if (b.kind == ResolveKind::kComputeResolve && frame_.stats.resolves_compute > 0) {
          --frame_.stats.resolves_compute;
        }
        frame_.ops.erase(frame_.ops.begin() + static_cast<ptrdiff_t>(i + 1));
        continue;
      }
    }
    ++i;
  }

  // Optimization Pass B: fold standalone full-surface MSAA resolves immediately following their
  // producer render pass (even across independent resolves on other attachments such as depth)
  // directly into MTLStoreActionMultisampleResolve!
  for (size_t i = 0; i < frame_.ops.size(); ++i) {
    if (frame_.ops[i].kind != FrameOp::Kind::kRenderPass) continue;
    RenderPassPlan& pass = frame_.passes[frame_.ops[i].index];
    if (pass.host_samples <= 1u) continue;
    for (size_t k = i + 1; k < frame_.ops.size() && frame_.ops[k].kind == FrameOp::Kind::kResolve;) {
      ResolveOp& r = frame_.resolves[frame_.ops[k].index];
      bool folded = false;
      // Folding moves the resolve in front of the ones between it and its pass.
      bool movable = !Samples(pass_sampled_pages_[frame_.ops[i].index], r.dest);
      for (size_t m = i + 1; movable && m < k; ++m) {
        const ResolveDestDesc& o = frame_.resolves[frame_.ops[m].index].dest;
        movable = o.guest_address != r.dest.guest_address &&
                  (o.texture_key.base_page != r.dest.texture_key.base_page ||
                   o.dst_level != r.dest.dst_level || o.dst_slice != r.dest.dst_slice);
      }
      if (movable && !r.source_is_depth) {
        for (uint32_t slot = 0; slot < 4u; ++slot) {
          if (pass.color[slot].surface == r.source_surface &&
              CanFoldTileResolve(pass, slot, false, r.source_surface, r.dest, r.src_rect,
                                 r.host_src_rect, r.sample_select, r.exp_bias, r.swap_rb)) {
            r.dest.rb_swapped = r.swap_rb;
            pass.color[slot].has_tile_resolve = true;
            pass.color[slot].tile_resolve_dest = r.dest;
            pass.color[slot].store_action = StoreAction::kStoreAndMultisampleResolve;
            if (r.kind == ResolveKind::kComputeResolve && frame_.stats.resolves_compute > 0) {
              --frame_.stats.resolves_compute;
            } else if (r.kind == ResolveKind::kBlitCopy && frame_.stats.resolves_blit > 0) {
              --frame_.stats.resolves_blit;
            }
            r.kind = ResolveKind::kTileStoreAction;
            ++frame_.stats.resolves_tile_folded;
            frame_.ops.erase(frame_.ops.begin() + static_cast<ptrdiff_t>(k));
            folded = true;
            break;
          }
        }
      }
      if (!folded) ++k;
    }
  }

  // Optimization Pass B3 (Direct-Render Zero-Copy 1x Color Resolve):
  // When a 1x pass produces color[slot] from scratch (`load_action != kLoad`) and is immediately
  // followed by a matching full-surface 1:1 color resolve (`exp_bias == 0`, matching Metal pixel
  // format, level 0 slice 0 2D, and either `!swap_rb` or `opt_swizzle_resolve_` on non-7e3) and
  // the EDRAM surface is dead after that resolve, render directly into the resolved destination
  // texture on Metal (using a ping-pong texture if the pass also samples that guest address).
  if (opt_direct_resolve_) {
    for (size_t i = 0; i < frame_.ops.size(); ++i) {
      if (frame_.ops[i].kind != FrameOp::Kind::kRenderPass) continue;
      const uint32_t pidx = frame_.ops[i].index;
      RenderPassPlan& pass = frame_.passes[pidx];
      if (pass.host_samples != 1u) continue;
      for (size_t k = i + 1;
           k < frame_.ops.size() && frame_.ops[k].kind == FrameOp::Kind::kResolve;) {
        ResolveOp& r = frame_.resolves[frame_.ops[k].index];
        bool folded = false;
        const bool direct_swizzle_ok =
            !r.swap_rb ||
            (r.source_surface < surfaces_.size() && !surfaces_[r.source_surface].is_7e3 &&
             MaySwizzle(r.dest));
        if (!r.source_is_depth && r.exp_bias == 0 && direct_swizzle_ok && r.dest.dst_level == 0u &&
            r.dest.dst_slice == 0u && r.dest.dst_x == 0u && r.dest.dst_y == 0u &&
            r.dest.host_dst_x == 0u && r.dest.host_dst_y == 0u &&
            r.dest.texture_key.dimension != xenos::DataDimension::kCube &&
            r.dest.texture_key.array_size() <= 1u && r.src_rect.x == 0 && r.src_rect.y == 0 &&
            uint32_t(r.src_rect.width) == pass.width &&
            uint32_t(r.src_rect.height) == pass.height && r.dest.width == pass.width &&
            r.dest.height == pass.height && r.host_src_rect.x == 0 && r.host_src_rect.y == 0 &&
            uint32_t(r.host_src_rect.width) == pass.host_width &&
            uint32_t(r.host_src_rect.height) == pass.host_height &&
            r.dest.host_width == pass.host_width && r.dest.host_height == pass.host_height &&
            r.source_surface < surfaces_.size() &&
            r.dest.metal_format == surfaces_[r.source_surface].key.format) {
          const bool needs_fresh_tex = Samples(pass_sampled_pages_[pidx], r.dest);
          bool movable = true;
          for (size_t m = i + 1; movable && m < k; ++m) {
            const ResolveDestDesc& o = frame_.resolves[frame_.ops[m].index].dest;
            movable = o.guest_address != r.dest.guest_address &&
                      (o.texture_key.base_page != r.dest.texture_key.base_page ||
                       o.dst_level != r.dest.dst_level || o.dst_slice != r.dest.dst_slice);
          }
          // Verify the EDRAM surface is not loaded or resolved again after `k`.
          if (movable) {
            const SurfaceId sid = r.source_surface;
            for (size_t j = k + 1; j < frame_.ops.size(); ++j) {
              if (frame_.ops[j].kind == FrameOp::Kind::kRenderPass) {
                const RenderPassPlan& lp = frame_.passes[frame_.ops[j].index];
                bool killed = false;
                for (uint32_t c = 0; c < 4u; ++c) {
                  if (lp.color[c].surface == sid) {
                    if (lp.color[c].load_action == LoadAction::kLoad) movable = false;
                    killed = true;
                    break;
                  }
                }
                if (!movable || killed) break;
              } else {
                const ResolveOp& lr = frame_.resolves[frame_.ops[j].index];
                if (!lr.source_is_depth && lr.source_surface == sid) {
                  movable = false;
                  break;
                }
              }
            }
          }
          if (movable) {
            for (uint32_t slot = 0; slot < 4u; ++slot) {
              if (pass.color[slot].surface == r.source_surface &&
                  pass.color[slot].load_action != LoadAction::kLoad &&
                  !pass.color[slot].has_tile_resolve && !pass.color[slot].has_direct_resolve) {
                r.dest.rb_swapped = r.swap_rb;
                pass.color[slot].has_direct_resolve = true;
                pass.color[slot].direct_resolve_needs_fresh_tex = needs_fresh_tex;
                pass.color[slot].direct_resolve_dest = r.dest;
                if (r.kind == ResolveKind::kComputeResolve && frame_.stats.resolves_compute > 0) {
                  --frame_.stats.resolves_compute;
                } else if (r.kind == ResolveKind::kBlitCopy && frame_.stats.resolves_blit > 0) {
                  --frame_.stats.resolves_blit;
                }
                r.kind = ResolveKind::kDirectRender;
                ++frame_.stats.resolves_direct_render;
                frame_.ops.erase(frame_.ops.begin() + static_cast<ptrdiff_t>(k));
                folded = true;
                break;
              }
            }
          }
        }
        if (!folded) ++k;
      }
    }
  }

  // Backward liveness pass over frame_.ops:
  // Track which surfaces' contents are actually read by a later op in this frame.
  // Surfaces not read later have their StoreAction downgraded to kDontCare (or kMultisampleResolve
  // when tile-resolved), eliminating unnecessary tile-memory writeback to unified RAM on M1!
  std::vector<uint8_t> live_color(surfaces_.size(), 0);
  std::vector<uint8_t> live_depth(surfaces_.size(), 0);
  std::vector<uint8_t> live_stencil(surfaces_.size(), 0);

  // Track surfaces that ever require backing RAM (load == kLoad, store == kStore /
  // kStoreAndMultisampleResolve, or read by a non-tile ResolveOp).
  std::vector<uint8_t> needs_ram(surfaces_.size(), 0);

  for (size_t idx = frame_.ops.size(); idx-- > 0;) {
    const FrameOp& op = frame_.ops[idx];
    if (op.kind == FrameOp::Kind::kResolve) {
      const ResolveOp& r = frame_.resolves[op.index];
      if (r.kind != ResolveKind::kTileStoreAction && r.kind != ResolveKind::kDirectRender &&
          r.source_surface < surfaces_.size()) {
        needs_ram[r.source_surface] = 1;
        if (r.source_is_depth) {
          live_depth[r.source_surface] = 1;
          live_stencil[r.source_surface] = 1;
        } else {
          live_color[r.source_surface] = 1;
        }
      }
      continue;
    }

    RenderPassPlan& pass = frame_.passes[op.index];
    for (uint32_t i = 0; i < 4u; ++i) {
      ColorAttachmentPlan& ca = pass.color[i];
      if (ca.surface == kInvalidSurface) continue;
      const SurfaceId sid = ca.surface;

      if (!live_color[sid]) {
        if (ca.has_direct_resolve) {
          // Direct-render writes directly into the resolved destination texture (store stays kStore
          // for that texture, while the EDRAM surface itself never needs backing RAM).
        } else if (ca.store_action == StoreAction::kStore) {
          ca.store_action = StoreAction::kDontCare;
          ++frame_.stats.stores_downgraded_dontcare;
        } else if (ca.store_action == StoreAction::kStoreAndMultisampleResolve) {
          ca.store_action = StoreAction::kMultisampleResolve;
          ++frame_.stats.stores_downgraded_dontcare;
        }
      }

      if ((!ca.has_direct_resolve &&
           (ca.store_action == StoreAction::kStore ||
            ca.store_action == StoreAction::kStoreAndMultisampleResolve)) ||
          ca.load_action == LoadAction::kLoad) {
        needs_ram[sid] = 1;
      }

      // Update liveness going backward across this pass.
      if (ca.load_action == LoadAction::kLoad) {
        live_color[sid] = 1;
      } else {
        // kClear or kDontCare kills any prior dependency!
        live_color[sid] = 0;
      }
    }

    DepthAttachmentPlan& da = pass.depth;
    if (da.surface != kInvalidSurface) {
      const SurfaceId sid = da.surface;
      if (!live_depth[sid]) {
        if (da.depth_store_action == StoreAction::kStore) {
          da.depth_store_action = StoreAction::kDontCare;
          ++frame_.stats.stores_downgraded_dontcare;
        } else if (da.depth_store_action == StoreAction::kStoreAndMultisampleResolve) {
          da.depth_store_action = StoreAction::kMultisampleResolve;
          ++frame_.stats.stores_downgraded_dontcare;
        }
      }
      if (!live_stencil[sid] && da.stencil_store_action == StoreAction::kStore) {
        da.stencil_store_action = StoreAction::kDontCare;
        ++frame_.stats.stores_downgraded_dontcare;
      }

      if (da.depth_store_action == StoreAction::kStore ||
          da.depth_store_action == StoreAction::kStoreAndMultisampleResolve ||
          da.stencil_store_action == StoreAction::kStore ||
          da.depth_load_action == LoadAction::kLoad ||
          da.stencil_load_action == LoadAction::kLoad) {
        needs_ram[sid] = 1;
      }

      live_depth[sid] = (da.depth_load_action == LoadAction::kLoad) ? 1 : 0;
      live_stencil[sid] = (da.stencil_load_action == LoadAction::kLoad) ? 1 : 0;
    }

    // Prune trailing in-pass partial clears whose cleared attachments are discarded at pass end
    // (StoreAction::kDontCare) and have no subsequent draws in the pass.
    while (!pass.commands.empty() &&
           pass.commands.back().kind == PassCommand::Kind::kPartialClear) {
      const PartialClearOp& tail = pass.commands.back().partial_clear;
      bool dead = false;
      if (tail.is_depth && pass.depth.surface == tail.surface) {
        const bool depth_dead =
            !tail.clear_depth || pass.depth.depth_store_action == StoreAction::kDontCare;
        const bool stencil_dead =
            !tail.clear_stencil || pass.depth.stencil_store_action == StoreAction::kDontCare;
        dead = depth_dead && stencil_dead;
      } else if (!tail.is_depth && tail.clear_color) {
        dead = true;
        for (uint32_t i = 0; i < 4u; ++i) {
          if (pass.color[i].surface == tail.surface &&
              pass.color[i].store_action != StoreAction::kDontCare) {
            dead = false;
            break;
          }
        }
      }
      if (!dead) break;
      pass.commands.pop_back();
      ++frame_.stats.clears_dropped_overwritten;
    }
  }

  // Review Point 8: any surface whose final pass in this frame discarded its contents
  // (StoreAction::kDontCare or kMultisampleResolve) does NOT hold valid contents for the next
  // frame, so its first use next frame must use kDontCare (or kClear), never kLoad!
  std::vector<uint8_t> used_in_frame(surfaces_.size(), 0);
  std::vector<uint8_t> stored_at_end(surfaces_.size(), 0);
  for (RenderPassPlan& p : frame_.passes) {
    for (uint32_t i = 0; i < 4u; ++i) {
      SurfaceId sid = p.color[i].surface;
      if (sid != kInvalidSurface) {
        used_in_frame[sid] = 1;
        stored_at_end[sid] =
            (!p.color[i].has_direct_resolve &&
             (p.color[i].store_action == StoreAction::kStore ||
              p.color[i].store_action == StoreAction::kStoreAndMultisampleResolve))
                ? 1
                : 0;
      }
    }
    if (p.depth.surface != kInvalidSurface) {
      SurfaceId sid = p.depth.surface;
      used_in_frame[sid] = 1;
      stored_at_end[sid] =
          (p.depth.depth_store_action == StoreAction::kStore ||
           p.depth.depth_store_action == StoreAction::kStoreAndMultisampleResolve)
              ? 1
              : 0;
    }
    SyncPassMetrics(p);
  }

  uint32_t memoryless_count = 0;
  for (size_t sid = 0; sid < surfaces_.size(); ++sid) {
    if (used_in_frame[sid] && !stored_at_end[sid]) {
      surface_states_[sid].has_valid_contents = false;
    }
    bool eligible = used_in_frame[sid] && !needs_ram[sid];
    surfaces_[sid].memoryless_eligible = eligible;
    if (eligible) ++memoryless_count;
  }

  frame_.stats.render_passes = static_cast<uint32_t>(frame_.passes.size());
  frame_.stats.memoryless_surfaces = memoryless_count;
  return std::move(frame_);
}

}  // namespace pgr4::metal
