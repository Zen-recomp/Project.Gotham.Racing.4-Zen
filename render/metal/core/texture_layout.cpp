// Portable guest texture layout, Metal host format table, tiled addressing, and CPU untiling.
//
// Tiling math, packed mip offsets, and guest layout calculations follow Xenia / ReXGlue
// (BSD-3-Clause, Copyright Ben Vanik & Xenia contributors; Tom Clay).
// Host format table, fetch-to-key decoding, and per-block conversions follow pgr4-native
// (MIT License, Copyright 2026 the pgr4-native authors).
#include "texture_layout.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace pgr4::metal {

namespace {

using xenos::ClampMode;
using xenos::DataDimension;
using xenos::Endian;
using xenos::FetchConstantType;
using xenos::TextureFetch;
using xenos::TextureFormat;
using xenos::TextureSign;

constexpr uint32_t AlignUp(uint32_t v, uint32_t align) {
  return (v + align - 1u) & ~(align - 1u);
}

constexpr uint64_t AlignUp64(uint64_t v, uint64_t align) {
  return (v + align - 1u) & ~(align - 1u);
}

// Complete 64-entry Xenos TextureFormat table (derived from Xenia texture_info_formats.cc, BSD-3).
// FormatInfo::bytes_per_block() = block_width * block_height * bits_per_pixel / 8.
constexpr std::array<GuestFormatInfo, 64> kGuestFormats = {{
    {TextureFormat::k_1_REVERSE, "k_1_REVERSE", 1, 1, 1, false},
    {TextureFormat::k_1, "k_1", 1, 1, 1, false},
    {TextureFormat::k_8, "k_8", 1, 1, 8, false},
    {TextureFormat::k_1_5_5_5, "k_1_5_5_5", 1, 1, 16, false},
    {TextureFormat::k_5_6_5, "k_5_6_5", 1, 1, 16, false},
    {TextureFormat::k_6_5_5, "k_6_5_5", 1, 1, 16, false},
    {TextureFormat::k_8_8_8_8, "k_8_8_8_8", 1, 1, 32, false},
    {TextureFormat::k_2_10_10_10, "k_2_10_10_10", 1, 1, 32, false},
    {TextureFormat::k_8_A, "k_8_A", 1, 1, 8, false},
    {TextureFormat::k_8_B, "k_8_B", 1, 1, 8, false},
    {TextureFormat::k_8_8, "k_8_8", 1, 1, 16, false},
    {TextureFormat::k_Cr_Y1_Cb_Y0_REP, "k_Cr_Y1_Cb_Y0_REP", 2, 1, 16, false},
    {TextureFormat::k_Y1_Cr_Y0_Cb_REP, "k_Y1_Cr_Y0_Cb_REP", 2, 1, 16, false},
    {TextureFormat::k_16_16_EDRAM, "k_16_16_EDRAM", 1, 1, 32, false},
    {TextureFormat::k_8_8_8_8_A, "k_8_8_8_8_A", 1, 1, 32, false},
    {TextureFormat::k_4_4_4_4, "k_4_4_4_4", 1, 1, 16, false},
    {TextureFormat::k_10_11_11, "k_10_11_11", 1, 1, 32, false},
    {TextureFormat::k_11_11_10, "k_11_11_10", 1, 1, 32, false},
    {TextureFormat::k_DXT1, "k_DXT1", 4, 4, 4, true},
    {TextureFormat::k_DXT2_3, "k_DXT2_3", 4, 4, 8, true},
    {TextureFormat::k_DXT4_5, "k_DXT4_5", 4, 4, 8, true},
    {TextureFormat::k_16_16_16_16_EDRAM, "k_16_16_16_16_EDRAM", 1, 1, 64, false},
    {TextureFormat::k_24_8, "k_24_8", 1, 1, 32, false},
    {TextureFormat::k_24_8_FLOAT, "k_24_8_FLOAT", 1, 1, 32, false},
    {TextureFormat::k_16, "k_16", 1, 1, 16, false},
    {TextureFormat::k_16_16, "k_16_16", 1, 1, 32, false},
    {TextureFormat::k_16_16_16_16, "k_16_16_16_16", 1, 1, 64, false},
    {TextureFormat::k_16_EXPAND, "k_16_EXPAND", 1, 1, 16, false},
    {TextureFormat::k_16_16_EXPAND, "k_16_16_EXPAND", 1, 1, 32, false},
    {TextureFormat::k_16_16_16_16_EXPAND, "k_16_16_16_16_EXPAND", 1, 1, 64, false},
    {TextureFormat::k_16_FLOAT, "k_16_FLOAT", 1, 1, 16, false},
    {TextureFormat::k_16_16_FLOAT, "k_16_16_FLOAT", 1, 1, 32, false},
    {TextureFormat::k_16_16_16_16_FLOAT, "k_16_16_16_16_FLOAT", 1, 1, 64, false},
    {TextureFormat::k_32, "k_32", 1, 1, 32, false},
    {TextureFormat::k_32_32, "k_32_32", 1, 1, 64, false},
    {TextureFormat::k_32_32_32_32, "k_32_32_32_32", 1, 1, 128, false},
    {TextureFormat::k_32_FLOAT, "k_32_FLOAT", 1, 1, 32, false},
    {TextureFormat::k_32_32_FLOAT, "k_32_32_FLOAT", 1, 1, 64, false},
    {TextureFormat::k_32_32_32_32_FLOAT, "k_32_32_32_32_FLOAT", 1, 1, 128, false},
    {TextureFormat::k_32_AS_8, "k_32_AS_8", 1, 1, 32, false},
    {TextureFormat::k_32_AS_8_8, "k_32_AS_8_8", 1, 1, 32, false},
    {TextureFormat::k_16_MPEG, "k_16_MPEG", 1, 1, 16, false},
    {TextureFormat::k_16_16_MPEG, "k_16_16_MPEG", 1, 1, 32, false},
    {TextureFormat::k_8_INTERLACED, "k_8_INTERLACED", 1, 1, 8, false},
    {TextureFormat::k_32_AS_8_INTERLACED, "k_32_AS_8_INTERLACED", 1, 1, 32, false},
    {TextureFormat::k_32_AS_8_8_INTERLACED, "k_32_AS_8_8_INTERLACED", 1, 1, 32, false},
    {TextureFormat::k_16_INTERLACED, "k_16_INTERLACED", 1, 1, 16, false},
    {TextureFormat::k_16_MPEG_INTERLACED, "k_16_MPEG_INTERLACED", 1, 1, 16, false},
    {TextureFormat::k_16_16_MPEG_INTERLACED, "k_16_16_MPEG_INTERLACED", 1, 1, 32, false},
    {TextureFormat::k_DXN, "k_DXN", 4, 4, 8, true},
    {TextureFormat::k_8_8_8_8_AS_16_16_16_16, "k_8_8_8_8_AS_16_16_16_16", 1, 1, 32, false},
    {TextureFormat::k_DXT1_AS_16_16_16_16, "k_DXT1_AS_16_16_16_16", 4, 4, 4, true},
    {TextureFormat::k_DXT2_3_AS_16_16_16_16, "k_DXT2_3_AS_16_16_16_16", 4, 4, 8, true},
    {TextureFormat::k_DXT4_5_AS_16_16_16_16, "k_DXT4_5_AS_16_16_16_16", 4, 4, 8, true},
    {TextureFormat::k_2_10_10_10_AS_16_16_16_16, "k_2_10_10_10_AS_16_16_16_16", 1, 1, 32, false},
    {TextureFormat::k_10_11_11_AS_16_16_16_16, "k_10_11_11_AS_16_16_16_16", 1, 1, 32, false},
    {TextureFormat::k_11_11_10_AS_16_16_16_16, "k_11_11_10_AS_16_16_16_16", 1, 1, 32, false},
    {TextureFormat::k_32_32_32_FLOAT, "k_32_32_32_FLOAT", 1, 1, 96, false},
    {TextureFormat::k_DXT3A, "k_DXT3A", 4, 4, 4, true},
    {TextureFormat::k_DXT5A, "k_DXT5A", 4, 4, 4, true},
    {TextureFormat::k_CTX1, "k_CTX1", 4, 4, 4, true},
    {TextureFormat::k_DXT3A_AS_1_1_1_1, "k_DXT3A_AS_1_1_1_1", 4, 4, 4, true},
    {TextureFormat::k_8_8_8_8_GAMMA_EDRAM, "k_8_8_8_8_GAMMA_EDRAM", 1, 1, 32, false},
    {TextureFormat::k_2_10_10_10_FLOAT_EDRAM, "k_2_10_10_10_FLOAT_EDRAM", 1, 1, 32, false},
}};

using M = MetalPixelFormat;
using C = TextureConversion;

struct FormatEntry {
  TextureFormat format;
  MetalHostFormat host;
};

// Metal host format table: covers every format PGR4 uses (matching pgr4-native texture_layout.cpp)
// plus additional Xenos formats (DXT5A/BC4, DXT3A, CTX1, 1_5_5_5, 4_4_4_4, 8_A/8_B/8_8_8_8_A,
// 2_10_10_10_FLOAT_EDRAM). BC1-BC5 stay compressed on the Metal GPU.
constexpr FormatEntry kMetalFormats[] = {
    {TextureFormat::k_8,
     {M::kR8Unorm, M::kR8Snorm, M::kInvalid, C::kCopy, false, 1, xenos::kSwizzleRRRR}},
    {TextureFormat::k_8_A,
     {M::kR8Unorm, M::kR8Snorm, M::kInvalid, C::kCopy, false, 1, xenos::kSwizzleRRRR}},
    {TextureFormat::k_8_B,
     {M::kR8Unorm, M::kR8Snorm, M::kInvalid, C::kCopy, false, 1, xenos::kSwizzleRRRR}},
    {TextureFormat::k_1_5_5_5,
     {M::kA1BGR5Unorm, M::kInvalid, M::kInvalid, C::kCopy, false, 2, xenos::kSwizzleRGBA}},
    {TextureFormat::k_4_4_4_4,
     {M::kABGR4Unorm, M::kInvalid, M::kInvalid, C::kCopy, false, 2, xenos::kSwizzleRGBA}},
    {TextureFormat::k_5_6_5,
     {M::kB5G6R5Unorm, M::kInvalid, M::kInvalid, C::kR5G6B5ToB5G6R5, false, 2, xenos::kSwizzleRGBB}},
    {TextureFormat::k_6_5_5,
     {M::kB5G6R5Unorm, M::kInvalid, M::kInvalid, C::kR5G5B6ToB5G6R5WithRBGASwizzle, false, 2,
      xenos::kSwizzleRBGG}},
    {TextureFormat::k_8_8_8_8,
     {M::kRGBA8Unorm, M::kRGBA8Snorm, M::kRGBA8Unorm_sRGB, C::kCopy, false, 4, xenos::kSwizzleRGBA}},
    {TextureFormat::k_8_8_8_8_A,
     {M::kRGBA8Unorm, M::kRGBA8Snorm, M::kRGBA8Unorm_sRGB, C::kCopy, false, 4, xenos::kSwizzleRGBA}},
    {TextureFormat::k_2_10_10_10,
     {M::kRGB10A2Unorm, M::kInvalid, M::kInvalid, C::kCopy, false, 4, xenos::kSwizzleRGBA}},
    {TextureFormat::k_8_8,
     {M::kRG8Unorm, M::kRG8Snorm, M::kInvalid, C::kCopy, false, 2, xenos::kSwizzleRGGG}},
    {TextureFormat::k_DXT1,
     {M::kBC1_RGBA, M::kInvalid, M::kInvalid, C::kCopy, true, 8, xenos::kSwizzleRGBA}},
    {TextureFormat::k_DXT2_3,
     {M::kBC2_RGBA, M::kInvalid, M::kInvalid, C::kCopy, true, 16, xenos::kSwizzleRGBA}},
    {TextureFormat::k_DXT4_5,
     {M::kBC3_RGBA, M::kInvalid, M::kInvalid, C::kCopy, true, 16, xenos::kSwizzleRGBA}},
    {TextureFormat::k_DXT5A,
     {M::kBC4_RUnorm, M::kBC4_RSnorm, M::kInvalid, C::kCopy, true, 8, xenos::kSwizzleRRRR}},
    {TextureFormat::k_DXN,
     {M::kBC5_RGUnorm, M::kBC5_RGSnorm, M::kInvalid, C::kCopy, true, 16, xenos::kSwizzleRGGG}},
    {TextureFormat::k_24_8,
     {M::kR32Float, M::kR32Float, M::kInvalid, C::kDepthUnorm24ToFloat32, false, 4,
      xenos::kSwizzleRRRR}},
    {TextureFormat::k_24_8_FLOAT,
     {M::kR32Float, M::kR32Float, M::kInvalid, C::kDepthFloat24ToFloat32, false, 4,
      xenos::kSwizzleRRRR}},
    {TextureFormat::k_16,
     {M::kR16Unorm, M::kR16Snorm, M::kInvalid, C::kCopy, false, 2, xenos::kSwizzleRRRR}},
    {TextureFormat::k_16_16,
     {M::kRG16Unorm, M::kRG16Snorm, M::kInvalid, C::kCopy, false, 4, xenos::kSwizzleRGGG}},
    {TextureFormat::k_16_16_16_16,
     {M::kRGBA16Unorm, M::kRGBA16Snorm, M::kInvalid, C::kCopy, false, 8, xenos::kSwizzleRGBA}},
    {TextureFormat::k_16_FLOAT,
     {M::kR16Float, M::kR16Float, M::kInvalid, C::kCopy, false, 2, xenos::kSwizzleRRRR}},
    {TextureFormat::k_16_16_FLOAT,
     {M::kRG16Float, M::kRG16Float, M::kInvalid, C::kCopy, false, 4, xenos::kSwizzleRGGG}},
    {TextureFormat::k_16_16_16_16_FLOAT,
     {M::kRGBA16Float, M::kRGBA16Float, M::kInvalid, C::kCopy, false, 8, xenos::kSwizzleRGBA}},
    {TextureFormat::k_32_FLOAT,
     {M::kR32Float, M::kR32Float, M::kInvalid, C::kCopy, false, 4, xenos::kSwizzleRRRR}},
    {TextureFormat::k_32_32_FLOAT,
     {M::kRG32Float, M::kRG32Float, M::kInvalid, C::kCopy, false, 8, xenos::kSwizzleRGGG}},
    {TextureFormat::k_32_32_32_32_FLOAT,
     {M::kRGBA32Float, M::kRGBA32Float, M::kInvalid, C::kCopy, false, 16, xenos::kSwizzleRGBA}},
    {TextureFormat::k_DXT3A,
     {M::kR8Unorm, M::kInvalid, M::kInvalid, C::kDXT3AToR8, false, 1, xenos::kSwizzleRRRR}},
    {TextureFormat::k_DXT3A_AS_1_1_1_1,
     {M::kRGBA8Unorm, M::kInvalid, M::kInvalid, C::kDXT3AAs1111ToRGBA8, false, 4,
      xenos::kSwizzleRGBA}},
    {TextureFormat::k_CTX1,
     {M::kRG8Unorm, M::kInvalid, M::kInvalid, C::kCTX1ToRG8, false, 2, xenos::kSwizzleRGGG}},
    {TextureFormat::k_2_10_10_10_FLOAT_EDRAM,
     {M::kRGBA16Float, M::kRGBA16Float, M::kInvalid, C::kFloat7e3ToRGBA16F, false, 8,
      xenos::kSwizzleRGBA}},
};

constexpr std::array<int8_t, 64> kMetalFormatIndex = [] {
  std::array<int8_t, 64> idx{};
  idx.fill(-1);
  for (size_t i = 0; i < std::size(kMetalFormats); ++i) {
    idx[static_cast<size_t>(kMetalFormats[i].format)] = static_cast<int8_t>(i);
  }
  return idx;
}();

void ConvertRowInPlace(TextureConversion conversion, uint8_t* row, uint32_t bytes) {
  switch (conversion) {
    case C::kCopy:
      return;
    case C::kR5G6B5ToB5G6R5:
      for (uint32_t i = 0; i + 2 <= bytes; i += 2) {
        uint16_t v;
        std::memcpy(&v, row + i, 2);
        v = uint16_t((v & 0x07E0u) | ((v & 0x001Fu) << 11) | ((v & 0xF800u) >> 11));
        std::memcpy(row + i, &v, 2);
      }
      return;
    case C::kR5G5B6ToB5G6R5WithRBGASwizzle:
      for (uint32_t i = 0; i + 2 <= bytes; i += 2) {
        uint16_t v;
        std::memcpy(&v, row + i, 2);
        v = uint16_t((v & 0x001Fu) | ((v & 0x03E0u) << 6) | ((v & 0xFC00u) >> 5));
        std::memcpy(row + i, &v, 2);
      }
      return;
    case C::kDepthUnorm24ToFloat32:
      for (uint32_t i = 0; i + 4 <= bytes; i += 4) {
        uint32_t v;
        std::memcpy(&v, row + i, 4);
        float f = xenos::UNorm24To32(v >> 8);
        std::memcpy(row + i, &f, 4);
      }
      return;
    case C::kDepthFloat24ToFloat32:
      for (uint32_t i = 0; i + 4 <= bytes; i += 4) {
        uint32_t v;
        std::memcpy(&v, row + i, 4);
        uint32_t bits = xenos::Float20e4To32Bits(v >> 8);
        std::memcpy(row + i, &bits, 4);
      }
      return;
    default:
      return;
  }
}

uint16_t Float32ToIEEE16(float value) {
  uint32_t u = std::bit_cast<uint32_t>(value);
  uint32_t sign = (u >> 16) & 0x8000u;
  uint32_t abs_u = u & 0x7FFFFFFFu;
  if (abs_u >= 0x47800000u) {
    if (abs_u > 0x7F800000u) return uint16_t(sign | 0x7E00u);  // NaN
    return uint16_t(sign | 0x7C00u);                           // Inf
  }
  if (abs_u < 0x38800000u) {
    if (abs_u < 0x33000000u) return uint16_t(sign);
    uint32_t shift = 113u - (abs_u >> 23);
    uint32_t mant = (0x800000u | (abs_u & 0x7FFFFFu)) >> shift;
    return uint16_t(sign | ((mant + 0x1000u) >> 13));
  }
  uint32_t exp = (abs_u >> 23) - 112u;
  uint32_t mant = (abs_u & 0x7FFFFFu) + 0x1000u;
  if (mant & 0x800000u) {
    mant = 0;
    ++exp;
  }
  return uint16_t(sign | (exp << 10) | (mant >> 13));
}

void Decompress4x4Block(TextureConversion conv, const uint8_t* block, uint8_t* out_base,
                        uint32_t row_pitch, uint32_t valid_w, uint32_t valid_h) {
  if (conv == C::kDXT3AToR8) {
    for (uint32_t r = 0; r < valid_h; ++r) {
      uint16_t row_bits;
      std::memcpy(&row_bits, block + r * 2, 2);
      uint8_t* dst = out_base + r * row_pitch;
      for (uint32_t c = 0; c < valid_w; ++c) {
        uint8_t a4 = uint8_t((row_bits >> (c * 4)) & 0xFu);
        dst[c] = uint8_t((a4 << 4) | a4);
      }
    }
  } else if (conv == C::kDXT3AAs1111ToRGBA8) {
    for (uint32_t r = 0; r < valid_h; ++r) {
      uint16_t row_bits;
      std::memcpy(&row_bits, block + r * 2, 2);
      uint8_t* dst = out_base + r * row_pitch;
      for (uint32_t c = 0; c < valid_w; ++c) {
        uint8_t nibble = uint8_t((row_bits >> (c * 4)) & 0xFu);
        dst[c * 4 + 0] = (nibble & 1u) ? 255u : 0u;
        dst[c * 4 + 1] = (nibble & 2u) ? 255u : 0u;
        dst[c * 4 + 2] = (nibble & 4u) ? 255u : 0u;
        dst[c * 4 + 3] = (nibble & 8u) ? 255u : 0u;
      }
    }
  } else if (conv == C::kCTX1ToRG8) {
    // CTX1 (Xenia BSD-3): 2x RG8 endpoints in bytes 0..3, 4x4 2-bit selectors in bytes 4..7.
    uint8_t r0 = block[0], g0 = block[1], r1 = block[2], g1 = block[3];
    uint8_t pal[4][2];
    pal[0][0] = r0;
    pal[0][1] = g0;
    pal[1][0] = r1;
    pal[1][1] = g1;
    pal[2][0] = uint8_t((2u * r0 + r1 + 1u) / 3u);
    pal[2][1] = uint8_t((2u * g0 + g1 + 1u) / 3u);
    pal[3][0] = uint8_t((r0 + 2u * r1 + 1u) / 3u);
    pal[3][1] = uint8_t((g0 + 2u * g1 + 1u) / 3u);
    uint32_t indices;
    std::memcpy(&indices, block + 4, 4);
    for (uint32_t r = 0; r < valid_h; ++r) {
      uint8_t* dst = out_base + r * row_pitch;
      for (uint32_t c = 0; c < valid_w; ++c) {
        uint32_t sel = (indices >> ((r * 4u + c) * 2u)) & 3u;
        dst[c * 2 + 0] = pal[sel][0];
        dst[c * 2 + 1] = pal[sel][1];
      }
    }
  }
}

void Convert7e3RowToRGBA16F(const uint8_t* src, uint8_t* dst, uint32_t pixels) {
  for (uint32_t i = 0; i < pixels; ++i) {
    uint32_t v;
    std::memcpy(&v, src + i * 4, 4);
    uint16_t out[4];
    out[0] = Float32ToIEEE16(xenos::Float7e3To32(v & 0x3FFu));
    out[1] = Float32ToIEEE16(xenos::Float7e3To32((v >> 10) & 0x3FFu));
    out[2] = Float32ToIEEE16(xenos::Float7e3To32((v >> 20) & 0x3FFu));
    out[3] = Float32ToIEEE16(static_cast<float>((v >> 30) & 3u) * (1.0f / 3.0f));
    std::memcpy(dst + i * 8, out, 8);
  }
}

bool IsBlockDecompression(TextureConversion c) {
  return c == C::kCTX1ToRG8 || c == C::kDXT3AToR8 || c == C::kDXT3AAs1111ToRGBA8;
}

}  // namespace

const GuestFormatInfo* GetGuestFormatInfo(TextureFormat format) {
  uint32_t idx = static_cast<uint32_t>(format);
  if (idx >= kGuestFormats.size()) return nullptr;
  return &kGuestFormats[idx];
}

const MetalHostFormat* GetMetalHostFormat(TextureFormat base_format) {
  uint32_t idx = static_cast<uint32_t>(base_format);
  if (idx >= kMetalFormatIndex.size()) return nullptr;
  int8_t slot = kMetalFormatIndex[idx];
  return slot < 0 ? nullptr : &kMetalFormats[slot].host;
}

uint64_t TextureKey::Hash() const {
  uint64_t a = uint64_t(base_page) | (uint64_t(mip_page) << 20) |
               (uint64_t(uint32_t(format)) << 40) | (uint64_t(uint32_t(endianness)) << 46) |
               (uint64_t(uint32_t(dimension)) << 48) | (uint64_t(tiled) << 50) |
               (uint64_t(packed_mips) << 51) | (uint64_t(mip_max_level) << 52);
  uint64_t b = uint64_t(width) | (uint64_t(height) << 24) |
               (uint64_t(depth_or_array_size) << 48) | (uint64_t(pitch) << 54);
  uint64_t h = a * 0x9E3779B97F4A7C15ull;
  h ^= (b + 0x632BE59BD9B4E019ull + (h << 6) + (h >> 2));
  return h ^ (h >> 31);
}

void GetSubresourcesFromFetchConstant(const TextureFetch& fetch, uint32_t* width_minus_1_out,
                                      uint32_t* height_minus_1_out,
                                      uint32_t* depth_or_array_size_minus_1_out,
                                      uint32_t* base_page_out, uint32_t* mip_page_out,
                                      uint32_t* mip_min_level_out, uint32_t* mip_max_level_out) {
  uint32_t width_minus_1 = 0;
  uint32_t height_minus_1 = 0;
  uint32_t depth_or_array_size_minus_1 = 0;
  switch (static_cast<DataDimension>(fetch.dimension)) {
    case DataDimension::k1D:
      width_minus_1 = fetch.size_1d.width;
      break;
    case DataDimension::k2DOrStacked:
      width_minus_1 = fetch.size_2d.width;
      height_minus_1 = fetch.size_2d.height;
      depth_or_array_size_minus_1 = fetch.stacked ? fetch.size_2d.stack_depth : 0u;
      break;
    case DataDimension::k3D:
      width_minus_1 = fetch.size_3d.width;
      height_minus_1 = fetch.size_3d.height;
      depth_or_array_size_minus_1 = fetch.size_3d.depth;
      break;
    case DataDimension::kCube:
      width_minus_1 = fetch.size_2d.width;
      height_minus_1 = fetch.size_2d.height;
      depth_or_array_size_minus_1 = 5u;
      break;
  }

  uint32_t mip_min_level = fetch.mip_min_level;
  uint32_t mip_max_level = fetch.mip_max_level;
  uint32_t base_page = fetch.base_address & 0x1FFFFu;
  uint32_t mip_page = fetch.mip_address & 0x1FFFFu;

  if (static_cast<DataDimension>(fetch.dimension) == DataDimension::k1D ||
      static_cast<xenos::TextureFilter>(fetch.mip_filter) == xenos::TextureFilter::kBaseMap) {
    mip_min_level = 0;
    mip_max_level = 0;
    mip_page = 0;
  } else {
    uint32_t max_dim = std::max(width_minus_1, height_minus_1);
    if (static_cast<DataDimension>(fetch.dimension) == DataDimension::k3D) {
      max_dim = std::max(max_dim, depth_or_array_size_minus_1);
    }
    uint32_t max_possible_mip = xenos::Log2Floor(max_dim + 1u);
    mip_max_level = std::min(mip_max_level, max_possible_mip);
    mip_min_level = std::min(mip_min_level, mip_max_level);
    if (mip_page == 0) {
      mip_min_level = 0;
      mip_max_level = 0;
    } else if (mip_max_level == 0) {
      mip_page = 0;
    }
  }
  if (mip_min_level > 0) {
    base_page = 0;
  }

  if (width_minus_1_out) *width_minus_1_out = width_minus_1;
  if (height_minus_1_out) *height_minus_1_out = height_minus_1;
  if (depth_or_array_size_minus_1_out) {
    *depth_or_array_size_minus_1_out = depth_or_array_size_minus_1;
  }
  if (base_page_out) *base_page_out = base_page;
  if (mip_page_out) *mip_page_out = mip_page;
  if (mip_min_level_out) *mip_min_level_out = mip_min_level;
  if (mip_max_level_out) *mip_max_level_out = mip_max_level;
}

bool TextureKeyFromFetch(const uint32_t fetch_dwords[6], TextureKey* out) {
  TextureFetch fetch{};
  std::memcpy(&fetch, fetch_dwords, sizeof(fetch));
  if (static_cast<FetchConstantType>(fetch.type) != FetchConstantType::kTexture) {
    return false;
  }
  uint32_t w1 = 0, h1 = 0, d1 = 0, base_page = 0, mip_page = 0, mip_max_level = 0;
  GetSubresourcesFromFetchConstant(fetch, &w1, &h1, &d1, &base_page, &mip_page, nullptr,
                                   &mip_max_level);
  if (base_page == 0 && mip_page == 0) return false;
  auto dim = static_cast<DataDimension>(fetch.dimension);
  if (dim == DataDimension::k1D &&
      (w1 >= xenos::kTexture2DCubeMaxWidthHeight || fetch.tiled || fetch.packed_mips)) {
    return false;
  }
  TextureKey k;
  k.base_page = base_page;
  k.mip_page = mip_page;
  k.width = w1 + 1u;
  k.height = h1 + 1u;
  k.depth_or_array_size = d1 + 1u;
  k.pitch = fetch.pitch;
  k.mip_max_level = mip_max_level;
  k.format = xenos::GetBaseFormat(static_cast<TextureFormat>(fetch.format));
  k.endianness = static_cast<Endian>(fetch.endianness);
  k.dimension = dim;
  k.tiled = fetch.tiled != 0;
  k.packed_mips = fetch.packed_mips != 0;
  *out = k;
  return true;
}

uint8_t SwizzleSigns(const TextureFetch& fetch) {
  uint32_t signs = 0;
  bool any_non_signed = false;
  uint32_t const_mask = 0;
  const uint32_t src_signs[4] = {fetch.sign_x, fetch.sign_y, fetch.sign_z, fetch.sign_w};
  for (uint32_t i = 0; i < 4u; ++i) {
    uint32_t swiz = (fetch.swizzle >> (3u * i)) & 7u;
    if (swiz < 4u) {
      uint32_t s = src_signs[swiz];
      signs |= s << (2u * i);
      if (s != static_cast<uint32_t>(TextureSign::kSigned)) {
        any_non_signed = true;
      }
    } else {
      const_mask |= 1u << i;
    }
  }
  if (!any_non_signed && const_mask != 0xFu) {
    // All non-constant components are kSigned -> constants also treated as kSigned (Xenia rule).
    for (uint32_t i = 0; i < 4u; ++i) {
      if (const_mask & (1u << i)) {
        signs |= static_cast<uint32_t>(TextureSign::kSigned) << (2u * i);
      }
    }
  }
  return static_cast<uint8_t>(signs);
}

void GetClampModesForDimension(const TextureFetch& fetch, ClampMode& clamp_x_out,
                               ClampMode& clamp_y_out, ClampMode& clamp_z_out) {
  switch (static_cast<DataDimension>(fetch.dimension)) {
    case DataDimension::k1D:
      clamp_x_out = static_cast<ClampMode>(fetch.clamp_x);
      clamp_y_out = ClampMode::kClampToEdge;
      clamp_z_out = ClampMode::kClampToEdge;
      break;
    case DataDimension::k2DOrStacked:
      clamp_x_out = static_cast<ClampMode>(fetch.clamp_x);
      clamp_y_out = static_cast<ClampMode>(fetch.clamp_y);
      clamp_z_out = ClampMode::kClampToEdge;
      break;
    case DataDimension::k3D:
      clamp_x_out = static_cast<ClampMode>(fetch.clamp_x);
      clamp_y_out = static_cast<ClampMode>(fetch.clamp_y);
      clamp_z_out = static_cast<ClampMode>(fetch.clamp_z);
      break;
    case DataDimension::kCube:
      clamp_x_out = ClampMode::kClampToEdge;
      clamp_y_out = ClampMode::kClampToEdge;
      clamp_z_out = ClampMode::kClampToEdge;
      break;
  }
}

Swizzle4 ComposeSwizzle(uint32_t guest_swizzle, uint32_t host_swizzle) {
  SwizzleChannel out[4];
  for (uint32_t i = 0; i < 4u; ++i) {
    uint32_t c = (guest_swizzle >> (3u * i)) & 7u;
    uint32_t h = (c >= xenos::kSwizzle0) ? (c & 5u) : ((host_swizzle >> (3u * c)) & 7u);
    out[i] = static_cast<SwizzleChannel>(h);
  }
  return {out[0], out[1], out[2], out[3]};
}

// Exact Xenos 2D tiled byte offset (Xenia / ReXGlue BSD-3-Clause).
int32_t GetTiledOffset2D(int32_t x, int32_t y, uint32_t pitch_blocks,
                         uint32_t bytes_per_block_log2) {
  uint32_t aligned_pitch_tiles = (pitch_blocks + 31u) >> 5;
  int32_t macro = ((x >> 5) + (y >> 5) * static_cast<int32_t>(aligned_pitch_tiles))
                  << (bytes_per_block_log2 + 7u);
  int32_t micro = ((x & 7) + ((y & 0xE) << 2)) << bytes_per_block_log2;
  int32_t offset = macro + ((micro & ~0xF) << 1) + (micro & 0xF) + ((y & 1) << 4);
  return ((offset & ~0x1FF) << 3) + ((y & 16) << 7) + ((offset & 0x1C0) << 2) +
         (((((y & 8) >> 2) + (x >> 3)) & 3) << 6) + (offset & 0x3F);
}

// Exact Xenos 3D tiled byte offset (Xenia / ReXGlue BSD-3-Clause).
int32_t GetTiledOffset3D(int32_t x, int32_t y, int32_t z, uint32_t pitch_blocks,
                         uint32_t height_blocks, uint32_t bytes_per_block_log2) {
  uint32_t aligned_pitch_tiles = (pitch_blocks + 31u) >> 5;
  uint32_t aligned_height_tiles = ((height_blocks + 31u) >> 4) & ~1u;
  int32_t macro_outer =
      ((static_cast<int32_t>(static_cast<uint32_t>(y) >> 4)) +
       (z >> 2) * static_cast<int32_t>(aligned_height_tiles)) *
      static_cast<int32_t>(aligned_pitch_tiles);
  int32_t macro = (((x >> 5) + macro_outer) << (bytes_per_block_log2 + 6u)) & 0x0FFFFFFF;
  int32_t micro = (((x & 7) + ((y & 6) << 2)) << (bytes_per_block_log2 + 6u)) >> 6;
  int32_t offset_outer = static_cast<int32_t>(static_cast<uint32_t>(y) >> 3) + (z >> 2);
  int32_t offset1 = (offset_outer & 1) << 11;
  int32_t offset2 = ((((static_cast<uint32_t>(x) >> 2) & 6u) +
                      (static_cast<uint32_t>(offset_outer) << 2)) &
                     6u)
                    << 5;
  int32_t offset = (macro << 2) + ((micro & 0x7FFFFFF0) << 1) + (micro & 0xF) + ((y & 1) << 4) +
                   ((z & 3) << (bytes_per_block_log2 + 6u));
  return ((offset & ~0x1FF) << 3) + ((offset & 0x1C0) << 2) + offset1 + offset2 + (offset & 0x3F);
}

uint32_t GetTiledAddressUpperBound2D(uint32_t right, uint32_t bottom, uint32_t pitch_blocks,
                                     uint32_t bytes_per_block_log2) {
  if (!right || !bottom) return 0u;
  uint32_t base = static_cast<uint32_t>(GetTiledOffset2D(
      static_cast<int32_t>((right - 1u) & ~(xenos::kTextureTileWidthHeight - 1u)),
      static_cast<int32_t>((bottom - 1u) & ~(xenos::kTextureTileWidthHeight - 1u)), pitch_blocks,
      bytes_per_block_log2));
  uint32_t tile_span = (bytes_per_block_log2 == 0u)
                           ? 0xA00u
                           : (bytes_per_block_log2 == 1u ? 0xC00u : (0x400u << bytes_per_block_log2));
  return base + tile_span;
}

uint32_t GetTiledAddressUpperBound3D(uint32_t right, uint32_t bottom, uint32_t back,
                                     uint32_t pitch_blocks, uint32_t height_blocks,
                                     uint32_t bytes_per_block_log2) {
  if (!right || !bottom || !back) return 0u;
  uint32_t base = static_cast<uint32_t>(GetTiledOffset3D(
      static_cast<int32_t>((right - 1u) & ~(xenos::kTextureTileWidthHeight - 1u)),
      static_cast<int32_t>((bottom - 1u) & ~(xenos::kTextureTileWidthHeight - 1u)),
      static_cast<int32_t>((back - 1u) & ~(xenos::kTextureTileDepth - 1u)), pitch_blocks,
      height_blocks, bytes_per_block_log2));
  uint32_t aligned_pitch = AlignUp(pitch_blocks, xenos::kTextureTileWidthHeight);
  uint32_t tile_span;
  if (bytes_per_block_log2 == 0u) {
    tile_span = ((aligned_pitch << 6) & ~0xFFFu) + ((aligned_pitch & 0x20u) << 5) + 0xC00u;
  } else {
    tile_span = (((aligned_pitch << 6) & ~0x7FFu) + 0x800u) << bytes_per_block_log2;
  }
  return base + tile_span;
}

// Exact Xenia / ReXGlue BSD-3-Clause GetPackedMipOffset: block offset of `mip` in packed tail.
bool GetPackedMipOffset(uint32_t width, uint32_t height, uint32_t depth, TextureFormat format,
                        uint32_t mip, uint32_t& x_blocks, uint32_t& y_blocks, uint32_t& z_blocks) {
  uint32_t log2_width = xenos::Log2Ceil(width);
  uint32_t log2_height = xenos::Log2Ceil(height);
  uint32_t log2_size = std::min(log2_width, log2_height);
  if (log2_size > 4u + mip) {
    x_blocks = 0;
    y_blocks = 0;
    z_blocks = 0;
    return false;
  }
  uint32_t packed_mip = log2_size > 4u ? (log2_size - 4u) : 0u;
  uint32_t mip_offset = mip - packed_mip;

  uint32_t x_texels = 0;
  uint32_t y_texels = 0;
  uint32_t z_texels = 0;
  if (mip_offset <= 2u) {
    uint32_t offset = 16u >> mip_offset;
    if (log2_width > log2_height) {
      y_texels = offset;
    } else {
      x_texels = offset;
    }
  } else {
    uint32_t offset;
    if (log2_width > log2_height) {
      offset = (1u << (log2_width - packed_mip)) >> (mip_offset - 2u);
      x_texels = offset;
    } else {
      offset = (1u << (log2_height - packed_mip)) >> (mip_offset - 2u);
      y_texels = offset;
    }
    if (offset < 4u) {
      uint32_t log2_depth = xenos::Log2Ceil(depth);
      if (log2_depth > mip_offset + 1u) {
        z_texels = (log2_depth - mip_offset) << 2;
      } else {
        z_texels = 4u;
      }
    }
  }

  const GuestFormatInfo* info = GetGuestFormatInfo(format);
  uint32_t bw = info ? info->block_width : 1u;
  uint32_t bh = info ? info->block_height : 1u;
  x_blocks = x_texels / bw;
  y_blocks = y_texels / bh;
  z_blocks = z_texels;
  return true;
}

GuestTextureLayout GetGuestTextureLayout(DataDimension dimension, uint32_t base_pitch_texels_div_32,
                                         uint32_t width_texels, uint32_t height_texels,
                                         uint32_t depth_or_array_size, bool is_tiled,
                                         TextureFormat format, bool has_packed_levels,
                                         bool has_base, uint32_t max_level) {
  GuestTextureLayout layout{};
  layout.packed_level = UINT32_MAX;
  if (dimension == DataDimension::k1D) {
    height_texels = 1u;
    depth_or_array_size = 1u;
  }
  const bool is_3d = dimension == DataDimension::k3D;
  const uint32_t depth = is_3d ? depth_or_array_size : 1u;
  layout.array_size = (dimension == DataDimension::kCube)
                          ? 6u
                          : (dimension == DataDimension::k2DOrStacked ? depth_or_array_size : 1u);
  if (!width_texels || !height_texels || !depth || !layout.array_size) return layout;

  const GuestFormatInfo* info = GetGuestFormatInfo(format);
  if (!info || info->bytes_per_block() == 0) return layout;

  const uint32_t bw = info->block_width;
  const uint32_t bh = info->block_height;
  const uint32_t bpb = info->bytes_per_block();
  const uint32_t bpb_log2 = xenos::Log2Floor(bpb);

  uint32_t max_dim = std::max(std::max(width_texels, height_texels), depth);
  layout.max_level = std::min(max_level, xenos::Log2Floor(max_dim));
  if (has_packed_levels) {
    layout.packed_level = GetPackedMipLevel(width_texels, height_texels);
    if (layout.packed_level > layout.max_level) layout.packed_level = UINT32_MAX;
  }

  const uint32_t pow2_w = xenos::NextPow2(width_texels);
  const uint32_t pow2_h = xenos::NextPow2(height_texels);
  const uint32_t z_aligned_base = is_3d ? AlignUp(depth, xenos::kTextureTileDepth) : 1u;

  auto fill_level = [&](uint32_t level, bool is_base_slot, GuestTextureLayout::Level& lv) {
    uint32_t stride_w_texels =
        is_base_slot ? (base_pitch_texels_div_32 << 5) : std::max(pow2_w >> level, 1u);
    uint32_t stride_h_texels = is_base_slot ? height_texels : std::max(pow2_h >> level, 1u);

    uint32_t pitch_blocks = AlignUp(AlignUp(stride_w_texels, bw) / bw, xenos::kTextureTileWidthHeight);
    lv.row_pitch_bytes = pitch_blocks * bpb;
    if (!is_tiled && !is_base_slot) {
      lv.row_pitch_bytes = AlignUp(lv.row_pitch_bytes, xenos::kTextureLinearRowAlignmentBytes);
    }

    lv.z_slice_stride_block_rows =
        (dimension == DataDimension::k1D)
            ? 1u
            : AlignUp(AlignUp(stride_h_texels, bh) / bh, xenos::kTextureTileWidthHeight);
    lv.array_slice_stride_bytes =
        AlignUp(lv.row_pitch_bytes * lv.z_slice_stride_block_rows * z_aligned_base,
                xenos::kTextureSubresourceAlignmentBytes);

    uint32_t x_blocks = 0, y_blocks = 0, z_extent = 0;
    if (level == layout.packed_level) {
      uint32_t last_m = is_base_slot ? 0u : layout.max_level;
      for (uint32_t m = level; m <= last_m; ++m) {
        uint32_t ox = 0, oy = 0, oz = 0;
        if (!GetPackedMipOffset(width_texels, height_texels, depth, format, m, ox, oy, oz)) {
          continue;
        }
        uint32_t mw = std::max(width_texels >> m, 1u);
        uint32_t mh = std::max(height_texels >> m, 1u);
        uint32_t md = is_3d ? std::max(depth >> m, 1u) : 1u;
        x_blocks = std::max(x_blocks, ox + (mw + bw - 1u) / bw);
        y_blocks = std::max(y_blocks, oy + (mh + bh - 1u) / bh);
        z_extent = std::max(z_extent, (is_3d ? oz : 0u) + md);
      }
    } else {
      uint32_t mw = std::max(width_texels >> level, 1u);
      uint32_t mh = std::max(height_texels >> level, 1u);
      uint32_t md = is_3d ? std::max(depth >> level, 1u) : 1u;
      x_blocks = (mw + bw - 1u) / bw;
      y_blocks = (mh + bh - 1u) / bh;
      z_extent = md;
    }

    lv.x_extent_blocks = x_blocks;
    lv.y_extent_blocks = y_blocks;
    lv.z_extent = z_extent;

    if (is_tiled) {
      if (is_3d) {
        lv.array_slice_data_extent_bytes = GetTiledAddressUpperBound3D(
            x_blocks, y_blocks, z_extent, pitch_blocks, lv.z_slice_stride_block_rows, bpb_log2);
      } else {
        lv.array_slice_data_extent_bytes =
            GetTiledAddressUpperBound2D(x_blocks, y_blocks, pitch_blocks, bpb_log2);
      }
    } else {
      lv.array_slice_data_extent_bytes =
          (x_blocks > 0 && y_blocks > 0 && z_extent > 0)
              ? (((z_extent - 1u) * lv.z_slice_stride_block_rows + (y_blocks - 1u)) *
                     lv.row_pitch_bytes +
                 x_blocks * bpb)
              : 0u;
    }
    lv.level_data_extent_bytes =
        layout.array_size > 0
            ? (layout.array_size - 1u) * lv.array_slice_stride_bytes +
                  lv.array_slice_data_extent_bytes
            : 0u;
  };

  const uint32_t loop_end =
      (layout.packed_level == 0u) ? (layout.max_level > 0u ? 1u : 0u)
                                  : std::min(layout.max_level, layout.packed_level);
  const uint32_t loop_start = has_base ? 0u : 1u;
  uint32_t mip_offset = 0;

  for (uint32_t i = loop_start; i <= loop_end; ++i) {
    const bool is_base_slot = (i == 0u);
    const uint32_t level = (layout.packed_level == 0u) ? 0u : i;
    GuestTextureLayout::Level& lv = is_base_slot ? layout.base : layout.mips[level];
    fill_level(level, is_base_slot, lv);
    if (!is_base_slot) {
      layout.mip_offsets_bytes[level] = mip_offset;
      layout.mips_total_extent_bytes =
          std::max(layout.mips_total_extent_bytes, mip_offset + lv.level_data_extent_bytes);
      mip_offset += lv.array_slice_stride_bytes * layout.array_size;
    }
  }

  return layout;
}

GuestTextureLayout GetGuestLayout(const TextureKey& key) {
  return GetGuestTextureLayout(key.dimension, key.pitch, key.width, key.height,
                               key.depth_or_array_size, key.tiled, key.format, key.packed_mips,
                               key.base_page != 0, key.mip_max_level);
}

void GetGuestExtents(const TextureKey& key, const GuestTextureLayout& layout, uint32_t* base_bytes,
                     uint32_t* mips_bytes) {
  *base_bytes = key.base_page ? layout.base.level_data_extent_bytes : 0u;
  *mips_bytes = key.mip_page ? layout.mips_total_extent_bytes : 0u;
}

void GetGuestExtents(const TextureKey& key, uint32_t* base_bytes, uint32_t* mips_bytes) {
  GetGuestExtents(key, GetGuestLayout(key), base_bytes, mips_bytes);
}

uint64_t GetHostFootprints(const TextureKey& key, uint32_t row_alignment, uint32_t offset_alignment,
                           std::vector<HostSubresource>* subresources) {
  subresources->clear();
  const MetalHostFormat* host = GetMetalHostFormat(key.format);
  const GuestFormatInfo* info = GetGuestFormatInfo(key.format);
  if (!host || !info) return 0;

  row_alignment = std::max(row_alignment, 1u);
  offset_alignment = std::max(offset_alignment, 1u);
  subresources->reserve(size_t(key.array_size()) * key.mip_levels());

  const uint32_t bw = host->block_compressed ? info->block_width : 1u;
  const uint32_t bh = host->block_compressed ? info->block_height : 1u;
  const uint32_t host_bpb = host->host_bytes_per_block;

  uint64_t offset = 0;
  for (uint32_t slice = 0; slice < key.array_size(); ++slice) {
    for (uint32_t level = 0; level <= key.mip_max_level; ++level) {
      HostSubresource s;
      s.level = level;
      s.slice = slice;
      s.width = std::max(key.width >> level, 1u);
      s.height = std::max(key.height >> level, 1u);
      s.depth = std::max(key.depth() >> level, 1u);
      s.block_columns = (s.width + bw - 1u) / bw;
      s.block_rows = (s.height + bh - 1u) / bh;
      s.row_bytes = s.block_columns * host_bpb;
      s.row_pitch = AlignUp(s.row_bytes, row_alignment);
      offset = AlignUp64(offset, offset_alignment);
      s.offset = offset;
      offset += s.size();
      subresources->push_back(s);
    }
  }
  return offset;
}

void SwapCopy(uint8_t* dst, const uint8_t* src, size_t size, Endian endian) {
  if (endian == Endian::kNone) {
    std::memcpy(dst, src, size);
    return;
  }
  size_t words = size / 4u;
  for (size_t i = 0; i < words; ++i) {
    uint32_t v;
    std::memcpy(&v, src + i * 4u, 4);
    v = xenos::GPUSwap32(v, endian);
    std::memcpy(dst + i * 4u, &v, 4);
  }
  size_t rem = size - words * 4u;
  if (rem) std::memset(dst + words * 4u, 0, rem);
}

namespace {

template <Endian E>
inline void SwapCopyBytesFast(uint8_t* __restrict dst, const uint8_t* __restrict src, size_t n) {
  if constexpr (E == Endian::kNone) {
    std::memcpy(dst, src, n);
  } else if constexpr (E == Endian::k8in16) {
    if (n == 16u) {
      uint64_t a, b;
      std::memcpy(&a, src, 8);
      std::memcpy(&b, src + 8, 8);
      a = ((a & 0x00FF00FF00FF00FFull) << 8) | ((a >> 8) & 0x00FF00FF00FF00FFull);
      b = ((b & 0x00FF00FF00FF00FFull) << 8) | ((b >> 8) & 0x00FF00FF00FF00FFull);
      std::memcpy(dst, &a, 8);
      std::memcpy(dst + 8, &b, 8);
    } else if (n == 8u) {
      uint64_t a;
      std::memcpy(&a, src, 8);
      a = ((a & 0x00FF00FF00FF00FFull) << 8) | ((a >> 8) & 0x00FF00FF00FF00FFull);
      std::memcpy(dst, &a, 8);
    } else if (n == 4u) {
      uint32_t a;
      std::memcpy(&a, src, 4);
      a = ((a & 0x00FF00FFu) << 8) | ((a >> 8) & 0x00FF00FFu);
      std::memcpy(dst, &a, 4);
    } else {
      SwapCopy(dst, src, n, E);
    }
  } else if constexpr (E == Endian::k8in32) {
    if (n == 16u) {
      uint32_t v[4];
      std::memcpy(v, src, 16);
      v[0] = __builtin_bswap32(v[0]);
      v[1] = __builtin_bswap32(v[1]);
      v[2] = __builtin_bswap32(v[2]);
      v[3] = __builtin_bswap32(v[3]);
      std::memcpy(dst, v, 16);
    } else if (n == 8u) {
      uint32_t v[2];
      std::memcpy(v, src, 8);
      v[0] = __builtin_bswap32(v[0]);
      v[1] = __builtin_bswap32(v[1]);
      std::memcpy(dst, v, 8);
    } else if (n == 4u) {
      uint32_t v;
      std::memcpy(&v, src, 4);
      v = __builtin_bswap32(v);
      std::memcpy(dst, &v, 4);
    } else {
      SwapCopy(dst, src, n, E);
    }
  } else {
    // Endian::k16in32
    for (size_t off = 0; off < n; off += 4u) {
      uint32_t v;
      std::memcpy(&v, src + off, 4);
      v = (v >> 16) | (v << 16);
      std::memcpy(dst + off, &v, 4);
    }
  }
}

template <Endian E>
void Untile2DTiledFast(const uint8_t* __restrict src, uint8_t* __restrict out, uint32_t block_cols,
                       uint32_t block_rows, uint32_t out_row_pitch, uint32_t ox, uint32_t oy,
                       uint32_t aligned_pitch_tiles, uint32_t guest_bpb, uint32_t guest_bpb_log2,
                       uint32_t tiled_run) {
  const size_t full_run_bytes = size_t(tiled_run) * guest_bpb;
  for (uint32_t y = 0; y < block_rows; ++y) {
    uint8_t* const row_out = out + size_t(y) * out_row_pitch;
    const uint32_t gy = oy + y;
    const int32_t y_macro = (static_cast<int32_t>(gy >> 5) *
                             static_cast<int32_t>(aligned_pitch_tiles))
                            << (guest_bpb_log2 + 7u);
    const int32_t y_micro = static_cast<int32_t>((gy & 0xEu) << 2);
    const int32_t y_bit0 = static_cast<int32_t>((gy & 1u) << 4);
    const int32_t y_bit4 = static_cast<int32_t>((gy & 16u) << 7);
    const int32_t y_bit3 = static_cast<int32_t>((gy & 8u) >> 2);
    uint32_t x = 0;
    // Fast aligned interior loop (handles 99%+ of blocks with constant 16-byte SwapCopyBytesFast).
    if ((ox & (tiled_run - 1u)) == 0) {
      for (; x + tiled_run <= block_cols; x += tiled_run) {
        const uint32_t gx = ox + x;
        const int32_t macro = y_macro + (static_cast<int32_t>(gx >> 5) << (guest_bpb_log2 + 7u));
        const int32_t micro = (static_cast<int32_t>(gx & 7u) + y_micro) << guest_bpb_log2;
        const int32_t o2 = macro + ((micro & ~0xF) << 1) + (micro & 0xF) + y_bit0;
        const uint32_t off = static_cast<uint32_t>(
            ((o2 & ~0x1FF) << 3) + y_bit4 + ((o2 & 0x1C0) << 2) +
            (((y_bit3 + static_cast<int32_t>(gx >> 3)) & 3) << 6) + (o2 & 0x3F));
        SwapCopyBytesFast<E>(row_out + size_t(x) * guest_bpb, src + off, full_run_bytes);
      }
    }
    for (; x < block_cols;) {
      const uint32_t gx = ox + x;
      const uint32_t run =
          (gx & (tiled_run - 1u)) ? 1u : std::min(tiled_run, block_cols - x);
      const int32_t macro = y_macro + (static_cast<int32_t>(gx >> 5) << (guest_bpb_log2 + 7u));
      const int32_t micro = (static_cast<int32_t>(gx & 7u) + y_micro) << guest_bpb_log2;
      const int32_t o2 = macro + ((micro & ~0xF) << 1) + (micro & 0xF) + y_bit0;
      const uint32_t off = static_cast<uint32_t>(
          ((o2 & ~0x1FF) << 3) + y_bit4 + ((o2 & 0x1C0) << 2) +
          (((y_bit3 + static_cast<int32_t>(gx >> 3)) & 3) << 6) + (o2 & 0x3F));
      SwapCopyBytesFast<E>(row_out + size_t(x) * guest_bpb, src + off, size_t(run) * guest_bpb);
      x += run;
    }
  }
}

}  // namespace

bool UntileTexture(const TextureKey& key, const GuestTextureMemory& memory,
                   const std::vector<HostSubresource>& subresources, uint8_t* dst,
                   std::vector<uint8_t>* scratch, UntileStats* stats) {
  return UntileTexture(key, GetGuestLayout(key), memory, subresources, dst, scratch, stats);
}

bool UntileTexture(const TextureKey& key, const GuestTextureLayout& layout,
                   const GuestTextureMemory& memory,
                   const std::vector<HostSubresource>& subresources, uint8_t* dst,
                   std::vector<uint8_t>* scratch, UntileStats* stats) {
  const MetalHostFormat* host = GetMetalHostFormat(key.format);
  const GuestFormatInfo* info = GetGuestFormatInfo(key.format);
  if (!host || !info) return false;

  const uint32_t guest_bpb = info->bytes_per_block();
  const uint32_t guest_bpb_log2 = xenos::Log2Floor(guest_bpb);
  const bool is_3d = key.is_3d();
  const bool decomp = IsBlockDecompression(host->conversion);
  const bool expand_7e3 = host->conversion == C::kFloat7e3ToRGBA16F;
  const bool convert_in_place =
      host->conversion != C::kCopy && !decomp && !expand_7e3;

  size_t base_size = std::min<size_t>(memory.base ? memory.base_size : 0u,
                                      key.base_page ? layout.base.level_data_extent_bytes : 0u);
  size_t mips_size = std::min<size_t>(memory.mips ? memory.mips_size : 0u,
                                      key.mip_page ? layout.mips_total_extent_bytes : 0u);

  const bool direct_swap =
      (key.endianness == Endian::kNone) || (!decomp && guest_bpb >= 4u);

  size_t row_scratch = 0;
  if (convert_in_place || expand_7e3) {
    for (const HostSubresource& s : subresources) {
      row_scratch = std::max<size_t>(row_scratch, size_t(s.block_columns) * guest_bpb);
    }
  }

  const uint8_t* base = nullptr;
  const uint8_t* mips = nullptr;
  uint8_t* row_tmp = nullptr;
  if (direct_swap) {
    if (row_scratch) {
      scratch->resize(row_scratch);
      row_tmp = scratch->data();
    }
    base = memory.base;
    mips = memory.mips;
  } else {
    scratch->resize(base_size + mips_size + row_scratch);
    uint8_t* s_base = scratch->data();
    uint8_t* s_mips = s_base + base_size;
    row_tmp = s_mips + mips_size;
    if (base_size) SwapCopy(s_base, memory.base, base_size, key.endianness);
    if (mips_size) SwapCopy(s_mips, memory.mips, mips_size, key.endianness);
    base = s_base;
    mips = s_mips;
  }
  const Endian copy_endian = direct_swap ? key.endianness : Endian::kNone;

  UntileStats st{};
  for (const HostSubresource& s : subresources) {
    uint8_t* out = dst + s.offset;
    const bool from_base = s.level == 0;
    const uint32_t stored_level = std::min(s.level, layout.packed_level);
    const GuestTextureLayout::Level& lv = from_base ? layout.base : layout.mips[stored_level];
    const uint8_t* src = from_base ? base : mips;
    const size_t src_size = from_base ? base_size : mips_size;
    if (from_base ? key.base_page == 0 : key.mip_page == 0) {
      for (uint32_t z = 0; z < s.depth; ++z) {
        for (uint32_t y = 0; y < s.block_rows; ++y) {
          std::memset(out + (size_t(z) * s.block_rows + y) * s.row_pitch, 0, s.row_bytes);
        }
      }
      continue;
    }

    uint64_t level_offset = from_base ? 0u : layout.mip_offsets_bytes[stored_level];
    level_offset += uint64_t(lv.array_slice_stride_bytes) * s.slice;
    uint32_t ox = 0, oy = 0, oz = 0;
    if (s.level >= layout.packed_level) {
      GetPackedMipOffset(key.width, key.height, key.depth(), key.format, s.level, ox, oy, oz);
      if (!is_3d) oz = 0;
    }

    const uint32_t row_pitch = lv.row_pitch_bytes;
    const uint32_t pitch_blocks = row_pitch / guest_bpb;
    const uint32_t z_rows = lv.z_slice_stride_block_rows;

    if (decomp) {
      // Guest is 4x4 compressed blocks (8 bytes), host is uncompressed texels.
      const uint32_t gcols = (s.width + info->block_width - 1u) / info->block_width;
      const uint32_t grows = (s.height + info->block_height - 1u) / info->block_height;
      uint8_t zero_blk[16] = {};
      for (uint32_t z = 0; z < s.depth; ++z) {
        uint8_t* slice_out = out + size_t(z) * s.block_rows * s.row_pitch;
        for (uint32_t by = 0; by < grows; ++by) {
          const uint32_t valid_h = std::min(info->block_height, s.height - by * info->block_height);
          for (uint32_t bx = 0; bx < gcols; ++bx) {
            const uint32_t valid_w = std::min(info->block_width, s.width - bx * info->block_width);
            int64_t off = key.tiled
                              ? (is_3d ? GetTiledOffset3D(int32_t(ox + bx), int32_t(oy + by),
                                                          int32_t(oz + z), pitch_blocks, z_rows,
                                                          guest_bpb_log2)
                                       : GetTiledOffset2D(int32_t(ox + bx), int32_t(oy + by),
                                                          pitch_blocks, guest_bpb_log2))
                              : (int64_t(oz + z) * z_rows + (oy + by)) * row_pitch +
                                    int64_t(ox + bx) * guest_bpb;
            off += int64_t(level_offset);
            const uint8_t* blk_ptr = zero_blk;
            if (off >= 0 && uint64_t(off) + guest_bpb <= src_size) {
              blk_ptr = src + off;
            } else {
              ++st.blocks_out_of_range;
            }
            uint8_t* dst_blk = slice_out + size_t(by * info->block_height) * s.row_pitch +
                               size_t(bx * info->block_width) * host->host_bytes_per_block;
            Decompress4x4Block(host->conversion, blk_ptr, dst_blk, s.row_pitch, valid_w, valid_h);
          }
          st.blocks += gcols;
        }
      }
      continue;
    }

    // Standard block-for-block path (1:1 guest block -> host block).
    const uint32_t tiled_run =
        is_3d ? 1u : (guest_bpb == 1u ? 8u : std::max(16u / guest_bpb, 1u));
    const uint32_t aligned_pitch_tiles = (pitch_blocks + 31u) >> 5;

    // Specialized in-bounds 2D tiled fast path (handles DXT1/3/5, BC4/5, RGBA8, RGBA16F, etc.
    // with hoisted endian specialization, 64-bit swaps, and zero per-block bounds checks).
    if (key.tiled && !is_3d && !convert_in_place && !expand_7e3 && guest_bpb >= 4u &&
        s.depth == 1u && level_offset + lv.array_slice_data_extent_bytes <= src_size) {
      const uint8_t* slice_src = src + level_offset;
      switch (copy_endian) {
        case Endian::kNone:
          Untile2DTiledFast<Endian::kNone>(slice_src, out, s.block_columns, s.block_rows,
                                           s.row_pitch, ox, oy, aligned_pitch_tiles, guest_bpb,
                                           guest_bpb_log2, tiled_run);
          break;
        case Endian::k8in16:
          Untile2DTiledFast<Endian::k8in16>(slice_src, out, s.block_columns, s.block_rows,
                                            s.row_pitch, ox, oy, aligned_pitch_tiles, guest_bpb,
                                            guest_bpb_log2, tiled_run);
          break;
        case Endian::k8in32:
          Untile2DTiledFast<Endian::k8in32>(slice_src, out, s.block_columns, s.block_rows,
                                            s.row_pitch, ox, oy, aligned_pitch_tiles, guest_bpb,
                                            guest_bpb_log2, tiled_run);
          break;
        case Endian::k16in32:
          Untile2DTiledFast<Endian::k16in32>(slice_src, out, s.block_columns, s.block_rows,
                                             s.row_pitch, ox, oy, aligned_pitch_tiles, guest_bpb,
                                             guest_bpb_log2, tiled_run);
          break;
      }
      st.blocks += uint64_t(s.block_columns) * s.block_rows;
      continue;
    }

    for (uint32_t z = 0; z < s.depth; ++z) {
      for (uint32_t y = 0; y < s.block_rows; ++y) {
        uint8_t* const row_out = out + (size_t(z) * s.block_rows + y) * s.row_pitch;
        uint8_t* const row = (convert_in_place || expand_7e3) ? row_tmp : row_out;
        const uint32_t gy = oy + y;
        const uint32_t gz = oz + z;
        // Hoist y-dependent 2D tiled terms outside the x loop.
        const int32_t y_macro = (static_cast<int32_t>(gy >> 5) *
                                 static_cast<int32_t>(aligned_pitch_tiles))
                                << (guest_bpb_log2 + 7u);
        const int32_t y_micro = static_cast<int32_t>((gy & 0xEu) << 2);
        const int32_t y_bit0 = static_cast<int32_t>((gy & 1u) << 4);
        const int32_t y_bit4 = static_cast<int32_t>((gy & 16u) << 7);
        const int32_t y_bit3 = static_cast<int32_t>((gy & 8u) >> 2);
        for (uint32_t x = 0; x < s.block_columns;) {
          const uint32_t gx = ox + x;
          uint32_t run;
          int64_t off;
          if (key.tiled) {
            run = (gx % tiled_run) ? 1u : std::min(tiled_run, s.block_columns - x);
            if (is_3d) {
              off = GetTiledOffset3D(int32_t(gx), int32_t(gy), int32_t(gz), pitch_blocks,
                                     z_rows, guest_bpb_log2);
            } else {
              const int32_t macro =
                  y_macro + (static_cast<int32_t>(gx >> 5) << (guest_bpb_log2 + 7u));
              const int32_t micro = (static_cast<int32_t>(gx & 7u) + y_micro) << guest_bpb_log2;
              const int32_t o2 = macro + ((micro & ~0xF) << 1) + (micro & 0xF) + y_bit0;
              off = ((o2 & ~0x1FF) << 3) + y_bit4 + ((o2 & 0x1C0) << 2) +
                    (((y_bit3 + static_cast<int32_t>(gx >> 3)) & 3) << 6) + (o2 & 0x3F);
            }
          } else {
            run = s.block_columns - x;
            off = (int64_t(gz) * z_rows + gy) * row_pitch + int64_t(gx) * guest_bpb;
          }
          off += int64_t(level_offset);
          const size_t bytes = size_t(run) * guest_bpb;
          if (off >= 0 && uint64_t(off) + bytes <= src_size) {
            SwapCopy(row + size_t(x) * guest_bpb, src + off, bytes, copy_endian);
          } else {
            for (uint32_t i = 0; i < run; ++i) {
              int64_t o = off + int64_t(i) * guest_bpb;
              uint8_t* d = row + size_t(x + i) * guest_bpb;
              if (o >= 0 && uint64_t(o) + guest_bpb <= src_size) {
                SwapCopy(d, src + o, guest_bpb, copy_endian);
              } else {
                std::memset(d, 0, guest_bpb);
                ++st.blocks_out_of_range;
              }
            }
          }
          x += run;
        }
        if (convert_in_place) {
          ConvertRowInPlace(host->conversion, row, s.row_bytes);
          std::memcpy(row_out, row, s.row_bytes);
        } else if (expand_7e3) {
          Convert7e3RowToRGBA16F(row, row_out, s.block_columns);
        }
        st.blocks += s.block_columns;
      }
    }
  }
  if (stats) *stats = st;
  return true;
}

bool TileTexture(const TextureKey& key, const GuestTextureLayout& layout,
                 const std::vector<HostSubresource>& subresources, const uint8_t* src,
                 uint8_t* guest_base, size_t guest_base_size, uint8_t* guest_mips,
                 size_t guest_mips_size) {
  const MetalHostFormat* host = GetMetalHostFormat(key.format);
  const GuestFormatInfo* info = GetGuestFormatInfo(key.format);
  if (!host || !info || host->conversion != C::kCopy) return false;

  const uint32_t bpb = info->bytes_per_block();
  const uint32_t bpb_log2 = xenos::Log2Floor(bpb);
  const bool is_3d = key.is_3d();

  std::vector<uint8_t> base_tmp(guest_base_size, 0);
  std::vector<uint8_t> mips_tmp(guest_mips_size, 0);

  for (const HostSubresource& s : subresources) {
    const uint8_t* in = src + s.offset;
    const bool to_base = s.level == 0;
    const uint32_t stored_level = std::min(s.level, layout.packed_level);
    const GuestTextureLayout::Level& lv = to_base ? layout.base : layout.mips[stored_level];
    uint8_t* dst_buf = to_base ? base_tmp.data() : mips_tmp.data();
    const size_t dst_size = to_base ? base_tmp.size() : mips_tmp.size();
    if (to_base ? key.base_page == 0 : key.mip_page == 0) continue;

    uint64_t level_offset = to_base ? 0u : layout.mip_offsets_bytes[stored_level];
    level_offset += uint64_t(lv.array_slice_stride_bytes) * s.slice;
    uint32_t ox = 0, oy = 0, oz = 0;
    if (s.level >= layout.packed_level) {
      GetPackedMipOffset(key.width, key.height, key.depth(), key.format, s.level, ox, oy, oz);
      if (!is_3d) oz = 0;
    }

    const uint32_t row_pitch = lv.row_pitch_bytes;
    const uint32_t pitch_blocks = row_pitch / bpb;
    const uint32_t z_rows = lv.z_slice_stride_block_rows;

    for (uint32_t z = 0; z < s.depth; ++z) {
      for (uint32_t y = 0; y < s.block_rows; ++y) {
        const uint8_t* row_in = in + (size_t(z) * s.block_rows + y) * s.row_pitch;
        const uint32_t gy = oy + y;
        const uint32_t gz = oz + z;
        for (uint32_t x = 0; x < s.block_columns; ++x) {
          const uint32_t gx = ox + x;
          int64_t off = key.tiled
                            ? (is_3d ? GetTiledOffset3D(int32_t(gx), int32_t(gy), int32_t(gz),
                                                        pitch_blocks, z_rows, bpb_log2)
                                     : GetTiledOffset2D(int32_t(gx), int32_t(gy), pitch_blocks,
                                                        bpb_log2))
                            : (int64_t(gz) * z_rows + gy) * row_pitch + int64_t(gx) * bpb;
          off += int64_t(level_offset);
          if (off < 0 || uint64_t(off) + bpb > dst_size) return false;
          std::memcpy(dst_buf + off, row_in + size_t(x) * bpb, bpb);
        }
      }
    }
  }

  // Endian swap back to guest memory (all Xenos swaps are self-inverse involutions!).
  if (guest_base && guest_base_size) {
    SwapCopy(guest_base, base_tmp.data(), guest_base_size, key.endianness);
  }
  if (guest_mips && guest_mips_size) {
    SwapCopy(guest_mips, mips_tmp.data(), guest_mips_size, key.endianness);
  }
  return true;
}

}  // namespace pgr4::metal
