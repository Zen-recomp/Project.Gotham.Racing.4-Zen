// Portable graphics settings helpers: resolution scaling rule, MSAA override, coordinate
// scaling, resolve sample remapping, and upscaler activation policy.
//
// Plain C++20, no platform headers. Shared by render/metal/*.mm, render/metal/core/*.
// Rational edge-scaling pattern informed by pgr4-native/src/native/render_targets.h (MIT License).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "../../frame_api.h"
#include "xenos_defs.h"

namespace pgr4::metal {

// Clamps and normalizes user-provided GraphicsSettings to valid bounds.
// Values within 1e-4 of 1.0 snap to exact 1.0f so default settings take the exact 1:1 path.
inline pgr4::gfx::GraphicsSettings SanitizeGraphicsSettings(
    const pgr4::gfx::GraphicsSettings& in) {
  pgr4::gfx::GraphicsSettings out = in;
  if (!std::isfinite(out.render_scale)) {
    out.render_scale = 1.0f;
  }
  out.render_scale = std::clamp(out.render_scale, 0.5f, 3.0f);
  if (std::fabs(out.render_scale - 1.0f) < 1e-4f) {
    out.render_scale = 1.0f;
  }
  if (out.msaa != 0u && out.msaa != 1u && out.msaa != 2u && out.msaa != 4u) {
    out.msaa = (out.msaa >= 4u) ? 4u : (out.msaa >= 2u ? 2u : 1u);
  }
  if (out.anisotropy > 16u) {
    out.anisotropy = 16u;
  }
  return out;
}

inline bool GraphicsSettingsEqual(const pgr4::gfx::GraphicsSettings& a,
                                  const pgr4::gfx::GraphicsSettings& b) {
  return a.render_scale == b.render_scale && a.msaa == b.msaa && a.anisotropy == b.anisotropy &&
         a.upscaler == b.upscaler && a.hd_textures == b.hd_textures;
}

// Single portable rule deciding whether an EDRAM render surface is scaled by `render_scale`.
//
// Rule:
//   Scale ONLY surfaces drawn at screen size:
//     1. Guest EDRAM pitch matches the game's render width (render_width .. aligned_80(render_width)).
//     2. Guest drawn width matches the game's render width (render_width .. aligned_80(render_width)).
//     3. Guest drawn height is in [ceil(render_height / 2), render_height] (covers both full
//        1280x720 targets and initial 1280x480 predicated-tiling bands before the bottom band
//        grows the surface to 1280x720, while excluding square shadow maps such as 1280x1280).
//
//   What IS scaled (1280x720 guest):
//     - Main 3D scene MSAA color and depth targets (e.g. s7/s8 in race, s7/s0 in menu)
//     - Full-screen post-processing composite and HUD targets + paired depth (s9/s10 in race,
//       s1/s2 and s8/s9 in menu)
//     - All level-0 2D resolved textures produced from those scaled surfaces (scene color,
//       scene depth, HDR intermediate, front buffer).
//
//   What is NOT scaled (kept at native 1x guest pixels):
//     - Shadow maps (512x512, pitch 560)
//     - Reflection cube faces + depth (256x256, pitch 280)
//     - Rear-view mirror + depth (320x180 / 320x184, pitch 320)
//     - Small post-processing targets sampled with fixed guest texel offsets: bloom / DOF
//       pyramids (320x184, 160x128, 80x48, 40x24) and HDR luminance / eye-adaptation (64x64, 8x8)
//     - Small UI / minimap / mip-chain / CPU-readback targets (200x200, 128x128, etc.).
inline bool ShouldScaleSurface(uint32_t pitch, uint32_t width, uint32_t height,
                               uint32_t render_width, uint32_t render_height) {
  if (render_width == 0u || render_height == 0u) return false;
  const uint32_t aligned_pitch = (render_width + 79u) & ~79u;
  if (pitch < render_width || pitch > aligned_pitch) return false;
  if (width < render_width || width > aligned_pitch) return false;
  const uint32_t min_h = (render_height + 1u) / 2u;
  if (height < min_h || height > render_height) return false;
  return true;
}

// Host sample count for a surface: overrides ONLY the main scene (screen-sized targets that the
// game already renders with MSAA > 1x). Leaves 1x post-processing/HUD surfaces and non-screen
// targets (reflection cube 4x, rear-view mirror 4x, shadow maps 1x) at their guest sample count.
inline uint32_t ResolveHostSampleCount(uint32_t guest_samples, bool surface_scaled,
                                       uint8_t msaa_setting) {
  const uint32_t base = std::max(guest_samples, 1u);
  if (msaa_setting == 0u || !surface_scaled || base <= 1u) {
    return base;
  }
  return static_cast<uint32_t>(msaa_setting);
}

// Scales a guest pixel extent (width or height) to host pixels.
// Guaranteed identity when render_scale == 1.0f.
inline uint32_t ScaleExtent(uint32_t guest_extent, float render_scale) {
  if (guest_extent == 0u) return 0u;
  if (render_scale == 1.0f) return guest_extent;
  const long v = std::lround(double(guest_extent) * double(render_scale));
  return static_cast<uint32_t>(std::max<long>(v, 1L));
}

// Scales a guest pixel edge coordinate onto a host surface of size `host_extent / guest_extent`
// using exact rational half-up rounding so adjacent bands meet with zero gap and zero overlap.
inline int32_t ScaleEdge(int32_t guest_edge, uint32_t host_extent, uint32_t guest_extent) {
  if (guest_extent == 0u || host_extent == guest_extent) return guest_edge;
  if (guest_edge >= 0) {
    const uint64_t num = uint64_t(guest_edge) * uint64_t(host_extent) + uint64_t(guest_extent) / 2u;
    return static_cast<int32_t>(num / uint64_t(guest_extent));
  }
  const uint64_t mag = uint64_t(-int64_t(guest_edge));
  const uint64_t num = mag * uint64_t(host_extent) + uint64_t(guest_extent) / 2u;
  return -static_cast<int32_t>(num / uint64_t(guest_extent));
}

// Remaps guest CopySampleSelect when the host MSAA sample count overrides the guest's count
// (e.g. guest 2x MSAA requesting k01 full-average mapped to k0123 on 4x host MSAA or k0 on 1x).
inline xenos::CopySampleSelect RemapResolveSampleSelect(xenos::CopySampleSelect sel,
                                                        uint32_t guest_samples,
                                                        uint32_t host_samples) {
  if (host_samples == guest_samples) return sel;
  if (host_samples <= 1u) return xenos::CopySampleSelect::k0;
  const bool guest_full_avg =
      (guest_samples == 2u && sel == xenos::CopySampleSelect::k01) ||
      (guest_samples == 4u && sel == xenos::CopySampleSelect::k0123);
  if (guest_full_avg) {
    return (host_samples >= 4u) ? xenos::CopySampleSelect::k0123 : xenos::CopySampleSelect::k01;
  }
  if (sel == xenos::CopySampleSelect::k23 && host_samples < 4u) {
    return xenos::CopySampleSelect::k01;
  }
  const uint32_t raw = static_cast<uint32_t>(sel);
  if (raw <= 3u && raw >= host_samples) {
    return static_cast<xenos::CopySampleSelect>(raw % host_samples);
  }
  return sel;
}

// Computes the aspect-fitted content size inside a destination drawable/window.
inline void ComputeLetterboxSize(uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h,
                                 uint32_t& out_w, uint32_t& out_h) {
  if (src_w == 0u || src_h == 0u || dst_w == 0u || dst_h == 0u) {
    out_w = dst_w;
    out_h = dst_h;
    return;
  }
  const double dst_aspect = double(dst_w) / double(dst_h);
  const double src_aspect = double(src_w) / double(src_h);
  if (dst_aspect >= src_aspect) {
    out_h = dst_h;
    out_w = std::clamp<uint32_t>(
        static_cast<uint32_t>(std::lround(double(dst_h) * src_aspect)), 1u, dst_w);
  } else {
    out_w = dst_w;
    out_h = std::clamp<uint32_t>(
        static_cast<uint32_t>(std::lround(double(dst_w) / src_aspect)), 1u, dst_h);
  }
}

// MetalFX spatial activates only when requested and the rendered scene is strictly smaller than
// the letterboxed display output (never for downscaling or 1:1 native).
inline bool ShouldUseMetalFXSpatial(const pgr4::gfx::GraphicsSettings& gs, uint32_t src_w,
                                    uint32_t src_h, uint32_t content_w, uint32_t content_h) {
  return gs.upscaler == pgr4::gfx::GraphicsSettings::Upscaler::kMetalFXSpatial && src_w > 0u &&
         src_h > 0u && src_w < content_w && src_h < content_h;
}

}  // namespace pgr4::metal
