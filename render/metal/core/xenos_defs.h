// Portable Xenos GPU register, enum, and format definitions for the Metal backend.
//
// Register numbers, bitfield layouts, and format conversion math are derived from:
//   - Xenia (https://xenia.jp), Copyright (c) 2020-2025 Ben Vanik and Xenia contributors,
//     BSD 3-Clause License.
//   - ReXGlue SDK (https://github.com/rexglue/rexglue-sdk), Copyright (c) 2026 Tom Clay,
//     BSD 3-Clause License.
//
// Plain C++20, no platform headers.
#pragma once

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "../../frame_api.h"

namespace pgr4::metal::xenos {

// Register window exposed by pgr4::gfx::GuestState::regs (0x2000..0x2FFF).
inline constexpr uint32_t kRegWindowBase = 0x2000u;
inline constexpr uint32_t kRegWindowCount = 0x1000u;

// GPU register dword indices (from rex/xenos/register_table.inc, BSD-3-Clause).
namespace reg_idx {
inline constexpr uint32_t kRB_SURFACE_INFO = 0x2000;
inline constexpr uint32_t kRB_COLOR_INFO = 0x2001;
inline constexpr uint32_t kRB_DEPTH_INFO = 0x2002;
inline constexpr uint32_t kRB_COLOR1_INFO = 0x2003;
inline constexpr uint32_t kRB_COLOR2_INFO = 0x2004;
inline constexpr uint32_t kRB_COLOR3_INFO = 0x2005;
inline constexpr uint32_t kPA_SC_SCREEN_SCISSOR_TL = 0x200E;
inline constexpr uint32_t kPA_SC_SCREEN_SCISSOR_BR = 0x200F;

inline constexpr uint32_t kPA_SC_WINDOW_OFFSET = 0x2080;
inline constexpr uint32_t kPA_SC_WINDOW_SCISSOR_TL = 0x2081;
inline constexpr uint32_t kPA_SC_WINDOW_SCISSOR_BR = 0x2082;

inline constexpr uint32_t kVGT_MAX_VTX_INDX = 0x2100;
inline constexpr uint32_t kVGT_MIN_VTX_INDX = 0x2101;
inline constexpr uint32_t kVGT_INDX_OFFSET = 0x2102;
inline constexpr uint32_t kVGT_MULTI_PRIM_IB_RESET_INDX = 0x2103;
inline constexpr uint32_t kRB_COLOR_MASK = 0x2104;
inline constexpr uint32_t kRB_BLEND_RED = 0x2105;
inline constexpr uint32_t kRB_BLEND_GREEN = 0x2106;
inline constexpr uint32_t kRB_BLEND_BLUE = 0x2107;
inline constexpr uint32_t kRB_BLEND_ALPHA = 0x2108;
inline constexpr uint32_t kRB_STENCILREFMASK_BF = 0x210C;
inline constexpr uint32_t kRB_STENCILREFMASK = 0x210D;
inline constexpr uint32_t kRB_ALPHA_REF = 0x210E;
inline constexpr uint32_t kPA_CL_VPORT_XSCALE = 0x210F;
inline constexpr uint32_t kPA_CL_VPORT_XOFFSET = 0x2110;
inline constexpr uint32_t kPA_CL_VPORT_YSCALE = 0x2111;
inline constexpr uint32_t kPA_CL_VPORT_YOFFSET = 0x2112;
inline constexpr uint32_t kPA_CL_VPORT_ZSCALE = 0x2113;
inline constexpr uint32_t kPA_CL_VPORT_ZOFFSET = 0x2114;

inline constexpr uint32_t kSQ_PROGRAM_CNTL = 0x2180;
inline constexpr uint32_t kSQ_CONTEXT_MISC = 0x2181;
inline constexpr uint32_t kSQ_INTERPOLATOR_CNTL = 0x2182;

inline constexpr uint32_t kVGT_DRAW_INITIATOR = 0x21FC;

inline constexpr uint32_t kRB_DEPTHCONTROL = 0x2200;
inline constexpr uint32_t kRB_BLENDCONTROL0 = 0x2201;
inline constexpr uint32_t kRB_COLORCONTROL = 0x2202;
inline constexpr uint32_t kRB_HIZCONTROL = 0x2203;
inline constexpr uint32_t kPA_CL_CLIP_CNTL = 0x2204;
inline constexpr uint32_t kPA_SU_SC_MODE_CNTL = 0x2205;
inline constexpr uint32_t kPA_CL_VTE_CNTL = 0x2206;
inline constexpr uint32_t kRB_MODECONTROL = 0x2208;
inline constexpr uint32_t kRB_BLENDCONTROL1 = 0x2209;
inline constexpr uint32_t kRB_BLENDCONTROL2 = 0x220A;
inline constexpr uint32_t kRB_BLENDCONTROL3 = 0x220B;

inline constexpr uint32_t kPA_SU_POINT_SIZE = 0x2280;
inline constexpr uint32_t kPA_SU_POINT_MINMAX = 0x2281;
inline constexpr uint32_t kVGT_OUTPUT_PATH_CNTL = 0x2284;

inline constexpr uint32_t kPA_SU_VTX_CNTL = 0x2302;
inline constexpr uint32_t kRB_COPY_CONTROL = 0x2318;
inline constexpr uint32_t kRB_COPY_DEST_BASE = 0x2319;
inline constexpr uint32_t kRB_COPY_DEST_PITCH = 0x231A;
inline constexpr uint32_t kRB_COPY_DEST_INFO = 0x231B;
inline constexpr uint32_t kRB_DEPTH_CLEAR = 0x231D;
inline constexpr uint32_t kRB_COLOR_CLEAR = 0x231E;
inline constexpr uint32_t kRB_COLOR_CLEAR_LO = 0x231F;

inline constexpr uint32_t kPA_SU_POLY_OFFSET_FRONT_SCALE = 0x2380;
inline constexpr uint32_t kPA_SU_POLY_OFFSET_FRONT_OFFSET = 0x2381;
inline constexpr uint32_t kPA_SU_POLY_OFFSET_BACK_SCALE = 0x2382;
inline constexpr uint32_t kPA_SU_POLY_OFFSET_BACK_OFFSET = 0x2383;
inline constexpr uint32_t kPA_CL_UCP_0_X = 0x2388;  // 6 x 4 floats through 0x239F

inline constexpr uint32_t kColorInfoRegs[4] = {
    kRB_COLOR_INFO, kRB_COLOR1_INFO, kRB_COLOR2_INFO, kRB_COLOR3_INFO};
inline constexpr uint32_t kBlendControlRegs[4] = {
    kRB_BLENDCONTROL0, kRB_BLENDCONTROL1, kRB_BLENDCONTROL2, kRB_BLENDCONTROL3};
}  // namespace reg_idx

inline uint32_t ReadReg(const pgr4::gfx::ConstantBlock& regs, uint32_t reg) {
  if (!regs.data || reg < kRegWindowBase || reg >= kRegWindowBase + kRegWindowCount) {
    return 0;
  }
  return regs.data[reg - kRegWindowBase];
}

inline float ReadRegFloat(const pgr4::gfx::ConstantBlock& regs, uint32_t reg) {
  uint32_t bits = ReadReg(regs, reg);
  float f = 0.0f;
  std::memcpy(&f, &bits, sizeof(f));
  return f;
}

// ---------------------------------------------------------------- enums

enum class Endian : uint32_t {
  kNone = 0,
  k8in16 = 1,
  k8in32 = 2,
  k16in32 = 3,
};

enum class Endian128 : uint32_t {
  kNone = 0,
  k8in16 = 1,
  k8in32 = 2,
  k16in32 = 3,
  k8in64 = 4,
  k16in128 = 5,  // Xenia k8in128 = 5
};

enum class SurfaceNumberFormat : uint32_t {
  kUnsignedRepeatingFraction = 0,
  kSignedRepeatingFraction = 1,
  kUnsignedInteger = 2,
  kSignedInteger = 3,
  kFloat = 7,
};

enum class ColorRenderTargetFormat : uint32_t {
  k_8_8_8_8 = 0,
  k_8_8_8_8_GAMMA = 1,
  k_2_10_10_10 = 2,
  k_2_10_10_10_FLOAT = 3,
  k_16_16 = 4,
  k_16_16_16_16 = 5,
  k_16_16_FLOAT = 6,
  k_16_16_16_16_FLOAT = 7,
  k_2_10_10_10_AS_10_10_10_10 = 10,
  k_2_10_10_10_FLOAT_AS_16_16_16_16 = 12,
  k_32_FLOAT = 14,
  k_32_32_FLOAT = 15,
};

enum class DepthRenderTargetFormat : uint32_t {
  kD24S8 = 0,
  kD24FS8 = 1,
};

enum class TextureFormat : uint32_t {
  k_1_REVERSE = 0,
  k_1 = 1,
  k_8 = 2,
  k_1_5_5_5 = 3,
  k_5_6_5 = 4,
  k_6_5_5 = 5,
  k_8_8_8_8 = 6,
  k_2_10_10_10 = 7,
  k_8_A = 8,
  k_8_B = 9,
  k_8_8 = 10,
  k_Cr_Y1_Cb_Y0_REP = 11,
  k_Y1_Cr_Y0_Cb_REP = 12,
  k_16_16_EDRAM = 13,
  k_8_8_8_8_A = 14,
  k_4_4_4_4 = 15,
  k_10_11_11 = 16,
  k_11_11_10 = 17,
  k_DXT1 = 18,
  k_DXT2_3 = 19,
  k_DXT4_5 = 20,
  k_16_16_16_16_EDRAM = 21,
  k_24_8 = 22,
  k_24_8_FLOAT = 23,
  k_16 = 24,
  k_16_16 = 25,
  k_16_16_16_16 = 26,
  k_16_EXPAND = 27,
  k_16_16_EXPAND = 28,
  k_16_16_16_16_EXPAND = 29,
  k_16_FLOAT = 30,
  k_16_16_FLOAT = 31,
  k_16_16_16_16_FLOAT = 32,
  k_32 = 33,
  k_32_32 = 34,
  k_32_32_32_32 = 35,
  k_32_FLOAT = 36,
  k_32_32_FLOAT = 37,
  k_32_32_32_32_FLOAT = 38,
  k_32_AS_8 = 39,
  k_32_AS_8_8 = 40,
  k_16_MPEG = 41,
  k_16_16_MPEG = 42,
  k_8_INTERLACED = 43,
  k_32_AS_8_INTERLACED = 44,
  k_32_AS_8_8_INTERLACED = 45,
  k_16_INTERLACED = 46,
  k_16_MPEG_INTERLACED = 47,
  k_16_16_MPEG_INTERLACED = 48,
  k_DXN = 49,
  k_8_8_8_8_AS_16_16_16_16 = 50,
  k_DXT1_AS_16_16_16_16 = 51,
  k_DXT2_3_AS_16_16_16_16 = 52,
  k_DXT4_5_AS_16_16_16_16 = 53,
  k_2_10_10_10_AS_16_16_16_16 = 54,
  k_10_11_11_AS_16_16_16_16 = 55,
  k_11_11_10_AS_16_16_16_16 = 56,
  k_32_32_32_FLOAT = 57,
  k_DXT3A = 58,
  k_DXT5A = 59,
  k_CTX1 = 60,
  k_DXT3A_AS_1_1_1_1 = 61,
  k_8_8_8_8_GAMMA_EDRAM = 62,
  k_2_10_10_10_FLOAT_EDRAM = 63,
};

enum class DataDimension : uint32_t {
  k1D = 0,
  k2DOrStacked = 1,
  k3D = 2,
  kCube = 3,
};

enum class ClampMode : uint32_t {
  kRepeat = 0,
  kMirroredRepeat = 1,
  kClampToEdge = 2,
  kMirrorClampToEdge = 3,
  kClampToHalfway = 4,
  kMirrorClampToHalfway = 5,
  kClampToBorder = 6,
  kMirrorClampToBorder = 7,
};

enum class TextureSign : uint32_t {
  kUnsigned = 0,
  kSigned = 1,
  kUnsignedBiased = 2,
  kGamma = 3,
};

enum class TextureFilter : uint32_t {
  kPoint = 0,
  kLinear = 1,
  kBaseMap = 2,
  kUseFetchConst = 3,
};

enum class AnisoFilter : uint32_t {
  kDisabled = 0,
  kMax11 = 1,
  kMax21 = 2,
  kMax41 = 3,
  kMax81 = 4,
  kMax161 = 5,
  kUseFetchConst = 7,
};

enum class BorderColor : uint32_t {
  k_ABGR_Black = 0,
  k_ABGR_White = 1,
  k_ACBYCR_Black = 2,
  k_ACBCRY_Black = 3,
};

enum class FetchConstantType : uint32_t {
  kInvalidTexture = 0,
  kInvalidVertex = 1,
  kTexture = 2,
  kVertex = 3,
};

enum class PrimitiveType : uint32_t {
  kNone = 0x00,
  kPointList = 0x01,
  kLineList = 0x02,
  kLineStrip = 0x03,
  kTriangleList = 0x04,
  kTriangleFan = 0x05,
  kTriangleStrip = 0x06,
  kTriangleWithWFlags = 0x07,
  kRectangleList = 0x08,
  kLineLoop = 0x0C,
  kQuadList = 0x0D,
  kQuadStrip = 0x0E,
  kPolygon = 0x0F,
  k2DCopyRectListV0 = 0x10,
};

enum class MSAASamples : uint32_t {
  k1X = 0,
  k2X = 1,
  k4X = 2,
};

enum class CompareFunction : uint32_t {
  kNever = 0,
  kLess = 1,
  kEqual = 2,
  kLessEqual = 3,
  kGreater = 4,
  kNotEqual = 5,
  kGreaterEqual = 6,
  kAlways = 7,
};

enum class StencilOp : uint32_t {
  kKeep = 0,
  kZero = 1,
  kReplace = 2,
  kIncrementClamp = 3,
  kDecrementClamp = 4,
  kInvert = 5,
  kIncrementWrap = 6,
  kDecrementWrap = 7,
};

enum class BlendFactor : uint32_t {
  kZero = 0,
  kOne = 1,
  kSrcColor = 4,
  kOneMinusSrcColor = 5,
  kSrcAlpha = 6,
  kOneMinusSrcAlpha = 7,
  kDstColor = 8,
  kOneMinusDstColor = 9,
  kDstAlpha = 10,
  kOneMinusDstAlpha = 11,
  kConstantColor = 12,
  kOneMinusConstantColor = 13,
  kConstantAlpha = 14,
  kOneMinusConstantAlpha = 15,
  kSrcAlphaSaturate = 16,
};

enum class BlendOp : uint32_t {
  kAdd = 0,
  kSubtract = 1,
  kMin = 2,
  kMax = 3,
  kRevSubtract = 4,
};

enum class EDRAMMode : uint32_t {
  kNoOperation = 0,
  kColorDepth = 4,
  kDepthOnly = 5,
  kCopy = 6,
};

enum class PolygonModeEnable : uint32_t {
  kDisabled = 0,
  kDualMode = 1,
};

enum class PolygonType : uint32_t {
  kPoints = 0,
  kLines = 1,
  kTriangles = 2,
};

enum class PixelCenter : uint32_t {
  kD3DZero = 0,
  kOGLHalf = 1,
};

enum class VertexShaderExportMode : uint32_t {
  kPosition1Vector = 0,
  kPosition2VectorsSprite = 2,
  kPosition2VectorsEdge = 3,
  kPosition2VectorsKill = 4,
  kPosition2VectorsSpriteKill = 5,
  kPosition2VectorsEdgeKill = 6,
  kMultipass = 7,
};

enum class SampleControl : uint32_t {
  kCentroidsOnly = 0,
  kCentersOnly = 1,
  kCentroidsAndCenters = 2,
};

enum class CopyCommand : uint32_t {
  kRaw = 0,
  kConvert = 1,
  kConstantOne = 2,
  kNull = 3,
};

enum class CopySampleSelect : uint32_t {
  k0 = 0,
  k1 = 1,
  k2 = 2,
  k3 = 3,
  k01 = 4,
  k23 = 5,
  k0123 = 6,
};

enum TextureSwizzle : uint16_t {
  kSwizzleR = 0,
  kSwizzleG = 1,
  kSwizzleB = 2,
  kSwizzleA = 3,
  kSwizzle0 = 4,
  kSwizzle1 = 5,
};

constexpr uint32_t MakeSwizzle(uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
  return (r & 7u) | ((g & 7u) << 3) | ((b & 7u) << 6) | ((a & 7u) << 9);
}

inline constexpr uint32_t kSwizzleRGBA = MakeSwizzle(kSwizzleR, kSwizzleG, kSwizzleB, kSwizzleA);
inline constexpr uint32_t kSwizzleRGBB = MakeSwizzle(kSwizzleR, kSwizzleG, kSwizzleB, kSwizzleB);
inline constexpr uint32_t kSwizzleRGGG = MakeSwizzle(kSwizzleR, kSwizzleG, kSwizzleG, kSwizzleG);
inline constexpr uint32_t kSwizzleRRRR = MakeSwizzle(kSwizzleR, kSwizzleR, kSwizzleR, kSwizzleR);
inline constexpr uint32_t kSwizzleRBGG = MakeSwizzle(kSwizzleR, kSwizzleB, kSwizzleG, kSwizzleG);
inline constexpr uint32_t kSwizzleBGRA = MakeSwizzle(kSwizzleB, kSwizzleG, kSwizzleR, kSwizzleA);

// ---------------------------------------------------------------- constants

inline constexpr uint32_t kTextureSubresourceAlignmentBytesLog2 = 12;
inline constexpr uint32_t kTextureSubresourceAlignmentBytes = 1u << 12;
inline constexpr uint32_t kTexture2DCubeMaxWidthHeightLog2 = 13;
inline constexpr uint32_t kTexture2DCubeMaxWidthHeight = 1u << 13;
inline constexpr uint32_t kTexture3DMaxWidthHeightLog2 = 11;
inline constexpr uint32_t kTexture3DMaxWidthHeight = 1u << 11;
inline constexpr uint32_t kTexture3DMaxDepthLog2 = 10;
inline constexpr uint32_t kTexture3DMaxDepth = 1u << 10;
inline constexpr uint32_t kTextureMaxMips = 14;
inline constexpr uint32_t kTextureTileWidthHeightLog2 = 5;
inline constexpr uint32_t kTextureTileWidthHeight = 32;
inline constexpr uint32_t kTextureTileDepthLog2 = 2;
inline constexpr uint32_t kTextureTileDepth = 4;
inline constexpr uint32_t kTextureLinearRowAlignmentBytes = 256;

inline constexpr uint32_t kEDRAMTileWidthSamples = 80;
inline constexpr uint32_t kEDRAMTileHeightSamples = 16;
inline constexpr uint32_t kEDRAMTileCount = 2048;
inline constexpr uint32_t kMaxColorRenderTargets = 4;
inline constexpr float kPolygonOffsetScaleSubpixelUnit = 1.0f / 16.0f;

// ---------------------------------------------------------------- register / fetch unions

union alignas(uint32_t) VertexFetch {
  uint32_t dwords[2];
  struct {
    uint32_t type : 2;
    uint32_t address : 30;  // physical address in dwords (byte address >> 2)

    uint32_t endian : 2;
    uint32_t size : 24;  // size in dwords (bytes >> 2)
    uint32_t pad_26 : 6;
  };
};
static_assert(sizeof(VertexFetch) == 8);

union alignas(uint32_t) SQ_CONTEXT_MISC {
  uint32_t value;
  struct {
    uint32_t inst_pred_optimize : 1;
    uint32_t sc_output_screen_xy : 1;
    uint32_t sc_sample_cntl : 2;
    uint32_t pad_4 : 4;
    uint32_t param_gen_pos : 8;
    uint32_t perfcounter_ref : 1;
    uint32_t yield_optimize : 1;
    uint32_t tx_cache_sel : 1;
    uint32_t pad_19 : 13;
  };
};
static_assert(sizeof(SQ_CONTEXT_MISC) == 4);

union alignas(uint32_t) SQ_INTERPOLATOR_CNTL {
  uint32_t value;
  struct {
    uint32_t param_shade : 16;
    uint32_t sampling_pattern : 16;  // bit n = 1 for center, 0 for centroid
  };
};
static_assert(sizeof(SQ_INTERPOLATOR_CNTL) == 4);

union alignas(uint32_t) TextureFetch {
  uint32_t dwords[6];
  struct {
    uint32_t type : 2;
    uint32_t sign_x : 2;
    uint32_t sign_y : 2;
    uint32_t sign_z : 2;
    uint32_t sign_w : 2;
    uint32_t clamp_x : 3;
    uint32_t clamp_y : 3;
    uint32_t clamp_z : 3;
    uint32_t pad_19 : 3;
    uint32_t pitch : 9;
    uint32_t tiled : 1;

    uint32_t format : 6;
    uint32_t endianness : 2;
    uint32_t request_size : 2;
    uint32_t stacked : 1;
    uint32_t nearest_clamp_policy : 1;
    uint32_t base_address : 20;

    union {
      struct {
        uint32_t width : 24;
        uint32_t pad_24 : 8;
      } size_1d;
      struct {
        uint32_t width : 13;
        uint32_t height : 13;
        uint32_t stack_depth : 6;
      } size_2d;
      struct {
        uint32_t width : 11;
        uint32_t height : 11;
        uint32_t depth : 10;
      } size_3d;
    };

    uint32_t num_format : 1;
    uint32_t swizzle : 12;
    int32_t exp_adjust : 6;
    uint32_t mag_filter : 2;
    uint32_t min_filter : 2;
    uint32_t mip_filter : 2;
    uint32_t aniso_filter : 3;
    uint32_t arbitrary_filter : 3;
    uint32_t border_size : 1;

    uint32_t vol_mag_filter : 1;
    uint32_t vol_min_filter : 1;
    uint32_t mip_min_level : 4;
    uint32_t mip_max_level : 4;
    uint32_t mag_aniso_walk : 1;
    uint32_t min_aniso_walk : 1;
    int32_t lod_bias : 10;
    int32_t grad_exp_adjust_h : 5;
    int32_t grad_exp_adjust_v : 5;

    uint32_t border_color : 2;
    uint32_t force_bc_w_to_max : 1;
    uint32_t tri_clamp : 2;
    int32_t aniso_bias : 4;
    uint32_t dimension : 2;
    uint32_t packed_mips : 1;
    uint32_t mip_address : 20;
  };
};
static_assert(sizeof(TextureFetch) == 24);

union alignas(uint32_t) RB_SURFACE_INFO {
  uint32_t value;
  struct {
    uint32_t surface_pitch : 14;
    uint32_t pad_14 : 2;
    uint32_t msaa_samples : 2;
    uint32_t hiz_pitch : 14;
  };
};
static_assert(sizeof(RB_SURFACE_INFO) == 4);

union alignas(uint32_t) RB_COLOR_INFO {
  uint32_t value;
  struct {
    uint32_t color_base : 11;
    uint32_t color_base_bit_11 : 1;
    uint32_t pad_12 : 4;
    uint32_t color_format : 4;
    int32_t color_exp_bias : 6;
    uint32_t pad_26 : 6;
  };
  uint32_t base_tiles() const { return value & 0xFFFu; }
};
static_assert(sizeof(RB_COLOR_INFO) == 4);

union alignas(uint32_t) RB_DEPTH_INFO {
  uint32_t value;
  struct {
    uint32_t depth_base : 11;
    uint32_t depth_base_bit_11 : 1;
    uint32_t pad_12 : 4;
    uint32_t depth_format : 1;
    uint32_t pad_17 : 15;
  };
  uint32_t base_tiles() const { return value & 0xFFFu; }
};
static_assert(sizeof(RB_DEPTH_INFO) == 4);

union alignas(uint32_t) RB_MODECONTROL {
  uint32_t value;
  struct {
    uint32_t edram_mode : 3;
    uint32_t pad_3 : 29;
  };
};
static_assert(sizeof(RB_MODECONTROL) == 4);

union alignas(uint32_t) RB_COLORCONTROL {
  uint32_t value;
  struct {
    uint32_t alpha_func : 3;
    uint32_t alpha_test_enable : 1;
    uint32_t alpha_to_mask_enable : 1;
    uint32_t pad_5 : 19;
    uint32_t alpha_to_mask_offset0 : 2;
    uint32_t alpha_to_mask_offset1 : 2;
    uint32_t alpha_to_mask_offset2 : 2;
    uint32_t alpha_to_mask_offset3 : 2;
  };
};
static_assert(sizeof(RB_COLORCONTROL) == 4);

union alignas(uint32_t) RB_BLENDCONTROL {
  uint32_t value;
  struct {
    uint32_t color_srcblend : 5;
    uint32_t color_comb_fcn : 3;
    uint32_t color_destblend : 5;
    uint32_t pad_13 : 3;
    uint32_t alpha_srcblend : 5;
    uint32_t alpha_comb_fcn : 3;
    uint32_t alpha_destblend : 5;
    uint32_t pad_29 : 3;
  };
};
static_assert(sizeof(RB_BLENDCONTROL) == 4);

union alignas(uint32_t) RB_DEPTHCONTROL {
  uint32_t value;
  struct {
    uint32_t stencil_enable : 1;
    uint32_t z_enable : 1;
    uint32_t z_write_enable : 1;
    uint32_t pad_3 : 1;
    uint32_t zfunc : 3;
    uint32_t backface_enable : 1;
    uint32_t stencilfunc : 3;
    uint32_t stencilfail : 3;
    uint32_t stencilzpass : 3;
    uint32_t stencilzfail : 3;
    uint32_t stencilfunc_bf : 3;
    uint32_t stencilfail_bf : 3;
    uint32_t stencilzpass_bf : 3;
    uint32_t stencilzfail_bf : 3;
  };
};
static_assert(sizeof(RB_DEPTHCONTROL) == 4);

union alignas(uint32_t) RB_STENCILREFMASK {
  uint32_t value;
  struct {
    uint32_t stencilref : 8;
    uint32_t stencilmask : 8;
    uint32_t stencilwritemask : 8;
    uint32_t pad_24 : 8;
  };
};
static_assert(sizeof(RB_STENCILREFMASK) == 4);

union alignas(uint32_t) SQ_PROGRAM_CNTL {
  uint32_t value;
  struct {
    uint32_t vs_num_reg : 6;
    uint32_t pad_6 : 2;
    uint32_t ps_num_reg : 6;
    uint32_t pad_14 : 2;
    uint32_t vs_resource : 1;
    uint32_t ps_resource : 1;
    uint32_t param_gen : 1;
    uint32_t gen_index_pix : 1;
    uint32_t vs_export_count : 4;
    uint32_t vs_export_mode : 3;
    uint32_t ps_export_mode : 4;
    uint32_t gen_index_vtx : 1;
  };
};
static_assert(sizeof(SQ_PROGRAM_CNTL) == 4);

union alignas(uint32_t) PA_SU_SC_MODE_CNTL {
  uint32_t value;
  struct {
    uint32_t cull_front : 1;
    uint32_t cull_back : 1;
    uint32_t face : 1;
    uint32_t poly_mode : 2;
    uint32_t polymode_front_ptype : 3;
    uint32_t polymode_back_ptype : 3;
    uint32_t poly_offset_front_enable : 1;
    uint32_t poly_offset_back_enable : 1;
    uint32_t poly_offset_para_enable : 1;
    uint32_t pad_14 : 1;
    uint32_t msaa_enable : 1;
    uint32_t vtx_window_offset_enable : 1;
    uint32_t pad_17 : 2;
    uint32_t provoking_vtx_last : 1;
    uint32_t persp_corr_dis : 1;
    uint32_t multi_prim_ib_ena : 1;
    uint32_t pad_22 : 1;
    uint32_t quad_order_enable : 1;
    uint32_t sc_one_quad_per_clock : 1;
    uint32_t pad_25 : 7;
  };
};
static_assert(sizeof(PA_SU_SC_MODE_CNTL) == 4);

union alignas(uint32_t) PA_SU_VTX_CNTL {
  uint32_t value;
  struct {
    uint32_t pix_center : 1;
    uint32_t round_mode : 2;
    uint32_t quant_mode : 3;
    uint32_t pad_6 : 26;
  };
};
static_assert(sizeof(PA_SU_VTX_CNTL) == 4);

union alignas(uint32_t) PA_CL_CLIP_CNTL {
  uint32_t value;
  struct {
    uint32_t ucp_ena : 6;
    uint32_t pad_6 : 8;
    uint32_t ps_ucp_mode : 2;
    uint32_t clip_disable : 1;
    uint32_t ucp_cull_only_ena : 1;
    uint32_t boundary_edge_flag_ena : 1;
    uint32_t dx_clip_space_def : 1;
    uint32_t dis_clip_err_detect : 1;
    uint32_t vtx_kill_or : 1;
    uint32_t xy_nan_retain : 1;
    uint32_t z_nan_retain : 1;
    uint32_t w_nan_retain : 1;
    uint32_t pad_25 : 7;
  };
};
static_assert(sizeof(PA_CL_CLIP_CNTL) == 4);

union alignas(uint32_t) PA_CL_VTE_CNTL {
  uint32_t value;
  struct {
    uint32_t vport_x_scale_ena : 1;
    uint32_t vport_x_offset_ena : 1;
    uint32_t vport_y_scale_ena : 1;
    uint32_t vport_y_offset_ena : 1;
    uint32_t vport_z_scale_ena : 1;
    uint32_t vport_z_offset_ena : 1;
    uint32_t pad_6 : 2;
    uint32_t vtx_xy_fmt : 1;
    uint32_t vtx_z_fmt : 1;
    uint32_t vtx_w0_fmt : 1;
    uint32_t perfcounter_ref : 1;
    uint32_t pad_12 : 20;
  };
};
static_assert(sizeof(PA_CL_VTE_CNTL) == 4);

union alignas(uint32_t) PA_SC_SCREEN_SCISSOR_TL {
  uint32_t value;
  struct {
    int32_t tl_x : 15;
    uint32_t pad_15 : 1;
    int32_t tl_y : 15;
    uint32_t pad_31 : 1;
  };
};
static_assert(sizeof(PA_SC_SCREEN_SCISSOR_TL) == 4);

union alignas(uint32_t) PA_SC_SCREEN_SCISSOR_BR {
  uint32_t value;
  struct {
    int32_t br_x : 15;
    uint32_t pad_15 : 1;
    int32_t br_y : 15;
    uint32_t pad_31 : 1;
  };
};
static_assert(sizeof(PA_SC_SCREEN_SCISSOR_BR) == 4);

union alignas(uint32_t) PA_SC_WINDOW_OFFSET {
  uint32_t value;
  struct {
    int32_t window_x_offset : 15;
    uint32_t pad_15 : 1;
    int32_t window_y_offset : 15;
    uint32_t pad_31 : 1;
  };
};
static_assert(sizeof(PA_SC_WINDOW_OFFSET) == 4);

union alignas(uint32_t) PA_SC_WINDOW_SCISSOR_TL {
  uint32_t value;
  struct {
    uint32_t tl_x : 14;
    uint32_t pad_14 : 2;
    uint32_t tl_y : 14;
    uint32_t pad_30 : 1;
    uint32_t window_offset_disable : 1;
  };
};
static_assert(sizeof(PA_SC_WINDOW_SCISSOR_TL) == 4);

union alignas(uint32_t) PA_SC_WINDOW_SCISSOR_BR {
  uint32_t value;
  struct {
    uint32_t br_x : 14;
    uint32_t pad_14 : 2;
    uint32_t br_y : 14;
    uint32_t pad_30 : 2;
  };
};
static_assert(sizeof(PA_SC_WINDOW_SCISSOR_BR) == 4);

union alignas(uint32_t) PA_SU_POINT_SIZE {
  uint32_t value;
  struct {
    uint32_t height : 16;
    uint32_t width : 16;
  };
};
static_assert(sizeof(PA_SU_POINT_SIZE) == 4);

union alignas(uint32_t) PA_SU_POINT_MINMAX {
  uint32_t value;
  struct {
    uint32_t min_size : 16;
    uint32_t max_size : 16;
  };
};
static_assert(sizeof(PA_SU_POINT_MINMAX) == 4);

union alignas(uint32_t) RB_COPY_CONTROL {
  uint32_t value;
  struct {
    uint32_t copy_src_select : 3;
    uint32_t pad_3 : 1;
    uint32_t copy_sample_select : 3;
    uint32_t pad_7 : 1;
    uint32_t color_clear_enable : 1;
    uint32_t depth_clear_enable : 1;
    uint32_t pad_10 : 10;
    uint32_t copy_command : 2;
    uint32_t pad_22 : 10;
  };
};
static_assert(sizeof(RB_COPY_CONTROL) == 4);

union alignas(uint32_t) RB_COPY_DEST_INFO {
  uint32_t value;
  struct {
    uint32_t copy_dest_endian : 3;
    uint32_t copy_dest_array : 1;
    uint32_t copy_dest_layer : 3;
    uint32_t copy_dest_format : 6;
    uint32_t copy_dest_number : 3;
    int32_t copy_dest_exp_bias : 6;
    uint32_t pad_22 : 2;
    uint32_t copy_dest_swap : 1;
    uint32_t pad_25 : 7;
  };
};
static_assert(sizeof(RB_COPY_DEST_INFO) == 4);

// ---------------------------------------------------------------- helpers

constexpr uint32_t SurfaceSamples(uint32_t surface_info) {
  const uint32_t msaa = (surface_info >> 16) & 3u;
  return msaa >= 2u ? 4u : (msaa == 1u ? 2u : 1u);
}

constexpr bool IsColorRenderTargetFormat64bpp(ColorRenderTargetFormat format) {
  return format == ColorRenderTargetFormat::k_16_16_16_16 ||
         format == ColorRenderTargetFormat::k_16_16_16_16_FLOAT ||
         format == ColorRenderTargetFormat::k_32_32_FLOAT;
}

constexpr bool IsColorRenderTargetFormat7e3(ColorRenderTargetFormat format) {
  return format == ColorRenderTargetFormat::k_2_10_10_10_FLOAT ||
         format == ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16;
}

constexpr ColorRenderTargetFormat GetStorageColorFormat(ColorRenderTargetFormat format) {
  switch (format) {
    case ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10:
      return ColorRenderTargetFormat::k_2_10_10_10;
    case ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16:
      return ColorRenderTargetFormat::k_2_10_10_10_FLOAT;
    default:
      return format;
  }
}

constexpr uint32_t GetColorRenderTargetFormatComponentCount(ColorRenderTargetFormat format) {
  switch (format) {
    case ColorRenderTargetFormat::k_8_8_8_8:
    case ColorRenderTargetFormat::k_8_8_8_8_GAMMA:
    case ColorRenderTargetFormat::k_2_10_10_10:
    case ColorRenderTargetFormat::k_2_10_10_10_FLOAT:
    case ColorRenderTargetFormat::k_16_16_16_16:
    case ColorRenderTargetFormat::k_16_16_16_16_FLOAT:
    case ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10:
    case ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16:
      return 4;
    case ColorRenderTargetFormat::k_16_16:
    case ColorRenderTargetFormat::k_16_16_FLOAT:
    case ColorRenderTargetFormat::k_32_32_FLOAT:
      return 2;
    case ColorRenderTargetFormat::k_32_FLOAT:
      return 1;
    default:
      return 0;
  }
}

constexpr uint32_t GetSurfacePitchTiles(uint32_t pitch_pixels, MSAASamples msaa_samples,
                                        bool is_64bpp) {
  uint32_t pitch_samples = pitch_pixels << (msaa_samples >= MSAASamples::k4X ? 1u : 0u);
  uint32_t pitch_tiles = (pitch_samples + (kEDRAMTileWidthSamples - 1u)) / kEDRAMTileWidthSamples;
  if (is_64bpp) pitch_tiles <<= 1;
  return pitch_tiles;
}

constexpr TextureFormat GetBaseFormat(TextureFormat format) {
  switch (format) {
    case TextureFormat::k_16_EXPAND:
      return TextureFormat::k_16_FLOAT;
    case TextureFormat::k_16_16_EXPAND:
      return TextureFormat::k_16_16_FLOAT;
    case TextureFormat::k_16_16_16_16_EXPAND:
      return TextureFormat::k_16_16_16_16_FLOAT;
    case TextureFormat::k_8_8_8_8_AS_16_16_16_16:
      return TextureFormat::k_8_8_8_8;
    case TextureFormat::k_DXT1_AS_16_16_16_16:
      return TextureFormat::k_DXT1;
    case TextureFormat::k_DXT2_3_AS_16_16_16_16:
      return TextureFormat::k_DXT2_3;
    case TextureFormat::k_DXT4_5_AS_16_16_16_16:
      return TextureFormat::k_DXT4_5;
    case TextureFormat::k_2_10_10_10_AS_16_16_16_16:
      return TextureFormat::k_2_10_10_10;
    case TextureFormat::k_10_11_11_AS_16_16_16_16:
      return TextureFormat::k_10_11_11;
    case TextureFormat::k_11_11_10_AS_16_16_16_16:
      return TextureFormat::k_11_11_10;
    case TextureFormat::k_8_8_8_8_GAMMA_EDRAM:
      return TextureFormat::k_8_8_8_8;
    default:
      return format;
  }
}

constexpr bool ClampModeUsesBorder(ClampMode m) {
  return m == ClampMode::kClampToBorder || m == ClampMode::kMirrorClampToBorder;
}

inline uint16_t GPUSwap16(uint16_t value, Endian endian) {
  if (endian == Endian::k8in16) {
    return uint16_t((value << 8) | (value >> 8));
  }
  return value;
}

inline uint32_t GPUSwap32(uint32_t value, Endian endian) {
  switch (endian) {
    case Endian::k8in16:
      return ((value & 0x00FF00FFu) << 8) | ((value & 0xFF00FF00u) >> 8);
    case Endian::k8in32:
      return ((value & 0x000000FFu) << 24) | ((value & 0x0000FF00u) << 8) |
             ((value & 0x00FF0000u) >> 8) | ((value & 0xFF000000u) >> 24);
    case Endian::k16in32:
      return (value << 16) | (value >> 16);
    case Endian::kNone:
    default:
      return value;
  }
}

// Converts Xenos 24-bit unorm depth to float32 (Xenia, BSD-3-Clause).
constexpr float UNorm24To32(uint32_t n24) {
  n24 &= 0xFFFFFFu;
  return static_cast<float>(n24 + (n24 >> 23)) * (1.0f / static_cast<float>(1u << 24));
}

// Converts Xenos 20e4 floating-point depth [0, 2) to float32 bits (Xenia, BSD-3-Clause).
inline uint32_t Float20e4To32Bits(uint32_t f24) {
  f24 &= 0xFFFFFFu;
  if (!f24) return 0u;
  uint32_t mantissa = f24 & 0xFFFFFu;
  uint32_t exponent = f24 >> 20;
  if (!exponent) {
    uint32_t mantissa_lzcnt = uint32_t(std::countl_zero(mantissa)) - (32u - 21u);
    exponent = uint32_t(1 - int32_t(mantissa_lzcnt));
    mantissa = (mantissa << mantissa_lzcnt) & 0xFFFFFu;
  }
  return ((exponent + 112u) << 23) | (mantissa << 3);
}

inline float Float20e4To32(uint32_t f24) {
  return std::bit_cast<float>(Float20e4To32Bits(f24));
}

// Converts float32 to Xenos 20e4 depth (truncating by default, matching ReXGlue/Xenia).
inline uint32_t Float32To20e4(float value, bool round_to_nearest_even = false) {
  if (!(value > 0.0f)) return 0u;  // Handles NaN, -Inf, negative, and 0.
  if (value >= 1.99999988f) return 0xFFFFFFu;
  uint32_t u = std::bit_cast<uint32_t>(value);
  if (u < 0x38800000u) {
    uint32_t shift = 113u - (u >> 23);
    u = shift < 24u ? (((u & 0x7FFFFFu) | 0x800000u) >> shift) : 0u;
  } else {
    u += 0xC8000000u;
  }
  if (round_to_nearest_even) {
    u += 3u + ((u >> 3) & 1u);
  }
  return std::min((u >> 3) & 0x1FFFFFFu, 0xFFFFFFu);
}

// Xenos 7e3 unsigned floating-point [0, 31.875]: cannot hold negatives, Inf, or NaN.
// NaN and negatives clamp to 0; +Inf and values > 31.875 clamp to 31.875 (0x3FF).
inline uint32_t Float32To7e3(float value) {
  if (!(value > 0.0f)) return 0u;  // NaN, -Inf, <= 0 -> 0.
  if (value >= 31.875f) return 0x3FFu;
  uint32_t u = std::bit_cast<uint32_t>(value);
  if (u < 0x3E800000u) {
    // Below 0.25 (2^-2): denormal steps of 2^-9.
    uint32_t t = static_cast<uint32_t>(value * 33554432.0f);  // * 2^25
    return (t + 0x7FFFu + ((t >> 16) & 1u)) >> 16;
  }
  // Normal: round to nearest even at 7 mantissa bits (16 low bits of f32 mantissa).
  uint32_t rounded = u + 0x7FFFu + ((u >> 16) & 1u);
  uint32_t exp = ((rounded >> 23) - 124u) & 7u;
  uint32_t mant = (rounded >> 16) & 0x7Fu;
  return std::min((exp << 7) | mant, 0x3FFu);
}

inline float Float7e3To32(uint32_t f10) {
  f10 &= 0x3FFu;
  if (!f10) return 0.0f;
  uint32_t mantissa = f10 & 0x7Fu;
  uint32_t exponent = f10 >> 7;
  if (!exponent) {
    return static_cast<float>(mantissa) * (1.0f / 512.0f);
  }
  uint32_t bits = ((exponent + 124u) << 23) | (mantissa << 16);
  return std::bit_cast<float>(bits);
}

// Quantizes a float32 channel through Xenos 7e3 (clamping NaN/negatives to 0 and >31.875 to 31.875).
inline float Quantize7e3(float value) {
  return Float7e3To32(Float32To7e3(value));
}

inline uint32_t Log2Floor(uint32_t v) {
  return v ? uint32_t(31 - std::countl_zero(v)) : 0u;
}

inline uint32_t Log2Ceil(uint32_t v) {
  return v <= 1u ? 0u : uint32_t(32 - std::countl_zero(v - 1u));
}

inline uint32_t NextPow2(uint32_t v) {
  if (v <= 1u) return 1u;
  return 1u << Log2Ceil(v);
}

}  // namespace pgr4::metal::xenos
