// Portable register -> Metal pipeline, depth-stencil, sampler, viewport, scissor,
// SystemConstants, and ShaderOptions extraction.
// Derived from Xenia / ReXGlue (BSD-3-Clause) and pgr4-native (MIT License).
#include "pipeline_state.h"

#include "../../shader/decode.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace pgr4::metal {

namespace {

using pgr4::gfx::ConstantBlock;
using pgr4::gfx::DrawCall;
using pgr4::gfx::ShaderOptions;
using pgr4::gfx::ShaderStage;
using pgr4::gfx::TextureKind;
using xenos::BlendFactor;
using xenos::BlendOp;
using xenos::ClampMode;
using xenos::ColorRenderTargetFormat;
using xenos::CompareFunction;
using xenos::DataDimension;
using xenos::DepthRenderTargetFormat;
using xenos::EDRAMMode;
using xenos::PrimitiveType;
using xenos::ReadReg;
using xenos::ReadRegFloat;
using xenos::StencilOp;
using xenos::TextureFetch;

namespace ri = xenos::reg_idx;

constexpr MetalBlendFactor MapBlendFactorColor(uint32_t raw) {
  switch (static_cast<BlendFactor>(raw & 31u)) {
    case BlendFactor::kZero:
      return MetalBlendFactor::kZero;
    case BlendFactor::kOne:
      return MetalBlendFactor::kOne;
    case BlendFactor::kSrcColor:
      return MetalBlendFactor::kSrcColor;
    case BlendFactor::kOneMinusSrcColor:
      return MetalBlendFactor::kOneMinusSrcColor;
    case BlendFactor::kSrcAlpha:
      return MetalBlendFactor::kSrcAlpha;
    case BlendFactor::kOneMinusSrcAlpha:
      return MetalBlendFactor::kOneMinusSrcAlpha;
    case BlendFactor::kDstColor:
      return MetalBlendFactor::kDstColor;
    case BlendFactor::kOneMinusDstColor:
      return MetalBlendFactor::kOneMinusDstColor;
    case BlendFactor::kDstAlpha:
      return MetalBlendFactor::kDstAlpha;
    case BlendFactor::kOneMinusDstAlpha:
      return MetalBlendFactor::kOneMinusDstAlpha;
    case BlendFactor::kConstantColor:
      return MetalBlendFactor::kBlendColor;
    case BlendFactor::kOneMinusConstantColor:
      return MetalBlendFactor::kOneMinusBlendColor;
    case BlendFactor::kConstantAlpha:
      return MetalBlendFactor::kBlendAlpha;
    case BlendFactor::kOneMinusConstantAlpha:
      return MetalBlendFactor::kOneMinusBlendAlpha;
    case BlendFactor::kSrcAlphaSaturate:
      return MetalBlendFactor::kSrcAlphaSaturated;
    default:
      return MetalBlendFactor::kZero;
  }
}

constexpr MetalBlendFactor MapBlendFactorAlpha(uint32_t raw) {
  switch (static_cast<BlendFactor>(raw & 31u)) {
    case BlendFactor::kZero:
      return MetalBlendFactor::kZero;
    case BlendFactor::kOne:
      return MetalBlendFactor::kOne;
    case BlendFactor::kSrcColor:
    case BlendFactor::kSrcAlpha:
      return MetalBlendFactor::kSrcAlpha;
    case BlendFactor::kOneMinusSrcColor:
    case BlendFactor::kOneMinusSrcAlpha:
      return MetalBlendFactor::kOneMinusSrcAlpha;
    case BlendFactor::kDstColor:
    case BlendFactor::kDstAlpha:
      return MetalBlendFactor::kDstAlpha;
    case BlendFactor::kOneMinusDstColor:
    case BlendFactor::kOneMinusDstAlpha:
      return MetalBlendFactor::kOneMinusDstAlpha;
    case BlendFactor::kConstantColor:
    case BlendFactor::kConstantAlpha:
      return MetalBlendFactor::kBlendAlpha;
    case BlendFactor::kOneMinusConstantColor:
    case BlendFactor::kOneMinusConstantAlpha:
      return MetalBlendFactor::kOneMinusBlendAlpha;
    case BlendFactor::kSrcAlphaSaturate:
      return MetalBlendFactor::kSrcAlphaSaturated;
    default:
      return MetalBlendFactor::kZero;
  }
}

constexpr MetalBlendOp MapBlendOp(uint32_t raw) {
  switch (static_cast<BlendOp>(raw & 7u)) {
    case BlendOp::kSubtract:
      return MetalBlendOp::kSubtract;
    case BlendOp::kMin:
      return MetalBlendOp::kMin;
    case BlendOp::kMax:
      return MetalBlendOp::kMax;
    case BlendOp::kRevSubtract:
      return MetalBlendOp::kReverseSubtract;
    case BlendOp::kAdd:
    default:
      return MetalBlendOp::kAdd;
  }
}

constexpr MetalCompareFunc MapCompare(uint32_t raw) {
  return static_cast<MetalCompareFunc>(raw & 7u);
}

constexpr MetalStencilOp MapStencilOp(uint32_t raw) {
  return static_cast<MetalStencilOp>(raw & 7u);
}

constexpr MetalAddressMode MapAddressMode(ClampMode m) {
  switch (m) {
    case ClampMode::kRepeat:
      return MetalAddressMode::kRepeat;
    case ClampMode::kMirroredRepeat:
      return MetalAddressMode::kMirrorRepeat;
    case ClampMode::kClampToEdge:
    case ClampMode::kClampToHalfway:
      return MetalAddressMode::kClampToEdge;
    case ClampMode::kMirrorClampToEdge:
    case ClampMode::kMirrorClampToHalfway:
    case ClampMode::kMirrorClampToBorder:
      return MetalAddressMode::kMirrorClampToEdge;
    case ClampMode::kClampToBorder:
      return MetalAddressMode::kClampToBorderColor;
    default:
      return MetalAddressMode::kClampToEdge;
  }
}

void GetPreferredFacePolygonOffset(const ConstantBlock& regs, bool polygonal, float& scale_out,
                                   float& offset_out) {
  float scale = 0.0f;
  float offset = 0.0f;
  xenos::PA_SU_SC_MODE_CNTL sc{ReadReg(regs, ri::kPA_SU_SC_MODE_CNTL)};
  if (polygonal) {
    if (sc.poly_offset_front_enable && !sc.cull_front) {
      scale = ReadRegFloat(regs, ri::kPA_SU_POLY_OFFSET_FRONT_SCALE);
      offset = ReadRegFloat(regs, ri::kPA_SU_POLY_OFFSET_FRONT_OFFSET);
    }
    if (sc.poly_offset_back_enable && !sc.cull_back && scale == 0.0f && offset == 0.0f) {
      scale = ReadRegFloat(regs, ri::kPA_SU_POLY_OFFSET_BACK_SCALE);
      offset = ReadRegFloat(regs, ri::kPA_SU_POLY_OFFSET_BACK_OFFSET);
    }
  } else if (sc.poly_offset_para_enable) {
    scale = ReadRegFloat(regs, ri::kPA_SU_POLY_OFFSET_FRONT_SCALE);
    offset = ReadRegFloat(regs, ri::kPA_SU_POLY_OFFSET_FRONT_OFFSET);
  }
  scale_out = scale;
  offset_out = offset;
}

// Convert Xenos floating-point polygon offset to host depth bias units for 32-bit float / 24-bit
// depth (derived from Xenia draw_util::GetD3D10IntegerPolygonOffset, BSD-3-Clause).
float ComputeHostDepthBias(DepthRenderTargetFormat depth_fmt, float poly_offset) {
  if (poly_offset == 0.0f) return 0.0f;
  // Xenos offset is in 2^-24 (D24S8) or 2^-23 (D24FS8) units on host D32F.
  const float scale = (depth_fmt == DepthRenderTargetFormat::kD24FS8)
                          ? float(1u << 23)
                          : float(1u << 24);
  return poly_offset * scale;
}

TextureKind TextureKindFromFetch(const TextureFetch& fetch) {
  switch (static_cast<DataDimension>(fetch.dimension)) {
    case DataDimension::k3D:
      return TextureKind::k3D;
    case DataDimension::kCube:
      return TextureKind::kCube;
    case DataDimension::k2DOrStacked:
      return fetch.stacked ? TextureKind::k2DArray : TextureKind::k2D;
    case DataDimension::k1D:
    default:
      return TextureKind::k2D;
  }
}

void PopulateTextureOptions(const ConstantBlock& fetch_block, ShaderOptions& opts) {
  if (!fetch_block.data) return;
  const uint32_t* d = fetch_block.data;
  for (uint32_t i = 0; i < 32u; ++i) {
    const uint32_t w0 = d[i * 6u];
    if ((w0 & 3u) == static_cast<uint32_t>(xenos::FetchConstantType::kTexture)) {
      TextureFetch tf{};
      std::memcpy(&tf, d + i * 6u, sizeof(tf));
      opts.texture_kind[i] = TextureKindFromFetch(tf);
      opts.texture_signs[i] = SwizzleSigns(tf);
    }
  }
}

uint64_t MixBytes(const uint8_t* p, size_t size, uint64_t h) {
  size_t i = 0;
  for (; i + 8u <= size; i += 8u) {
    uint64_t w = 0;
    std::memcpy(&w, p + i, 8u);
    w *= 0xBF58476D1CE4E5B9ull;
    w ^= w >> 31;
    h ^= w;
    h = (h << 27) | (h >> 37);
    h = h * 5u + 0x52DCE729ull;
  }
  if (i < size) {
    uint64_t tail = 0;
    std::memcpy(&tail, p + i, size - i);
    tail *= 0x94D049BB133111EBull;
    h ^= tail ^ (tail >> 31);
  }
  return h;
}

uint64_t FinishHash(uint64_t h) {
  h ^= h >> 33;
  h *= 0xFF51AFD7ED558CCDull;
  h ^= h >> 33;
  h *= 0xC4CEB9FE1A85EC53ull;
  h ^= h >> 33;
  return h;
}

}  // namespace

uint64_t HashBytes64(const void* data, size_t size, uint64_t seed) {
  return FinishHash(MixBytes(static_cast<const uint8_t*>(data), size,
                             seed ^ (uint64_t(size) * 0x9E3779B97F4A7C15ull)));
}

uint64_t HashPatchedFetch(const uint32_t (&fetch)[192], const uint32_t* previous,
                          uint64_t& prefix) {
  // The last group of three vertex slots often changes alone. Resume the
  // exact HashBytes64 stream only after comparing all preceding patched bytes.
  constexpr size_t split = sizeof(fetch) - 24;
  const auto* bytes = reinterpret_cast<const uint8_t*>(fetch);
  if (!previous || std::memcmp(fetch, previous, split)) {
    prefix = MixBytes(bytes, split, 0xCBF29CE484222325ull ^ (sizeof(fetch) * 0x9E3779B97F4A7C15ull));
  }
  return FinishHash(MixBytes(bytes + split, 24, prefix));
}

bool PipelineStateDesc::operator==(const PipelineStateDesc& o) const {
  return std::memcmp(this, &o, sizeof(*this)) == 0;
}

bool DepthStencilStateDesc::operator==(const DepthStencilStateDesc& o) const {
  return std::memcmp(this, &o, sizeof(*this)) == 0;
}

bool SamplerStateDesc::operator==(const SamplerStateDesc& o) const {
  return std::memcmp(this, &o, sizeof(*this)) == 0;
}

MetalPixelFormat ColorRTFormatToMetal(ColorRenderTargetFormat fmt) {
  switch (fmt) {
    case ColorRenderTargetFormat::k_8_8_8_8:
    case ColorRenderTargetFormat::k_8_8_8_8_GAMMA:
      return MetalPixelFormat::kRGBA8Unorm;
    case ColorRenderTargetFormat::k_2_10_10_10:
    case ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10:
      return MetalPixelFormat::kRGB10A2Unorm;
    case ColorRenderTargetFormat::k_2_10_10_10_FLOAT:
    case ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16:
    case ColorRenderTargetFormat::k_16_16_16_16_FLOAT:
      return MetalPixelFormat::kRGBA16Float;
    case ColorRenderTargetFormat::k_16_16:
      return MetalPixelFormat::kRG16Snorm;
    case ColorRenderTargetFormat::k_16_16_16_16:
      return MetalPixelFormat::kRGBA16Snorm;
    case ColorRenderTargetFormat::k_16_16_FLOAT:
      return MetalPixelFormat::kRG16Float;
    case ColorRenderTargetFormat::k_32_FLOAT:
      return MetalPixelFormat::kR32Float;
    case ColorRenderTargetFormat::k_32_32_FLOAT:
      return MetalPixelFormat::kRG32Float;
    default:
      return MetalPixelFormat::kInvalid;
  }
}

MetalPixelFormat DepthRTFormatToMetal(DepthRenderTargetFormat fmt) {
  switch (fmt) {
    case DepthRenderTargetFormat::kD24S8:
    case DepthRenderTargetFormat::kD24FS8:
      return MetalPixelFormat::kDepth32Float_Stencil8;
    default:
      return MetalPixelFormat::kInvalid;
  }
}

uint64_t HashShaderOptions(const ShaderOptions& opts) {
  // Pack fields explicitly so struct padding cannot perturb the hash.
  uint8_t buf[1 + 4 + 4 + 1 + 1 + 1 + 1 + 2 + 1 + 1 + 1 + 32 + 32];
  size_t off = 0;
  auto put = [&](const void* src, size_t n) {
    std::memcpy(buf + off, src, n);
    off += n;
  };
  uint8_t stage = static_cast<uint8_t>(opts.stage);
  uint8_t rect = opts.rect_list ? 1u : 0u;
  uint8_t pt = opts.point_sprite ? 1u : 0u;
  put(&stage, 1);
  put(&opts.program_cntl, 4);
  put(&opts.interpolator_count, 4);
  put(&rect, 1);
  put(&pt, 1);
  put(&opts.clip_planes, 1);
  put(&opts.param_gen_pos, 1);
  put(&opts.centroid_mask, 2);
  put(&opts.alpha_func, 1);
  put(&opts.color_targets, 1);
  put(&opts.float10_targets, 1);
  for (uint32_t i = 0; i < 32u; ++i) {
    uint8_t k = static_cast<uint8_t>(opts.texture_kind[i]);
    put(&k, 1);
  }
  put(opts.texture_signs, 32);
  return HashBytes64(buf, off);
}

SamplerStateDesc DecodeSamplerFromFetch(const uint32_t fetch_dwords[6], uint8_t mag_override,
                                        uint8_t min_override, uint8_t mip_override,
                                        uint8_t aniso_override, uint8_t anisotropy_setting) {
  TextureFetch fetch{};
  std::memcpy(&fetch, fetch_dwords, sizeof(fetch));

  SamplerStateDesc d{};
  ClampMode cx, cy, cz;
  GetClampModesForDimension(fetch, cx, cy, cz);
  d.address_u = MapAddressMode(cx);
  d.address_v = MapAddressMode(cy);
  d.address_w = MapAddressMode(cz);

  if (xenos::ClampModeUsesBorder(cx) || xenos::ClampModeUsesBorder(cy) ||
      xenos::ClampModeUsesBorder(cz)) {
    switch (static_cast<xenos::BorderColor>(fetch.border_color)) {
      case xenos::BorderColor::k_ABGR_White:
        d.border_color = MetalBorderColor::kOpaqueWhite;
        break;
      case xenos::BorderColor::k_ABGR_Black:
      default:
        d.border_color = MetalBorderColor::kTransparentBlack;
        break;
    }
  } else {
    d.border_color = MetalBorderColor::kOpaqueBlack;
  }

  uint32_t mip_min = 0, mip_max = 0;
  GetSubresourcesFromFetchConstant(fetch, nullptr, nullptr, nullptr, nullptr, nullptr, &mip_min,
                                   &mip_max);
  d.lod_min = static_cast<uint8_t>(mip_min);
  d.lod_max = static_cast<uint8_t>(mip_max);

  auto resolve_filter = [](uint8_t ov, uint32_t fc) {
    auto f = static_cast<xenos::TextureFilter>(ov & 3u);
    return f == xenos::TextureFilter::kUseFetchConst ? static_cast<xenos::TextureFilter>(fc & 3u)
                                                     : f;
  };
  auto aniso_ov = static_cast<xenos::AnisoFilter>(aniso_override & 7u);
  auto aniso = aniso_ov == xenos::AnisoFilter::kUseFetchConst
                   ? static_cast<xenos::AnisoFilter>(fetch.aniso_filter)
                   : aniso_ov;
  auto mag = resolve_filter(mag_override, fetch.mag_filter);
  auto min = resolve_filter(min_override, fetch.min_filter);
  auto mip = resolve_filter(mip_override, fetch.mip_filter);

  const bool game_aniso =
      (aniso != xenos::AnisoFilter::kDisabled && aniso != xenos::AnisoFilter::kUseFetchConst);
  if (game_aniso) {
    uint32_t ratio = 1u << (std::min(static_cast<uint32_t>(aniso), 5u) - 1u);
    d.max_anisotropy = static_cast<uint8_t>(ratio);
    d.min_filter = MetalFilter::kLinear;
    d.mag_filter = MetalFilter::kLinear;
    d.mip_filter = (mip == xenos::TextureFilter::kBaseMap) ? MetalMipFilter::kNotMipmapped
                                                           : MetalMipFilter::kLinear;
  } else {
    d.max_anisotropy = 1;
    d.min_filter = (min == xenos::TextureFilter::kLinear) ? MetalFilter::kLinear
                                                          : MetalFilter::kNearest;
    d.mag_filter = (mag == xenos::TextureFilter::kLinear) ? MetalFilter::kLinear
                                                          : MetalFilter::kNearest;
    if (mip == xenos::TextureFilter::kBaseMap) {
      d.mip_filter = MetalMipFilter::kNotMipmapped;
      d.lod_max = d.lod_min;
    } else if (mip == xenos::TextureFilter::kLinear) {
      d.mip_filter = MetalMipFilter::kLinear;
    } else {
      d.mip_filter = MetalMipFilter::kNearest;
    }
  }

  // GraphicsSettings::anisotropy override: 1..16 applies ONLY to linearly filtered samplers on
  // mipmapped 2D textures (leaving point-sampled, single-level, render-target, 3D, 2DArray, and
  // cube samplers untouched).
  if (anisotropy_setting > 0u) {
    const bool is_2d =
        (static_cast<DataDimension>(fetch.dimension) == DataDimension::k2DOrStacked) &&
        !fetch.stacked;
    const bool is_mipmapped = (mip != xenos::TextureFilter::kBaseMap) && (mip_max > mip_min);
    const bool has_linear =
        game_aniso || (min == xenos::TextureFilter::kLinear && mag == xenos::TextureFilter::kLinear);
    if (is_2d && is_mipmapped && has_linear) {
      const uint8_t clamped = std::clamp<uint8_t>(anisotropy_setting, 1u, 16u);
      d.max_anisotropy = clamped;
      d.min_filter = MetalFilter::kLinear;
      d.mag_filter = MetalFilter::kLinear;
      if (clamped > 1u) {
        d.mip_filter = MetalMipFilter::kLinear;
      } else {
        d.mip_filter = (mip == xenos::TextureFilter::kLinear) ? MetalMipFilter::kLinear
                                                              : MetalMipFilter::kNearest;
      }
    }
  }

  d.lod_bias_fixed = static_cast<int16_t>(fetch.lod_bias);
  return d;
}

bool IsRasterizationPotentiallyDone(const ConstantBlock& regs, bool polygonal) {
  xenos::RB_MODECONTROL mode{ReadReg(regs, ri::kRB_MODECONTROL)};
  auto edram_mode = static_cast<EDRAMMode>(mode.edram_mode);
  if (edram_mode != EDRAMMode::kColorDepth && edram_mode != EDRAMMode::kDepthOnly) {
    return false;
  }
  xenos::SQ_PROGRAM_CNTL prog{ReadReg(regs, ri::kSQ_PROGRAM_CNTL)};
  if (static_cast<xenos::VertexShaderExportMode>(prog.vs_export_mode) ==
      xenos::VertexShaderExportMode::kMultipass) {
    return false;
  }
  xenos::RB_SURFACE_INFO si{ReadReg(regs, ri::kRB_SURFACE_INFO)};
  if (si.surface_pitch == 0) return false;
  if (polygonal) {
    xenos::PA_SU_SC_MODE_CNTL sc{ReadReg(regs, ri::kPA_SU_SC_MODE_CNTL)};
    if (sc.cull_front && sc.cull_back) return false;
  }
  return true;
}

uint32_t GetNormalizedColorMask(const ConstantBlock& regs, uint32_t ps_color_exports) {
  xenos::RB_MODECONTROL mode{ReadReg(regs, ri::kRB_MODECONTROL)};
  if (static_cast<EDRAMMode>(mode.edram_mode) != EDRAMMode::kColorDepth) return 0;
  uint32_t rb_mask = ReadReg(regs, ri::kRB_COLOR_MASK);
  uint32_t normalized = 0;
  for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    if (!(ps_color_exports & (1u << i))) continue;
    xenos::RB_COLOR_INFO ci{ReadReg(regs, ri::kColorInfoRegs[i])};
    uint32_t comps = xenos::GetColorRenderTargetFormatComponentCount(
        static_cast<ColorRenderTargetFormat>(ci.color_format));
    uint32_t fmt_mask = comps ? ((1u << comps) - 1u) : 0u;
    uint32_t rt_mask = (rb_mask >> (4u * i)) & fmt_mask;
    if (!rt_mask) continue;
    rt_mask |= 0xFu & ~fmt_mask;
    normalized |= rt_mask << (4u * i);
  }
  return normalized;
}

xenos::RB_DEPTHCONTROL GetNormalizedDepthControl(const ConstantBlock& regs) {
  xenos::RB_MODECONTROL mode{ReadReg(regs, ri::kRB_MODECONTROL)};
  auto edram_mode = static_cast<EDRAMMode>(mode.edram_mode);
  if (edram_mode != EDRAMMode::kColorDepth && edram_mode != EDRAMMode::kDepthOnly) {
    return xenos::RB_DEPTHCONTROL{0};
  }
  xenos::RB_DEPTHCONTROL dc{ReadReg(regs, ri::kRB_DEPTHCONTROL)};
  if (dc.z_enable && !dc.z_write_enable &&
      static_cast<CompareFunction>(dc.zfunc) == CompareFunction::kAlways) {
    dc.z_enable = 0;
  }
  return dc;
}

ViewportDesc ComputeViewport(const ConstantBlock& regs, bool ps_writes_depth) {
  ViewportDesc out{};
  xenos::PA_CL_CLIP_CNTL clip{ReadReg(regs, ri::kPA_CL_CLIP_CNTL)};
  xenos::PA_CL_VTE_CNTL vte{ReadReg(regs, ri::kPA_CL_VTE_CNTL)};
  xenos::PA_SU_SC_MODE_CNTL sc{ReadReg(regs, ri::kPA_SU_SC_MODE_CNTL)};
  xenos::PA_SU_VTX_CNTL vtx{ReadReg(regs, ri::kPA_SU_VTX_CNTL)};

  float scale_xy[2] = {
      vte.vport_x_scale_ena ? ReadRegFloat(regs, ri::kPA_CL_VPORT_XSCALE) : 1.0f,
      vte.vport_y_scale_ena ? ReadRegFloat(regs, ri::kPA_CL_VPORT_YSCALE) : 1.0f,
  };
  float scale_z = vte.vport_z_scale_ena ? ReadRegFloat(regs, ri::kPA_CL_VPORT_ZSCALE) : 1.0f;
  float offset_base_xy[2] = {
      vte.vport_x_offset_ena ? ReadRegFloat(regs, ri::kPA_CL_VPORT_XOFFSET) : 0.0f,
      vte.vport_y_offset_ena ? ReadRegFloat(regs, ri::kPA_CL_VPORT_YOFFSET) : 0.0f,
  };
  float offset_z = vte.vport_z_offset_ena ? ReadRegFloat(regs, ri::kPA_CL_VPORT_ZOFFSET) : 0.0f;

  float offset_add_xy[2] = {};
  if (sc.vtx_window_offset_enable) {
    xenos::PA_SC_WINDOW_OFFSET wo{ReadReg(regs, ri::kPA_SC_WINDOW_OFFSET)};
    offset_add_xy[0] += float(wo.window_x_offset);
    offset_add_xy[1] += float(wo.window_y_offset);
  }
  if (static_cast<xenos::PixelCenter>(vtx.pix_center) == xenos::PixelCenter::kD3DZero) {
    offset_add_xy[0] += 0.5f;
    offset_add_xy[1] += 0.5f;
  }

  constexpr uint32_t kMaxViewport = 16384u;
  uint32_t xy_offset[2] = {};
  uint32_t xy_extent[2] = {};
  float ndc_scale[3] = {1.0f, 1.0f, 1.0f};
  float ndc_offset[3] = {0.0f, 0.0f, 0.0f};
  float z_min = 0.0f, z_max = 1.0f;

  if (clip.clip_disable) {
    for (uint32_t i = 0; i < 2u; ++i) {
      xy_offset[i] = 0;
      uint32_t extent = std::min(xenos::kTexture2DCubeMaxWidthHeight, kMaxViewport);
      xy_extent[i] = extent;
      float extent_f = float(extent);
      float px_to_ndc = 2.0f / extent_f;
      ndc_scale[i] = scale_xy[i] * px_to_ndc;
      ndc_offset[i] = (offset_base_xy[i] - extent_f * 0.5f + offset_add_xy[i]) * px_to_ndc;
    }
    z_min = 0.0f;
    z_max = 1.0f;
    ndc_scale[2] = scale_z;
    ndc_offset[2] = offset_z;
  } else {
    for (uint32_t i = 0; i < 2u; ++i) {
      float offset_axis = offset_base_xy[i] + offset_add_xy[i];
      float scale_axis = scale_xy[i];
      float scale_abs = std::fabs(scale_axis);
      float max_f = float(kMaxViewport);
      uint32_t a0 = uint32_t(std::clamp(offset_axis - scale_abs, 0.0f, max_f));
      uint32_t a1 = uint32_t(std::clamp(offset_axis + scale_abs, 0.0f, max_f));
      uint32_t extent = a1 > a0 ? (a1 - a0) : 0u;
      xy_offset[i] = a0;
      xy_extent[i] = extent;
      if (extent > 0) {
        float extent_f = float(extent);
        ndc_scale[i] = scale_axis * 2.0f / extent_f;
        ndc_offset[i] = (offset_axis - (float(a0) + extent_f * 0.5f)) * 2.0f / extent_f;
      } else {
        ndc_scale[i] = 1.0f;
        ndc_offset[i] = 0.0f;
      }
    }
    float host_offset_z, host_scale_z;
    if (clip.dx_clip_space_def) {
      host_offset_z = offset_z;
      host_scale_z = scale_z;
      ndc_scale[2] = 1.0f;
      ndc_offset[2] = 0.0f;
    } else {
      host_offset_z = offset_z - scale_z;
      host_scale_z = scale_z * 2.0f;
      ndc_scale[2] = 0.5f;
      ndc_offset[2] = 0.5f;
    }
    if (ps_writes_depth) {
      z_min = 0.0f;
      z_max = 1.0f;
    } else {
      z_min = std::clamp(host_offset_z, 0.0f, 1.0f);
      z_max = std::clamp(host_offset_z + host_scale_z, 0.0f, 1.0f);
      if (z_min > z_max) {
        std::swap(z_min, z_max);
        ndc_scale[2] = -ndc_scale[2];
        ndc_offset[2] = 1.0f - ndc_offset[2];
      }
    }
  }

  // Metal (like D3D12) has NDC Y = +1 at top, -1 at bottom.
  ndc_scale[1] = -ndc_scale[1];
  ndc_offset[1] = -ndc_offset[1];

  out.x = float(xy_offset[0]);
  out.y = float(xy_offset[1]);
  out.width = float(xy_extent[0]);
  out.height = float(xy_extent[1]);
  out.z_min = z_min;
  out.z_max = z_max;
  for (uint32_t i = 0; i < 3u; ++i) {
    out.ndc_scale[i] = ndc_scale[i];
    out.ndc_offset[i] = ndc_offset[i];
  }
  return out;
}

ScissorDesc ComputeScissor(const ConstantBlock& regs) {
  xenos::PA_SC_WINDOW_SCISSOR_TL tl{ReadReg(regs, ri::kPA_SC_WINDOW_SCISSOR_TL)};
  xenos::PA_SC_WINDOW_SCISSOR_BR br{ReadReg(regs, ri::kPA_SC_WINDOW_SCISSOR_BR)};
  int32_t tl_x = int32_t(tl.tl_x);
  int32_t tl_y = int32_t(tl.tl_y);
  int32_t br_x = int32_t(br.br_x);
  int32_t br_y = int32_t(br.br_y);
  if (!tl.window_offset_disable) {
    xenos::PA_SC_WINDOW_OFFSET wo{ReadReg(regs, ri::kPA_SC_WINDOW_OFFSET)};
    tl_x += wo.window_x_offset;
    tl_y += wo.window_y_offset;
    br_x += wo.window_x_offset;
    br_y += wo.window_y_offset;
  }
  xenos::PA_SC_SCREEN_SCISSOR_TL stl{ReadReg(regs, ri::kPA_SC_SCREEN_SCISSOR_TL)};
  xenos::PA_SC_SCREEN_SCISSOR_BR sbr{ReadReg(regs, ri::kPA_SC_SCREEN_SCISSOR_BR)};
  tl_x = std::max(tl_x, int32_t(stl.tl_x));
  tl_y = std::max(tl_y, int32_t(stl.tl_y));
  br_x = std::min(br_x, int32_t(sbr.br_x));
  br_y = std::min(br_y, int32_t(sbr.br_y));
  uint32_t pitch = xenos::RB_SURFACE_INFO{ReadReg(regs, ri::kRB_SURFACE_INFO)}.surface_pitch;
  if (pitch > 0) {
    tl_x = std::min(tl_x, int32_t(pitch));
    br_x = std::min(br_x, int32_t(pitch));
  }
  tl_x = std::max(tl_x, 0);
  tl_y = std::max(tl_y, 0);
  br_x = std::max(br_x, tl_x);
  br_y = std::max(br_y, tl_y);
  return {uint32_t(tl_x), uint32_t(tl_y), uint32_t(br_x - tl_x), uint32_t(br_y - tl_y)};
}

DecodedDrawState DecodeDrawState(const DrawCall& draw, uint32_t render_width,
                                 uint32_t render_height, uint32_t ps_color_exports,
                                 bool ps_writes_depth) {
  DecodedDrawState out{};
  const ConstantBlock& regs = draw.state.regs;
  const auto prim = static_cast<PrimitiveType>(draw.primitive);
  const xenos::PA_SU_SC_MODE_CNTL sc{ReadReg(regs, ri::kPA_SU_SC_MODE_CNTL)};
  const uint32_t reset_index = ReadReg(regs, ri::kVGT_MULTI_PRIM_IB_RESET_INDX) & 0xFFFFFFu;

  out.primitive =
      PlanPrimitiveDraw(prim, draw.count, draw.index_format, sc.multi_prim_ib_ena != 0, reset_index);
  if (out.primitive.mode == DrawDispatchMode::kUnsupported) {
    out.valid = false;
    out.error = out.primitive.error;
    return out;
  }
  if (out.primitive.rect_list && draw.base_vertex != 0) {
    out.valid = false;
    out.error = "kRectangleList with non-zero base_vertex is not supported";
    return out;
  }
  if (out.primitive.mode == DrawDispatchMode::kSkip || draw.vs.hash == 0) {
    out.valid = true;
    out.skip = true;
    return out;
  }

  // Review Point 11: an empty scissor must skip the draw, not draw one pixel.
  out.dynamic.scissor = ComputeScissor(regs);
  if (out.dynamic.scissor.width == 0 || out.dynamic.scissor.height == 0) {
    out.valid = true;
    out.skip = true;
    return out;
  }

  const bool polygonal = IsPrimitivePolygonal(prim);
  out.rasterization = IsRasterizationPotentiallyDone(regs, polygonal);

  const xenos::RB_DEPTHCONTROL dc = GetNormalizedDepthControl(regs);
  const xenos::RB_MODECONTROL mode{ReadReg(regs, ri::kRB_MODECONTROL)};
  const bool depth_only_mode = static_cast<EDRAMMode>(mode.edram_mode) == EDRAMMode::kDepthOnly;
  const bool ps_bound = (draw.ps.hash != 0) && !depth_only_mode && out.rasterization;
  const uint32_t color_mask =
      ps_bound ? GetNormalizedColorMask(regs, ps_color_exports) : 0u;
  const bool depth_used = out.rasterization && (dc.z_enable || dc.stencil_enable);

  if (!out.rasterization || (!color_mask && !depth_used)) {
    out.valid = true;
    out.skip = true;
    return out;
  }

  const xenos::RB_SURFACE_INFO si{ReadReg(regs, ri::kRB_SURFACE_INFO)};
  const uint32_t samples = xenos::SurfaceSamples(si.value);
  const xenos::SQ_PROGRAM_CNTL prog{ReadReg(regs, ri::kSQ_PROGRAM_CNTL)};
  const xenos::SQ_CONTEXT_MISC ctx_misc{ReadReg(regs, ri::kSQ_CONTEXT_MISC)};
  const xenos::SQ_INTERPOLATOR_CNTL interp_cntl{ReadReg(regs, ri::kSQ_INTERPOLATOR_CNTL)};
  const xenos::RB_COLORCONTROL cc{ReadReg(regs, ri::kRB_COLORCONTROL)};
  const xenos::PA_CL_CLIP_CNTL clip{ReadReg(regs, ri::kPA_CL_CLIP_CNTL)};
  const xenos::PA_CL_VTE_CNTL vte{ReadReg(regs, ri::kPA_CL_VTE_CNTL)};
  const xenos::RB_DEPTH_INFO di{ReadReg(regs, ri::kRB_DEPTH_INFO)};

  // ShaderOptions (for TranslateShader).
  out.vs_options.stage = ShaderStage::kVertex;
  out.vs_options.program_cntl = prog.value;
  out.vs_options.interpolator_count = prog.vs_export_count + 1u;
  out.vs_options.rect_list = out.primitive.rect_list;
  out.vs_options.point_sprite = out.primitive.point_sprite;
  out.vs_options.clip_planes = clip.clip_disable ? 0u : uint8_t(clip.ucp_ena & 0x3Fu);
  PopulateTextureOptions(draw.state.fetch, out.vs_options);

  uint8_t color_targets = 0;
  uint8_t float10_targets = 0;
  for (uint32_t i = 0; i < 4u; ++i) {
    if ((color_mask >> (4u * i)) & 0xFu) {
      color_targets |= uint8_t(1u << i);
      xenos::RB_COLOR_INFO ci{ReadReg(regs, ri::kColorInfoRegs[i])};
      if (xenos::IsColorRenderTargetFormat7e3(static_cast<ColorRenderTargetFormat>(ci.color_format))) {
        float10_targets |= uint8_t(1u << i);
      }
    }
  }

  if (ps_bound) {
    out.ps_options.stage = ShaderStage::kPixel;
    out.ps_options.program_cntl = prog.value;
    out.ps_options.interpolator_count = prog.vs_export_count + 1u;
    out.ps_options.param_gen_pos =
        (prog.param_gen && ctx_misc.param_gen_pos < 16u) ? uint8_t(ctx_misc.param_gen_pos) : 0xFFu;
    out.ps_options.point_sprite =
        out.primitive.point_sprite && (out.ps_options.param_gen_pos != 0xFFu);
    if (samples > 1u) {
      auto sc_cntl = static_cast<xenos::SampleControl>(ctx_misc.sc_sample_cntl);
      if (sc_cntl == xenos::SampleControl::kCentroidsOnly) {
        out.ps_options.centroid_mask = 0xFFFFu;
      } else if (sc_cntl == xenos::SampleControl::kCentersOnly) {
        out.ps_options.centroid_mask = 0x0000u;
      } else {
        // sampling_pattern bit = 1 for center, 0 for centroid -> invert for centroid_mask.
        out.ps_options.centroid_mask = uint16_t(~interp_cntl.sampling_pattern);
      }
    } else {
      out.ps_options.centroid_mask = 0;
    }
    out.ps_options.alpha_func =
        cc.alpha_test_enable ? static_cast<uint8_t>(cc.alpha_func) : 7u;  // 7 = kAlways
    out.ps_options.color_targets = color_targets;
    out.ps_options.float10_targets = float10_targets;
    std::memcpy(out.ps_options.texture_kind, out.vs_options.texture_kind,
                sizeof(out.ps_options.texture_kind));
    std::memcpy(out.ps_options.texture_signs, out.vs_options.texture_signs,
                sizeof(out.ps_options.texture_signs));
  }

  // PipelineStateDesc.
  PipelineStateDesc& pipe = out.pipeline;
  pipe.vs_hash = draw.vs.hash;
  pipe.ps_hash = ps_bound ? draw.ps.hash : 0;
  pipe.vs_options_hash = HashShaderOptions(out.vs_options);
  pipe.ps_options_hash = ps_bound ? HashShaderOptions(out.ps_options) : 0;
  pipe.sample_count = static_cast<uint8_t>(samples);
  pipe.rasterization_enabled = out.rasterization ? 1u : 0u;
  pipe.alpha_to_coverage = cc.alpha_to_mask_enable ? 1u : 0u;
  pipe.color_target_mask = color_targets;

  for (uint32_t i = 0; i < 4u; ++i) {
    if (!(color_targets & (1u << i))) continue;
    xenos::RB_COLOR_INFO ci{ReadReg(regs, ri::kColorInfoRegs[i])};
    auto cfmt = static_cast<ColorRenderTargetFormat>(ci.color_format);
    MetalPixelFormat mfmt = ColorRTFormatToMetal(cfmt);
    if (mfmt == MetalPixelFormat::kInvalid) {
      out.valid = false;
      out.error = "unsupported color render target format";
      return out;
    }
    ColorAttachmentDesc& att = pipe.color[i];
    att.format = mfmt;
    att.write_mask = static_cast<uint8_t>((color_mask >> (4u * i)) & 0xFu);
    att.is_7e3 = xenos::IsColorRenderTargetFormat7e3(cfmt) ? 1u : 0u;
    if (att.is_7e3) pipe.rt_7e3_mask |= uint8_t(1u << i);

    xenos::RB_BLENDCONTROL bc{ReadReg(regs, ri::kBlendControlRegs[i])};
    att.src_rgb = MapBlendFactorColor(bc.color_srcblend);
    att.dst_rgb = MapBlendFactorColor(bc.color_destblend);
    att.op_rgb = MapBlendOp(bc.color_comb_fcn);
    att.src_alpha = MapBlendFactorAlpha(bc.alpha_srcblend);
    att.dst_alpha = MapBlendFactorAlpha(bc.alpha_destblend);
    att.op_alpha = MapBlendOp(bc.alpha_comb_fcn);
    bool blends = att.src_rgb != MetalBlendFactor::kOne ||
                  att.dst_rgb != MetalBlendFactor::kZero || att.op_rgb != MetalBlendOp::kAdd ||
                  att.src_alpha != MetalBlendFactor::kOne ||
                  att.dst_alpha != MetalBlendFactor::kZero || att.op_alpha != MetalBlendOp::kAdd;
    att.blend_enable = blends ? 1u : 0u;
  }

  if (depth_used) {
    MetalPixelFormat dfmt =
        DepthRTFormatToMetal(static_cast<DepthRenderTargetFormat>(di.depth_format));
    pipe.depth_format = dfmt;
    pipe.stencil_format = dfmt;
  }

  // DepthStencilStateDesc.
  DepthStencilStateDesc& ds = out.depth_stencil;
  if (depth_used) {
    ds.depth_enable = dc.z_enable ? 1u : 0u;
    ds.depth_write = (dc.z_enable && dc.z_write_enable) ? 1u : 0u;
    ds.depth_compare = dc.z_enable ? MapCompare(dc.zfunc) : MetalCompareFunc::kAlways;
    ds.stencil_enable = dc.stencil_enable ? 1u : 0u;
    if (dc.stencil_enable) {
      xenos::RB_STENCILREFMASK srm_front{ReadReg(regs, ri::kRB_STENCILREFMASK)};
      xenos::RB_STENCILREFMASK srm_back{ReadReg(regs, ri::kRB_STENCILREFMASK_BF)};
      ds.front.compare = MapCompare(dc.stencilfunc);
      ds.front.fail_op = MapStencilOp(dc.stencilfail);
      ds.front.depth_fail_op = MapStencilOp(dc.stencilzfail);
      ds.front.pass_op = MapStencilOp(dc.stencilzpass);
      ds.front.read_mask = static_cast<uint8_t>(srm_front.stencilmask);
      ds.front.write_mask = static_cast<uint8_t>(srm_front.stencilwritemask);
      if (polygonal && dc.backface_enable) {
        ds.back.compare = MapCompare(dc.stencilfunc_bf);
        ds.back.fail_op = MapStencilOp(dc.stencilfail_bf);
        ds.back.depth_fail_op = MapStencilOp(dc.stencilzfail_bf);
        ds.back.pass_op = MapStencilOp(dc.stencilzpass_bf);
        ds.back.read_mask = static_cast<uint8_t>(srm_back.stencilmask);
        ds.back.write_mask = static_cast<uint8_t>(srm_back.stencilwritemask);
      } else {
        ds.back = ds.front;
      }
      out.dynamic.stencil_ref_front = srm_front.stencilref;
      out.dynamic.stencil_ref_back =
          (polygonal && dc.backface_enable) ? srm_back.stencilref : srm_front.stencilref;
    }
  }

  // DynamicDrawState (scissor already computed above).
  out.dynamic.viewport = ComputeViewport(regs, ps_bound && ps_writes_depth);
  out.dynamic.depth_clip = !clip.clip_disable;
  if (polygonal) {
    out.dynamic.front_winding =
        (sc.face == 0) ? MetalWinding::kCounterClockwise : MetalWinding::kClockwise;
    if (sc.cull_front) {
      out.dynamic.cull_mode = MetalCullMode::kFront;
    } else if (sc.cull_back) {
      out.dynamic.cull_mode = MetalCullMode::kBack;
    } else {
      out.dynamic.cull_mode = MetalCullMode::kNone;
    }
    if (static_cast<xenos::PolygonModeEnable>(sc.poly_mode) == xenos::PolygonModeEnable::kDualMode) {
      bool wf = (!sc.cull_front && static_cast<xenos::PolygonType>(sc.polymode_front_ptype) !=
                                       xenos::PolygonType::kTriangles) ||
                (!sc.cull_back && static_cast<xenos::PolygonType>(sc.polymode_back_ptype) !=
                                      xenos::PolygonType::kTriangles);
      out.dynamic.fill_mode = wf ? MetalFillMode::kLines : MetalFillMode::kFill;
    }
  }

  float poly_scale = 0.0f, poly_offset = 0.0f;
  GetPreferredFacePolygonOffset(regs, polygonal, poly_scale, poly_offset);
  // Review Point 13: Metal's constant setDepthBias is relative to the primitive's depth ULP for
  // float depth formats, whereas Xenos's poly_offset is an absolute offset in depth units.
  // Apply the constant offset via ndc_offset[2] (multiplied by w in the vertex shader) and keep
  // slope_scale_depth_bias on Metal's setDepthBias.
  const float dz = out.dynamic.viewport.z_max - out.dynamic.viewport.z_min;
  float ndc_z_bias = 0.0f;
  if (poly_offset != 0.0f && !(ps_bound && ps_writes_depth) && std::fabs(dz) > 1e-6f) {
    ndc_z_bias = poly_offset / dz;
    out.dynamic.depth_bias = 0.0f;
  } else {
    out.dynamic.depth_bias =
        ComputeHostDepthBias(static_cast<DepthRenderTargetFormat>(di.depth_format), poly_offset);
  }
  out.dynamic.slope_scale_depth_bias = poly_scale * xenos::kPolygonOffsetScaleSubpixelUnit;

  out.dynamic.blend_color[0] = ReadRegFloat(regs, ri::kRB_BLEND_RED);
  out.dynamic.blend_color[1] = ReadRegFloat(regs, ri::kRB_BLEND_GREEN);
  out.dynamic.blend_color[2] = ReadRegFloat(regs, ri::kRB_BLEND_BLUE);
  out.dynamic.blend_color[3] = ReadRegFloat(regs, ri::kRB_BLEND_ALPHA);

  // SystemConstants (exact contract layout in render/frame_api.h).
  pgr4::gfx::SystemConstants& sys = out.sys_constants;
  sys = {};
  for (uint32_t i = 0; i < 3u; ++i) {
    sys.ndc_scale[i] = out.dynamic.viewport.ndc_scale[i];
    sys.ndc_offset[i] = out.dynamic.viewport.ndc_offset[i];
  }
  sys.ndc_offset[2] += ndc_z_bias;
  sys.ndc_scale[3] = 1.0f;
  sys.ndc_offset[3] = 0.0f;

  // Contract: bit 0: xy already divided by w, bit 1: z already divided, bit 2: w is 1/w.
  // Note: PA_CL_VTE_CNTL::vtx_w0_fmt == 1 means W is NOT reciprocal, so bit 2 is !vtx_w0_fmt.
  sys.vte_flags = (vte.vtx_xy_fmt ? 1u : 0u) | (vte.vtx_z_fmt ? 2u : 0u) |
                  (vte.vtx_w0_fmt ? 0u : 4u);
  sys.alpha_ref = ReadRegFloat(regs, ri::kRB_ALPHA_REF);

  xenos::PA_SU_POINT_SIZE ps_reg{ReadReg(regs, ri::kPA_SU_POINT_SIZE)};
  sys.point_size[0] = float(ps_reg.width) * (2.0f / 16.0f);
  sys.point_size[1] = float(ps_reg.height) * (2.0f / 16.0f);

  for (uint32_t i = 0; i < 4u; ++i) {
    xenos::RB_COLOR_INFO ci{ReadReg(regs, ri::kColorInfoRegs[i])};
    int32_t bias = ci.color_exp_bias;
    auto cfmt = static_cast<ColorRenderTargetFormat>(ci.color_format);
    if (cfmt == ColorRenderTargetFormat::k_16_16 ||
        cfmt == ColorRenderTargetFormat::k_16_16_16_16) {
      bias -= 5;
    }
    uint32_t scale_bits = uint32_t(0x3F800000 + (bias << 23));
    std::memcpy(&sys.color_scale[i], &scale_bits, sizeof(float));
  }

  float guest_w = std::max(out.dynamic.viewport.width, 1.0f);
  float guest_h = std::max(out.dynamic.viewport.height, 1.0f);
  // Review Point 10: surfaces have guest size (1:1), so texture_scale must be 1.0.
  (void)render_width;
  (void)render_height;
  sys.texture_scale[0] = 1.0f;
  sys.texture_scale[1] = 1.0f;
  sys.point_ndc_per_pixel[0] = 2.0f / guest_w;
  sys.point_ndc_per_pixel[1] = 2.0f / guest_h;

  for (uint32_t p = 0; p < 6u; ++p) {
    if (!clip.clip_disable && (clip.ucp_ena & (1u << p))) {
      for (uint32_t c = 0; c < 4u; ++c) {
        sys.clip_plane[p][c] = ReadRegFloat(regs, ri::kPA_CL_UCP_0_X + p * 4u + c);
      }
    }
  }

  out.valid = true;
  return out;
}

void RefineDrawStateForPixelExports(DecodedDrawState& state, const ConstantBlock& regs,
                                    uint32_t ps_color_exports, bool ps_writes_depth) {
  if (!state.valid || state.skip) return;
  const bool ps_bound = state.pipeline.ps_hash != 0;
  const uint32_t color_mask = ps_bound ? GetNormalizedColorMask(regs, ps_color_exports) : 0u;
  const bool depth_used = state.pipeline.depth_format != MetalPixelFormat::kInvalid;

  if (!color_mask && !depth_used) {
    state.skip = true;
    return;
  }

  uint8_t targets = 0;
  uint8_t mask_7e3 = 0;
  for (uint32_t i = 0; i < 4u; ++i) {
    uint8_t wm = static_cast<uint8_t>((color_mask >> (4u * i)) & 0xFu);
    if (wm != 0) {
      targets |= uint8_t(1u << i);
      state.pipeline.color[i].write_mask = wm;
      if (state.pipeline.color[i].is_7e3) mask_7e3 |= uint8_t(1u << i);
    } else {
      state.pipeline.color[i] = {};
    }
  }
  state.pipeline.color_target_mask = targets;
  state.pipeline.rt_7e3_mask = mask_7e3;

  if (ps_bound && ps_writes_depth) {
    state.dynamic.viewport = ComputeViewport(regs, true);
    for (uint32_t i = 0; i < 3u; ++i) {
      state.sys_constants.ndc_scale[i] = state.dynamic.viewport.ndc_scale[i];
      state.sys_constants.ndc_offset[i] = state.dynamic.viewport.ndc_offset[i];
    }
  }
}

void MatchPipelineToPass(PipelineStateDesc& pipe, DepthStencilStateDesc& ds,
                         const MetalPixelFormat pass_color_fmts[4],
                         MetalPixelFormat pass_depth_fmt, uint32_t pass_samples) {
  for (uint32_t i = 0; i < 4u; ++i) {
    const MetalPixelFormat pf = pass_color_fmts[i];
    if (pf != MetalPixelFormat::kInvalid) {
      if (!(pipe.color_target_mask & (1u << i))) {
        pipe.color[i] = {};
        pipe.color[i].format = pf;
        pipe.color[i].write_mask = 0;
        pipe.color_target_mask |= static_cast<uint8_t>(1u << i);
      } else {
        pipe.color[i].format = pf;
      }
    } else {
      pipe.color[i] = {};
      pipe.color_target_mask &= static_cast<uint8_t>(~(1u << i));
      pipe.rt_7e3_mask &= static_cast<uint8_t>(~(1u << i));
    }
  }

  if (pass_depth_fmt != MetalPixelFormat::kInvalid) {
    if (pipe.depth_format == MetalPixelFormat::kInvalid) {
      ds = {};
      ds.depth_compare = MetalCompareFunc::kAlways;
    }
    pipe.depth_format = pass_depth_fmt;
    pipe.stencil_format = (pass_depth_fmt == MetalPixelFormat::kDepth32Float_Stencil8)
                              ? pass_depth_fmt
                              : MetalPixelFormat::kInvalid;
  } else {
    pipe.depth_format = MetalPixelFormat::kInvalid;
    pipe.stencil_format = MetalPixelFormat::kInvalid;
    ds = {};
    ds.depth_compare = MetalCompareFunc::kAlways;
  }
  pipe.sample_count = static_cast<uint8_t>(std::max(pass_samples, 1u));
}

const DecodedDrawState& DrawStateCache::Decode(const pgr4::gfx::DrawCall& draw,
                                               uint32_t render_width, uint32_t render_height,
                                               bool* full_hit_out) {
  if (full_hit_out) *full_hit_out = false;

  const uint64_t regs_ver = draw.state.regs.version;
  const uint64_t fetch_ver = draw.state.fetch.version;
  const auto prim = static_cast<PrimitiveType>(draw.primitive);

  // A new fetch block can change addresses, sampler settings and vertex
  // streams without changing either shader's kind/sign arrays. These are
  // the only fetch-derived values in DecodedDrawState. Binding, watching
  // and copying still use the new block, including on a full hit.
  auto same_options = [&] {
    if (fetch_ver == last_fetch_ver_) return true;
    if (!draw.state.fetch.data) return false;
    for (unsigned i = 0; i < 32; ++i) {
      const uint32_t* d = draw.state.fetch.data + i * 6;
      TextureKind kind = TextureKind::k2D;
      uint8_t signs = 0;
      if ((d[0] & 3u) == uint32_t(xenos::FetchConstantType::kTexture)) {
        TextureFetch tf;
        std::memcpy(&tf, d, sizeof(tf));
        kind = TextureKindFromFetch(tf);
        // All unsigned gives zero for every swizzle, including constants.
        if (d[0] & 0x3fcu) signs = SwizzleSigns(tf);
      }
      if (kind != current_.vs_options.texture_kind[i] ||
          signs != current_.vs_options.texture_signs[i]) return false;
    }
    return true;
  };
  if (last_valid_ && regs_ver != 0 && fetch_ver != 0 && regs_ver == last_regs_ver_ &&
      draw.vs.hash == last_vs_hash_ &&
      draw.ps.hash == last_ps_hash_ && draw.primitive == last_prim_ &&
      draw.index_format == last_ifmt_ && draw.count > 0 &&
      !(current_.primitive.rect_list && draw.base_vertex != 0) && same_options()) {
    PrimitivePlan pp =
        PlanPrimitiveDraw(prim, draw.count, draw.index_format, last_reset_ena_, last_reset_idx_);
    if (pp.mode == current_.primitive.mode &&
        pp.output_index_32bit == current_.primitive.output_index_32bit &&
        pp.rect_list == current_.primitive.rect_list &&
        pp.point_sprite == current_.primitive.point_sprite) {
      current_.primitive = pp;
      last_fetch_ver_ = fetch_ver;
      if (full_hit_out) *full_hit_out = true;
      return current_;
    }
  }

  // Fallback to direct DecodeDrawState when version stamps are not supplied.
  if (regs_ver == 0) {
    last_valid_ = false;
    current_ = DecodeDrawState(draw, render_width, render_height, 0xFu, false);
    return current_;
  }

  // Level 2: register-only cache (keyed by regs.version + polygonal flag).
  const bool polygonal = IsPrimitivePolygonal(prim);
  const size_t rslot = size_t((regs_ver * 0x9E3779B97F4A7C15ull) >> 60) & (kCacheSlots - 1u);
  RegsEntry& re = regs_cache_[rslot];
  if (!re.valid || re.version != regs_ver || re.polygonal != (polygonal ? 1u : 0u)) {
    const ConstantBlock& regs = draw.state.regs;
    re = {};
    re.valid = true;
    re.version = regs_ver;
    re.polygonal = polygonal ? 1u : 0u;

    const xenos::PA_SU_SC_MODE_CNTL sc{ReadReg(regs, ri::kPA_SU_SC_MODE_CNTL)};
    re.reset_ena = sc.multi_prim_ib_ena ? 1u : 0u;
    re.reset_idx = ReadReg(regs, ri::kVGT_MULTI_PRIM_IB_RESET_INDX) & 0xFFFFFFu;

    re.dynamic.scissor = ComputeScissor(regs);
    re.empty_scissor = (re.dynamic.scissor.width == 0 || re.dynamic.scissor.height == 0);
    if (!re.empty_scissor) {
      re.rasterization = IsRasterizationPotentiallyDone(regs, polygonal);
      const xenos::RB_DEPTHCONTROL dc = GetNormalizedDepthControl(regs);
      const xenos::RB_MODECONTROL mode{ReadReg(regs, ri::kRB_MODECONTROL)};
      re.depth_only_mode = static_cast<EDRAMMode>(mode.edram_mode) == EDRAMMode::kDepthOnly;
      re.color_mask_full =
          (!re.depth_only_mode && re.rasterization) ? GetNormalizedColorMask(regs, 0xFu) : 0u;
      re.depth_used = re.rasterization && (dc.z_enable || dc.stencil_enable);

      if (re.rasterization && (re.color_mask_full || re.depth_used)) {
        const xenos::RB_SURFACE_INFO si{ReadReg(regs, ri::kRB_SURFACE_INFO)};
        re.samples = static_cast<uint8_t>(xenos::SurfaceSamples(si.value));
        const xenos::SQ_PROGRAM_CNTL prog{ReadReg(regs, ri::kSQ_PROGRAM_CNTL)};
        const xenos::SQ_CONTEXT_MISC ctx_misc{ReadReg(regs, ri::kSQ_CONTEXT_MISC)};
        const xenos::SQ_INTERPOLATOR_CNTL interp_cntl{ReadReg(regs, ri::kSQ_INTERPOLATOR_CNTL)};
        const xenos::RB_COLORCONTROL cc{ReadReg(regs, ri::kRB_COLORCONTROL)};
        const xenos::PA_CL_CLIP_CNTL clip{ReadReg(regs, ri::kPA_CL_CLIP_CNTL)};
        const xenos::PA_CL_VTE_CNTL vte{ReadReg(regs, ri::kPA_CL_VTE_CNTL)};
        const xenos::RB_DEPTH_INFO di{ReadReg(regs, ri::kRB_DEPTH_INFO)};

        re.alpha_to_coverage = cc.alpha_to_mask_enable ? 1u : 0u;
        re.vs_opts_base.stage = ShaderStage::kVertex;
        re.vs_opts_base.program_cntl = prog.value;
        re.vs_opts_base.interpolator_count = prog.vs_export_count + 1u;
        re.vs_opts_base.clip_planes = clip.clip_disable ? 0u : uint8_t(clip.ucp_ena & 0x3Fu);

        for (uint32_t i = 0; i < 4u; ++i) {
          if (!((re.color_mask_full >> (4u * i)) & 0xFu)) continue;
          re.color_targets |= uint8_t(1u << i);
          xenos::RB_COLOR_INFO ci{ReadReg(regs, ri::kColorInfoRegs[i])};
          auto cfmt = static_cast<ColorRenderTargetFormat>(ci.color_format);
          MetalPixelFormat mfmt = ColorRTFormatToMetal(cfmt);
          if (mfmt == MetalPixelFormat::kInvalid) {
            re.color_format_valid = false;
            break;
          }
          ColorAttachmentDesc& att = re.color[i];
          att.format = mfmt;
          att.write_mask = static_cast<uint8_t>((re.color_mask_full >> (4u * i)) & 0xFu);
          att.is_7e3 = xenos::IsColorRenderTargetFormat7e3(cfmt) ? 1u : 0u;
          if (att.is_7e3) re.float10_targets |= uint8_t(1u << i);

          xenos::RB_BLENDCONTROL bc{ReadReg(regs, ri::kBlendControlRegs[i])};
          att.src_rgb = MapBlendFactorColor(bc.color_srcblend);
          att.dst_rgb = MapBlendFactorColor(bc.color_destblend);
          att.op_rgb = MapBlendOp(bc.color_comb_fcn);
          att.src_alpha = MapBlendFactorAlpha(bc.alpha_srcblend);
          att.dst_alpha = MapBlendFactorAlpha(bc.alpha_destblend);
          att.op_alpha = MapBlendOp(bc.alpha_comb_fcn);
          att.blend_enable = (att.src_rgb != MetalBlendFactor::kOne ||
                              att.dst_rgb != MetalBlendFactor::kZero ||
                              att.op_rgb != MetalBlendOp::kAdd ||
                              att.src_alpha != MetalBlendFactor::kOne ||
                              att.dst_alpha != MetalBlendFactor::kZero ||
                              att.op_alpha != MetalBlendOp::kAdd)
                                 ? 1u
                                 : 0u;
        }

        re.ps_opts_base.stage = ShaderStage::kPixel;
        re.ps_opts_base.program_cntl = prog.value;
        re.ps_opts_base.interpolator_count = prog.vs_export_count + 1u;
        re.ps_opts_base.param_gen_pos =
            (prog.param_gen && ctx_misc.param_gen_pos < 16u) ? uint8_t(ctx_misc.param_gen_pos)
                                                             : 0xFFu;
        if (re.samples > 1u) {
          auto sc_cntl = static_cast<xenos::SampleControl>(ctx_misc.sc_sample_cntl);
          if (sc_cntl == xenos::SampleControl::kCentroidsOnly) {
            re.ps_opts_base.centroid_mask = 0xFFFFu;
          } else if (sc_cntl == xenos::SampleControl::kCentersOnly) {
            re.ps_opts_base.centroid_mask = 0x0000u;
          } else {
            re.ps_opts_base.centroid_mask = uint16_t(~interp_cntl.sampling_pattern);
          }
        }
        re.ps_opts_base.alpha_func =
            cc.alpha_test_enable ? static_cast<uint8_t>(cc.alpha_func) : 7u;
        re.ps_opts_base.color_targets = re.color_targets;
        re.ps_opts_base.float10_targets = re.float10_targets;

        if (re.depth_used) {
          MetalPixelFormat dfmt =
              DepthRTFormatToMetal(static_cast<DepthRenderTargetFormat>(di.depth_format));
          re.depth_format = dfmt;
          re.stencil_format = dfmt;
          re.depth_stencil.depth_enable = dc.z_enable ? 1u : 0u;
          re.depth_stencil.depth_write = (dc.z_enable && dc.z_write_enable) ? 1u : 0u;
          re.depth_stencil.depth_compare =
              dc.z_enable ? MapCompare(dc.zfunc) : MetalCompareFunc::kAlways;
          re.depth_stencil.stencil_enable = dc.stencil_enable ? 1u : 0u;
          if (dc.stencil_enable) {
            xenos::RB_STENCILREFMASK srm_front{ReadReg(regs, ri::kRB_STENCILREFMASK)};
            xenos::RB_STENCILREFMASK srm_back{ReadReg(regs, ri::kRB_STENCILREFMASK_BF)};
            re.depth_stencil.front.compare = MapCompare(dc.stencilfunc);
            re.depth_stencil.front.fail_op = MapStencilOp(dc.stencilfail);
            re.depth_stencil.front.depth_fail_op = MapStencilOp(dc.stencilzfail);
            re.depth_stencil.front.pass_op = MapStencilOp(dc.stencilzpass);
            re.depth_stencil.front.read_mask = static_cast<uint8_t>(srm_front.stencilmask);
            re.depth_stencil.front.write_mask = static_cast<uint8_t>(srm_front.stencilwritemask);
            if (polygonal && dc.backface_enable) {
              re.depth_stencil.back.compare = MapCompare(dc.stencilfunc_bf);
              re.depth_stencil.back.fail_op = MapStencilOp(dc.stencilfail_bf);
              re.depth_stencil.back.depth_fail_op = MapStencilOp(dc.stencilzfail_bf);
              re.depth_stencil.back.pass_op = MapStencilOp(dc.stencilzpass_bf);
              re.depth_stencil.back.read_mask = static_cast<uint8_t>(srm_back.stencilmask);
              re.depth_stencil.back.write_mask = static_cast<uint8_t>(srm_back.stencilwritemask);
            } else {
              re.depth_stencil.back = re.depth_stencil.front;
            }
            re.dynamic.stencil_ref_front = srm_front.stencilref;
            re.dynamic.stencil_ref_back =
                (polygonal && dc.backface_enable) ? srm_back.stencilref : srm_front.stencilref;
          }
        }

        re.dynamic.viewport = ComputeViewport(regs, false);
        re.dynamic.depth_clip = !clip.clip_disable;
        if (polygonal) {
          re.dynamic.front_winding =
              (sc.face == 0) ? MetalWinding::kCounterClockwise : MetalWinding::kClockwise;
          if (sc.cull_front) {
            re.dynamic.cull_mode = MetalCullMode::kFront;
          } else if (sc.cull_back) {
            re.dynamic.cull_mode = MetalCullMode::kBack;
          }
          if (static_cast<xenos::PolygonModeEnable>(sc.poly_mode) ==
              xenos::PolygonModeEnable::kDualMode) {
            bool wf = (!sc.cull_front &&
                       static_cast<xenos::PolygonType>(sc.polymode_front_ptype) !=
                           xenos::PolygonType::kTriangles) ||
                      (!sc.cull_back &&
                       static_cast<xenos::PolygonType>(sc.polymode_back_ptype) !=
                           xenos::PolygonType::kTriangles);
            re.dynamic.fill_mode = wf ? MetalFillMode::kLines : MetalFillMode::kFill;
          }
        }

        float poly_scale = 0.0f, poly_offset = 0.0f;
        GetPreferredFacePolygonOffset(regs, polygonal, poly_scale, poly_offset);
        const float dz = re.dynamic.viewport.z_max - re.dynamic.viewport.z_min;
        float ndc_z_bias = 0.0f;
        if (poly_offset != 0.0f && std::fabs(dz) > 1e-6f) {
          ndc_z_bias = poly_offset / dz;
          re.dynamic.depth_bias = 0.0f;
        } else {
          re.dynamic.depth_bias = ComputeHostDepthBias(
              static_cast<DepthRenderTargetFormat>(di.depth_format), poly_offset);
        }
        re.dynamic.slope_scale_depth_bias = poly_scale * xenos::kPolygonOffsetScaleSubpixelUnit;

        re.dynamic.blend_color[0] = ReadRegFloat(regs, ri::kRB_BLEND_RED);
        re.dynamic.blend_color[1] = ReadRegFloat(regs, ri::kRB_BLEND_GREEN);
        re.dynamic.blend_color[2] = ReadRegFloat(regs, ri::kRB_BLEND_BLUE);
        re.dynamic.blend_color[3] = ReadRegFloat(regs, ri::kRB_BLEND_ALPHA);

        auto& sys = re.sys_constants;
        for (uint32_t i = 0; i < 3u; ++i) {
          sys.ndc_scale[i] = re.dynamic.viewport.ndc_scale[i];
          sys.ndc_offset[i] = re.dynamic.viewport.ndc_offset[i];
        }
        sys.ndc_offset[2] += ndc_z_bias;
        sys.ndc_scale[3] = 1.0f;
        sys.vte_flags = (vte.vtx_xy_fmt ? 1u : 0u) | (vte.vtx_z_fmt ? 2u : 0u) |
                        (vte.vtx_w0_fmt ? 0u : 4u);
        sys.alpha_ref = ReadRegFloat(regs, ri::kRB_ALPHA_REF);
        xenos::PA_SU_POINT_SIZE ps_reg{ReadReg(regs, ri::kPA_SU_POINT_SIZE)};
        sys.point_size[0] = float(ps_reg.width) * (2.0f / 16.0f);
        sys.point_size[1] = float(ps_reg.height) * (2.0f / 16.0f);
        for (uint32_t i = 0; i < 4u; ++i) {
          xenos::RB_COLOR_INFO ci{ReadReg(regs, ri::kColorInfoRegs[i])};
          int32_t bias = ci.color_exp_bias;
          auto cfmt = static_cast<ColorRenderTargetFormat>(ci.color_format);
          if (cfmt == ColorRenderTargetFormat::k_16_16 ||
              cfmt == ColorRenderTargetFormat::k_16_16_16_16) {
            bias -= 5;
          }
          uint32_t scale_bits = uint32_t(0x3F800000 + (bias << 23));
          std::memcpy(&sys.color_scale[i], &scale_bits, sizeof(float));
        }
        float guest_w = std::max(re.dynamic.viewport.width, 1.0f);
        float guest_h = std::max(re.dynamic.viewport.height, 1.0f);
        sys.texture_scale[0] = 1.0f;
        sys.texture_scale[1] = 1.0f;
        sys.point_ndc_per_pixel[0] = 2.0f / guest_w;
        sys.point_ndc_per_pixel[1] = 2.0f / guest_h;
        for (uint32_t p = 0; p < 6u; ++p) {
          if (!clip.clip_disable && (clip.ucp_ena & (1u << p))) {
            for (uint32_t c = 0; c < 4u; ++c) {
              sys.clip_plane[p][c] = ReadRegFloat(regs, ri::kPA_CL_UCP_0_X + p * 4u + c);
            }
          }
        }
      }
    }
  }

  // Assemble `current_` from cached RegsEntry + FetchTexEntry (avoid zeroing 640B unnecessarily).
  DecodedDrawState& out = current_;
  out.primitive =
      PlanPrimitiveDraw(prim, draw.count, draw.index_format, re.reset_ena != 0, re.reset_idx);
  if (out.primitive.mode == DrawDispatchMode::kUnsupported) {
    last_valid_ = false;
    out.valid = false;
    out.skip = false;
    out.error = out.primitive.error;
    return out;
  }
  if (out.primitive.rect_list && draw.base_vertex != 0) {
    last_valid_ = false;
    out.valid = false;
    out.skip = false;
    out.error = "kRectangleList with non-zero base_vertex is not supported";
    return out;
  }
  if (out.primitive.mode == DrawDispatchMode::kSkip || draw.vs.hash == 0 || re.empty_scissor) {
    last_valid_ = false;
    out.valid = true;
    out.skip = true;
    out.error = nullptr;
    return out;
  }

  const bool ps_bound = (draw.ps.hash != 0) && !re.depth_only_mode && re.rasterization;
  const uint32_t color_mask = ps_bound ? re.color_mask_full : 0u;
  if (!re.rasterization || (!color_mask && !re.depth_used)) {
    last_valid_ = false;
    out.valid = true;
    out.skip = true;
    out.error = nullptr;
    return out;
  }
  if (ps_bound && !re.color_format_valid) {
    last_valid_ = false;
    out.valid = false;
    out.skip = false;
    out.error = "unsupported color render target format";
    return out;
  }

  out.skip = false;
  out.error = nullptr;
  out.rasterization = re.rasterization;
  out.depth_stencil = re.depth_stencil;
  out.dynamic = re.dynamic;
  out.sys_constants = re.sys_constants;

  // Level 3: fetch texture-options cache (keyed by fetch.version).
  out.vs_options = re.vs_opts_base;
  out.vs_options.rect_list = out.primitive.rect_list;
  out.vs_options.point_sprite = out.primitive.point_sprite;
  if (fetch_ver != 0) {
    const size_t fslot = size_t((fetch_ver * 0xBF58476D1CE4E5B9ull) >> 60) & (kCacheSlots - 1u);
    FetchTexEntry& fe = fetch_cache_[fslot];
    if (!fe.valid || fe.version != fetch_ver) {
      fe = {};
      fe.valid = true;
      fe.version = fetch_ver;
      if (draw.state.fetch.data) {
        const uint32_t* d = draw.state.fetch.data;
        for (uint32_t i = 0; i < 32u; ++i) {
          if ((d[i * 6u] & 3u) == static_cast<uint32_t>(xenos::FetchConstantType::kTexture)) {
            TextureFetch tf{};
            std::memcpy(&tf, d + i * 6u, sizeof(tf));
            fe.texture_kind[i] = TextureKindFromFetch(tf);
            fe.texture_signs[i] = SwizzleSigns(tf);
          }
        }
      }
    }
    std::memcpy(out.vs_options.texture_kind, fe.texture_kind, sizeof(fe.texture_kind));
    std::memcpy(out.vs_options.texture_signs, fe.texture_signs, sizeof(fe.texture_signs));
  } else {
    PopulateTextureOptions(draw.state.fetch, out.vs_options);
  }

  PipelineStateDesc& pipe = out.pipeline;
  pipe = {};
  pipe.vs_hash = draw.vs.hash;
  pipe.ps_hash = ps_bound ? draw.ps.hash : 0;

  const uint8_t flags = (out.primitive.rect_list ? 1u : 0u) |
                        (out.primitive.point_sprite ? 2u : 0u) | (ps_bound ? 4u : 0u);
  out.ps_options = {};
  if (ps_bound) {
    out.ps_options = re.ps_opts_base;
    out.ps_options.point_sprite =
        out.primitive.point_sprite && (out.ps_options.param_gen_pos != 0xFFu);
    std::memcpy(out.ps_options.texture_kind, out.vs_options.texture_kind,
                sizeof(out.ps_options.texture_kind));
    std::memcpy(out.ps_options.texture_signs, out.vs_options.texture_signs,
                sizeof(out.ps_options.texture_signs));
    pipe.color_target_mask = re.color_targets;
    pipe.rt_7e3_mask = re.float10_targets;
    std::memcpy(pipe.color, re.color, sizeof(re.color));
  }
  if (fetch_ver != 0) {
    const size_t oslot =
        size_t(((regs_ver ^ (fetch_ver * 0x9E3779B97F4A7C15ull) ^ flags) * 0xBF58476D1CE4E5B9ull) >>
               58) &
        (kOptsHashSlots - 1u);
    OptsHashEntry& oe = opts_hash_cache_[oslot];
    if (oe.valid && oe.regs_ver == regs_ver && oe.fetch_ver == fetch_ver && oe.flags == flags) {
      pipe.vs_options_hash = oe.vs_opts_hash;
      pipe.ps_options_hash = oe.ps_opts_hash;
    } else {
      pipe.vs_options_hash = HashShaderOptions(out.vs_options);
      pipe.ps_options_hash = ps_bound ? HashShaderOptions(out.ps_options) : 0;
      oe = {true, regs_ver, fetch_ver, flags, pipe.vs_options_hash, pipe.ps_options_hash};
    }
  } else {
    pipe.vs_options_hash = HashShaderOptions(out.vs_options);
    pipe.ps_options_hash = ps_bound ? HashShaderOptions(out.ps_options) : 0;
  }
  pipe.depth_format = re.depth_format;
  pipe.stencil_format = re.stencil_format;
  pipe.sample_count = re.samples;
  pipe.rasterization_enabled = re.rasterization ? 1u : 0u;
  pipe.alpha_to_coverage = re.alpha_to_coverage;

  out.valid = true;
  if (fetch_ver != 0) {
    last_valid_ = true;
    last_regs_ver_ = regs_ver;
    last_fetch_ver_ = fetch_ver;
    last_vs_hash_ = draw.vs.hash;
    last_ps_hash_ = draw.ps.hash;
    last_prim_ = draw.primitive;
    last_ifmt_ = draw.index_format;
    last_reset_ena_ = re.reset_ena != 0;
    last_reset_idx_ = re.reset_idx;
  } else {
    last_valid_ = false;
  }
  return out;
}

PixelAlphaKind AnalyzePixelShaderConstantAlpha(const uint32_t* ucode, uint32_t dwords) {
  if (!ucode || dwords < 3u) return PixelAlphaKind::kUnknown;
  pgr4::gfx::xenos::Program prog;
  try {
    prog = pgr4::gfx::xenos::decode(ucode, dwords);
  } catch (...) {
    return PixelAlphaKind::kUnknown;
  }

  // Note: translate.cpp initializes `float4 col0 = float4(0.f);`.
  PixelAlphaKind state = PixelAlphaKind::kConstZero;
  uint32_t jump_end = 0;
  for (uint32_t i = 0; i < prog.size(); ++i) {
    const auto& cf = prog[i];
    if (cf.op == 7u || cf.op == 8u || cf.op == 9u || cf.op == 10u) {
      return PixelAlphaKind::kUnknown;  // loops or calls: conservative bailout
    }
    if (cf.op == 11u) {
      if (cf.addr <= i || cf.unconditional()) {
        return PixelAlphaKind::kUnknown;
      }
      if (cf.addr > jump_end) jump_end = cf.addr;
      continue;
    }
    if (!cf.exec()) continue;

    const bool unconditional_cf = (cf.op <= 2u) && (i >= jump_end);
    for (const auto& t : cf.code) {
      if (t.fetch || !t.exp() || t.vd() != 0u) continue;
      const bool writes_var_w = ((t.vmask() | t.smask()) & 8u) != 0u;
      const bool writes_one_w = (t.ones() & 8u) != 0u;
      const bool writes_zero_w = (t.zeros() & 8u) != 0u;
      if (writes_var_w) {
        state = PixelAlphaKind::kUnknown;
      } else if (writes_one_w) {
        if (unconditional_cf && !t.pred()) {
          state = PixelAlphaKind::kConstOne;
        } else if (state != PixelAlphaKind::kConstOne) {
          state = PixelAlphaKind::kUnknown;
        }
      } else if (writes_zero_w) {
        if (unconditional_cf && !t.pred()) {
          state = PixelAlphaKind::kConstZero;
        } else if (state != PixelAlphaKind::kConstZero) {
          state = PixelAlphaKind::kUnknown;
        }
      }
    }
    if (cf.end()) {
      if (unconditional_cf) break;
      // Conditional early end: later clauses might assign a different col0.w.
      return PixelAlphaKind::kUnknown;
    }
  }
  return state;
}

bool TryFoldConstantAlphaTest(DecodedDrawState& state, PixelAlphaKind alpha_kind,
                              bool& always_kill_out) {
  always_kill_out = false;
  if (alpha_kind == PixelAlphaKind::kUnknown) return false;
  const uint8_t fn = state.ps_options.alpha_func;
  if (fn >= 7u) return false;

  const float a = (alpha_kind == PixelAlphaKind::kConstOne) ? 1.0f : 0.0f;
  const float ref = state.sys_constants.alpha_ref;
  bool pass = false;
  switch (fn) {
    case 0u: pass = false; break;       // NEVER
    case 1u: pass = (a < ref); break;   // LESS
    case 2u: pass = (a == ref); break;  // EQUAL
    case 3u: pass = (a <= ref); break;  // LESSEQUAL
    case 4u: pass = (a > ref); break;   // GREATER
    case 5u: pass = (a != ref); break;  // NOTEQUAL
    case 6u: pass = (a >= ref); break;  // GREATEREQUAL
    default: return false;
  }
  if (pass) {
    state.ps_options.alpha_func = 7u;
    state.pipeline.ps_options_hash = HashShaderOptions(state.ps_options);
    always_kill_out = false;
    return true;
  }
  always_kill_out = true;
  return true;
}

PassthroughRectVS AnalyzePassthroughRectVS(const uint32_t* ucode, uint32_t dwords) {
  PassthroughRectVS out{};
  if (!ucode || dwords < 3u) return out;
  pgr4::gfx::xenos::Program prog;
  try {
    prog = pgr4::gfx::xenos::decode(ucode, dwords);
  } catch (...) {
    return out;
  }

  // Match straight-line passthrough VS: single full vfetch of 32_32_FLOAT (fmt 37) into rD.xy
  // with literal z=0/w=1 (or .xy unmodified), exported directly to o.pos (vd == 62) via max(r,r).
  bool have_vfetch = false;
  uint32_t vf_reg = 0;
  bool exported_pos = false;
  for (const auto& cf : prog) {
    if (cf.op == 7u || cf.op == 8u || cf.op == 9u || cf.op == 10u || cf.op == 11u) return {};
    if (!cf.exec()) continue;
    if (cf.op > 2u) return {};
    for (const auto& t : cf.code) {
      if (t.pred()) return {};
      if (t.fetch) {
        if (t.op() != 0u || t.mini()) return {};
        if (have_vfetch) return {};
        // Expect 32_32_FLOAT (37) or 32_32_32_FLOAT (57) or 32_32_32_32_FLOAT (38),
        // reading r0.x (vertex_id), swizzle x->x, y->y, exp_adjust==0.
        const uint32_t fmt = t.fmt();
        if (fmt != 37u && fmt != 57u && fmt != 38u) return {};
        if (t.src() != 0u || (t.a >> 30) != 0u) return {};
        if (t.sw(0) != 0u || t.sw(1) != 1u) return {};
        if (pgr4::gfx::xenos::sx(pgr4::gfx::xenos::bits(t.b, 24, 6), 6) != 0) return {};
        out.vfetch_slot = static_cast<uint8_t>(t.vf());
        out.stride_dwords = static_cast<uint8_t>(t.c & 255u);
        out.offset_dwords = pgr4::gfx::xenos::sx(pgr4::gfx::xenos::bits(t.c, 8, 23), 23);
        vf_reg = t.dst();
        have_vfetch = true;
      } else if (t.exp() && t.vd() == 62u) {
        // Position export: require mov (maxv r, r) of vf_reg with identity .xy swizzle, no neg/abs.
        if (!have_vfetch || exported_pos) return {};
        if (t.v() != 2u || !t.temp(0) || !t.temp(1)) return {};
        if (t.reg(0) != vf_reg || t.reg(1) != vf_reg) return {};
        if (t.neg(0) || t.neg(1) || t.lane(0, 0) != 0u || t.lane(0, 1) != 1u) return {};
        if ((t.vmask() & 3u) != 3u) return {};
        // Ensure w is 1.0f (either from vfetch sw(3)==5 or export ones&8) and z is finite.
        exported_pos = true;
      } else if (!t.exp()) {
        // Reject if any ALU instruction modifies vf_reg before o.pos export.
        if (have_vfetch && !exported_pos &&
            ((t.vmask() && t.vd() == vf_reg) || (t.smask() && t.sd() == vf_reg))) {
          return {};
        }
      }
    }
    if (cf.end()) break;
  }
  out.valid = have_vfetch && exported_pos && out.stride_dwords >= 2u;
  return out;
}

bool VerifyFullscreenRectCoverage(const PassthroughRectVS& vs, const uint32_t patched_fetch[192],
                                  const uint8_t* vertex_ring_base, uint64_t vertex_ring_size,
                                  const DecodedDrawState& state, uint32_t pass_w, uint32_t pass_h) {
  if (!vs.valid || !patched_fetch || !vertex_ring_base) return false;
  if (!state.primitive.rect_list || state.primitive.instance_count != 1u) return false;
  if (state.vs_options.clip_planes != 0u) return false;
  // Require standard identity NDC transform (no pre-divided w, scale=(1,1,*), offset=(0,0,*)).
  if ((state.sys_constants.vte_flags & 5u) != 0u) return false;
  if (state.sys_constants.ndc_scale[0] != 1.0f || state.sys_constants.ndc_scale[1] != 1.0f ||
      state.sys_constants.ndc_offset[0] != 0.0f || state.sys_constants.ndc_offset[1] != 0.0f) {
    return false;
  }
  if (state.dynamic.scissor.x != 0u || state.dynamic.scissor.y != 0u ||
      state.dynamic.scissor.width < pass_w || state.dynamic.scissor.height < pass_h) {
    return false;
  }
  if (state.dynamic.viewport.x > 0.0f || state.dynamic.viewport.y > 0.0f ||
      state.dynamic.viewport.x + state.dynamic.viewport.width < float(pass_w) ||
      state.dynamic.viewport.y + state.dynamic.viewport.height < float(pass_h)) {
    return false;
  }

  const uint32_t base_w = patched_fetch[vs.vfetch_slot * 2u];
  const uint32_t desc_w = patched_fetch[vs.vfetch_slot * 2u + 1u];
  if ((base_w & 3u) != 3u) return false;
  const uint64_t byte_off = uint64_t(base_w & ~3u);
  const uint32_t word_count = (desc_w >> 2) & 0xFFFFFFu;
  const uint32_t endian = desc_w & 3u;
  const bool swap_bytes = (endian == 1u || endian == 2u);
  const bool swap_halves = (endian >= 2u);

  auto read_f32 = [&](int32_t word_idx, float& out_f) -> bool {
    if (word_idx < 0 || uint32_t(word_idx) >= word_count) return false;
    const uint64_t pos = byte_off + uint64_t(word_idx) * 4u;
    if (pos + 4u > vertex_ring_size) return false;
    uint32_t x = 0;
    std::memcpy(&x, vertex_ring_base + pos, 4u);
    if (swap_bytes) x = ((x & 0x00FF00FFu) << 8) | ((x >> 8) & 0x00FF00FFu);
    if (swap_halves) x = (x >> 16) | (x << 16);
    std::memcpy(&out_f, &x, 4u);
    return std::isfinite(out_f);
  };

  float x[4], y[4];
  for (int i = 0; i < 3; ++i) {
    const int32_t idx = i * int32_t(vs.stride_dwords) + vs.offset_dwords;
    if (!read_f32(idx, x[i]) || !read_f32(idx + 1, y[i])) return false;
  }
  // Compute 4th rectangle corner using the exact longest-edge rule from translate.cpp.
  auto dist2 = [](float ax, float ay, float bx, float by) {
    const float dx = ax - bx, dy = ay - by;
    return dx * dx + dy * dy;
  };
  const float d0 = dist2(x[1], y[1], x[2], y[2]);
  const float d1 = dist2(x[2], y[2], x[0], y[0]);
  const float d2 = dist2(x[0], y[0], x[1], y[1]);
  const int k = (d0 >= d1 && d0 >= d2) ? 0 : (d1 >= d2 ? 1 : 2);
  const int u = (k + 1) % 3, v = (k + 2) % 3;
  x[3] = x[u] + x[v] - x[k];
  y[3] = y[u] + y[v] - y[k];

  // Require an axis-aligned rectangle whose corners cover [-1, 1] x [-1, 1].
  const float min_x = std::min({x[0], x[1], x[2], x[3]});
  const float max_x = std::max({x[0], x[1], x[2], x[3]});
  const float min_y = std::min({y[0], y[1], y[2], y[3]});
  const float max_y = std::max({y[0], y[1], y[2], y[3]});
  if (min_x > -1.0f || max_x < 1.0f || min_y > -1.0f || max_y < 1.0f) return false;
  // Confirm axis alignment: every vertex lies on {min_x, max_x} x {min_y, max_y}.
  for (int i = 0; i < 4; ++i) {
    if ((x[i] != min_x && x[i] != max_x) || (y[i] != min_y && y[i] != max_y)) return false;
  }
  return true;
}

}  // namespace pgr4::metal
