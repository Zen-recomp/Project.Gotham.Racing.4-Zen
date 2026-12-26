// Portable guest texture fetch decoding, tiled addressing (2D & 3D), mip layout,
// Metal host format mapping, and CPU untiling/tiling.
//
// Tiling math, packed mip tail placement, and guest texture layout follow Xenia / ReXGlue
// (BSD-3-Clause, Copyright Ben Vanik & Xenia contributors; Tom Clay).
// Host format selection, fetch-to-key derivation, and per-block conversions follow
// pgr4-native (MIT License, Copyright 2026 the pgr4-native authors).
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "xenos_defs.h"

namespace pgr4::metal {

// Portable mirror of the MTLPixelFormat values used by this backend (no Apple headers required).
enum class MetalPixelFormat : uint16_t {
  kInvalid = 0,
  kR8Unorm,
  kR8Snorm,
  kR8Uint,
  kRG8Unorm,
  kRG8Snorm,
  kRG8Uint,
  kB5G6R5Unorm,
  kA1BGR5Unorm,
  kABGR4Unorm,
  kRGBA8Unorm,
  kRGBA8Snorm,
  kRGBA8Unorm_sRGB,
  kRGBA8Uint,
  kBGRA8Unorm,
  kRGB10A2Unorm,
  kRGB10A2Uint,
  kR16Unorm,
  kR16Snorm,
  kR16Float,
  kR16Uint,
  kRG16Unorm,
  kRG16Snorm,
  kRG16Float,
  kRG16Uint,
  kRGBA16Unorm,
  kRGBA16Snorm,
  kRGBA16Float,
  kRGBA16Uint,
  kR32Float,
  kR32Uint,
  kRG32Float,
  kRG32Uint,
  kRGBA32Float,
  kRGBA32Uint,
  kBC1_RGBA,
  kBC2_RGBA,
  kBC3_RGBA,
  kBC4_RUnorm,
  kBC4_RSnorm,
  kBC5_RGUnorm,
  kBC5_RGSnorm,
  kDepth32Float_Stencil8,
  kDepth32Float,
};

enum class SwizzleChannel : uint8_t {
  kRed = 0,
  kGreen = 1,
  kBlue = 2,
  kAlpha = 3,
  kZero = 4,
  kOne = 5,
};

struct Swizzle4 {
  SwizzleChannel r = SwizzleChannel::kRed;
  SwizzleChannel g = SwizzleChannel::kGreen;
  SwizzleChannel b = SwizzleChannel::kBlue;
  SwizzleChannel a = SwizzleChannel::kAlpha;
  bool operator==(const Swizzle4&) const = default;
};

// Swaps R<->B source references in a composed swizzle (used when a resolved texture was stored
// un-swapped via blit/tile/direct-render instead of running a compute RB-swap shader).
inline Swizzle4 SwapSwizzleRB(Swizzle4 sw) {
  auto flip = [](SwizzleChannel c) {
    if (c == SwizzleChannel::kRed) return SwizzleChannel::kBlue;
    if (c == SwizzleChannel::kBlue) return SwizzleChannel::kRed;
    return c;
  };
  return {flip(sw.r), flip(sw.g), flip(sw.b), flip(sw.a)};
}

// Format metadata for all 64 Xenos TextureFormat values.
struct GuestFormatInfo {
  xenos::TextureFormat format;
  const char* name;
  uint32_t block_width;
  uint32_t block_height;
  uint32_t bits_per_pixel;
  bool compressed;

  constexpr uint32_t bytes_per_block() const {
    return (block_width * block_height * bits_per_pixel) / 8u;
  }
};

const GuestFormatInfo* GetGuestFormatInfo(xenos::TextureFormat format);

enum class TextureConversion : uint8_t {
  kCopy,
  kR5G6B5ToB5G6R5,                 // k_5_6_5: swap R and B 5-bit fields
  kR5G5B6ToB5G6R5WithRBGASwizzle,  // k_6_5_5: remap to B5G6R5 + RBGG host swizzle
  kDepthUnorm24ToFloat32,          // k_24_8: R32Float = UNorm24To32(v >> 8)
  kDepthFloat24ToFloat32,          // k_24_8_FLOAT: R32Float = Float20e4To32(v >> 8)
  kCTX1ToRG8,                      // k_CTX1: 8-byte 4x4 block -> 4x4 RG8Unorm (decompressed)
  kDXT3AToR8,                      // k_DXT3A: 8-byte 4x4 alpha block -> 4x4 R8Unorm
  kDXT3AAs1111ToRGBA8,             // k_DXT3A_AS_1_1_1_1: 8-byte 4x4 block -> 4x4 RGBA8Unorm
  kFloat7e3ToRGBA16F,              // k_2_10_10_10_FLOAT_EDRAM -> RGBA16Float
};

struct MetalHostFormat {
  MetalPixelFormat unorm;  // primary / unsigned / float Metal pixel format
  MetalPixelFormat snorm;  // signed view format (kInvalid if none)
  MetalPixelFormat srgb;   // gamma view format (kInvalid if none; shader handles gamma otherwise)
  TextureConversion conversion;
  bool block_compressed;      // stays BC1-BC5 compressed on the Metal GPU
  uint32_t host_bytes_per_block;  // bytes per host block (for decompressed formats: per texel)
  uint32_t host_swizzle;      // xenos::MakeSwizzle(...) describing host channel layout
};

// Returns nullptr for unsupported Xenos formats (which must fail loudly).
const MetalHostFormat* GetMetalHostFormat(xenos::TextureFormat base_format);

// True if Metal forbids reinterpreting `unorm` as `snorm` via a texture view (BC4/BC5).
inline bool MetalFormatNeedsSeparateSignedTexture(MetalPixelFormat unorm) {
  return unorm == MetalPixelFormat::kBC4_RUnorm || unorm == MetalPixelFormat::kBC5_RGUnorm;
}

// Storage-relevant cache key extracted from a 6-dword texture fetch constant.
struct TextureKey {
  uint32_t base_page = 0;  // physical base address >> 12 (0 = no base)
  uint32_t mip_page = 0;   // physical mip address >> 12 (0 = no mips)
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t depth_or_array_size = 0;  // 3D depth, or array slices (6 for cube)
  uint32_t pitch = 0;                // base row pitch in texels / 32
  uint32_t mip_max_level = 0;
  xenos::TextureFormat format = xenos::TextureFormat::k_8_8_8_8;
  xenos::Endian endianness = xenos::Endian::kNone;
  xenos::DataDimension dimension = xenos::DataDimension::k2DOrStacked;
  bool tiled = false;
  bool packed_mips = false;

  bool operator==(const TextureKey&) const = default;
  uint64_t Hash() const;
  uint32_t mip_levels() const { return mip_max_level + 1u; }
  bool is_3d() const { return dimension == xenos::DataDimension::k3D; }
  uint32_t array_size() const { return is_3d() ? 1u : depth_or_array_size; }
  uint32_t depth() const { return is_3d() ? depth_or_array_size : 1u; }
};

struct TextureKeyHasher {
  size_t operator()(const TextureKey& k) const { return static_cast<size_t>(k.Hash()); }
};

// Decodes a 6-dword Xenos texture fetch constant into a TextureKey.
// Returns false for invalid fetch constants (non-texture type, zero base & mip, illegal 1D tiling).
bool TextureKeyFromFetch(const uint32_t fetch_dwords[6], TextureKey* out);

// Extracts dimensions and mip/page info from a fetch constant (matches ReXGlue).
void GetSubresourcesFromFetchConstant(const xenos::TextureFetch& fetch,
                                      uint32_t* width_minus_1_out, uint32_t* height_minus_1_out,
                                      uint32_t* depth_or_array_size_minus_1_out,
                                      uint32_t* base_page_out, uint32_t* mip_page_out,
                                      uint32_t* mip_min_level_out, uint32_t* mip_max_level_out);

// Swizzled per-component TextureSign (4 x 2-bit values) matching ReXGlue's SwizzleSigns.
uint8_t SwizzleSigns(const xenos::TextureFetch& fetch);

// Dimension-normalized clamp modes matching ReXGlue's GetClampModesForDimension.
void GetClampModesForDimension(const xenos::TextureFetch& fetch, xenos::ClampMode& clamp_x_out,
                               xenos::ClampMode& clamp_y_out, xenos::ClampMode& clamp_z_out);

// Composes guest fetch swizzle onto host format swizzle for Metal MTLTextureSwizzleChannels.
Swizzle4 ComposeSwizzle(uint32_t guest_swizzle, uint32_t host_swizzle);

// Guest texture memory layout (matches ReXGlue / Xenia GuestTextureLayout).
struct GuestTextureLayout {
  struct Level {
    uint32_t row_pitch_bytes = 0;
    uint32_t z_slice_stride_block_rows = 0;
    uint32_t array_slice_stride_bytes = 0;
    uint32_t x_extent_blocks = 0;
    uint32_t y_extent_blocks = 0;
    uint32_t z_extent = 0;
    uint32_t array_slice_data_extent_bytes = 0;
    uint32_t level_data_extent_bytes = 0;
  };

  Level base{};
  Level mips[xenos::kTextureMaxMips]{};
  uint32_t mip_offsets_bytes[xenos::kTextureMaxMips]{};
  uint32_t mips_total_extent_bytes = 0;
  uint32_t max_level = 0;
  uint32_t packed_level = UINT32_MAX;
  uint32_t array_size = 1;
};

// First mip level placed in the packed mip tail.
inline uint32_t GetPackedMipLevel(uint32_t width, uint32_t height) {
  uint32_t log2_size = xenos::Log2Ceil(std::min(width, height));
  return log2_size > 4u ? log2_size - 4u : 0u;
}

// Block offset of `mip` inside the packed mip tail; returns false if not packed.
bool GetPackedMipOffset(uint32_t width, uint32_t height, uint32_t depth,
                        xenos::TextureFormat format, uint32_t mip, uint32_t& x_blocks,
                        uint32_t& y_blocks, uint32_t& z_blocks);

// Exact Xenos 2D and 3D tiled block byte offsets (Xenia / ReXGlue BSD-3-Clause).
int32_t GetTiledOffset2D(int32_t x, int32_t y, uint32_t pitch_blocks, uint32_t bytes_per_block_log2);
int32_t GetTiledOffset3D(int32_t x, int32_t y, int32_t z, uint32_t pitch_blocks,
                         uint32_t height_blocks, uint32_t bytes_per_block_log2);

uint32_t GetTiledAddressUpperBound2D(uint32_t right, uint32_t bottom, uint32_t pitch_blocks,
                                     uint32_t bytes_per_block_log2);
uint32_t GetTiledAddressUpperBound3D(uint32_t right, uint32_t bottom, uint32_t back,
                                     uint32_t pitch_blocks, uint32_t height_blocks,
                                     uint32_t bytes_per_block_log2);

GuestTextureLayout GetGuestTextureLayout(xenos::DataDimension dimension,
                                         uint32_t base_pitch_texels_div_32, uint32_t width_texels,
                                         uint32_t height_texels, uint32_t depth_or_array_size,
                                         bool is_tiled, xenos::TextureFormat format,
                                         bool has_packed_levels, bool has_base, uint32_t max_level);

GuestTextureLayout GetGuestLayout(const TextureKey& key);

void GetGuestExtents(const TextureKey& key, const GuestTextureLayout& layout,
                     uint32_t* base_bytes, uint32_t* mips_bytes);
void GetGuestExtents(const TextureKey& key, uint32_t* base_bytes, uint32_t* mips_bytes);

// One host subresource footprint (level-major within each array slice).
struct HostSubresource {
  uint32_t level = 0;
  uint32_t slice = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t depth = 0;
  uint32_t block_columns = 0;
  uint32_t block_rows = 0;
  uint32_t row_bytes = 0;
  uint32_t row_pitch = 0;
  uint64_t offset = 0;
  uint64_t slice_bytes() const { return uint64_t(row_pitch) * block_rows; }
  uint64_t size() const { return slice_bytes() * depth; }
};

// Computes host subresource footprints and total buffer byte size.
// row_alignment: 1 for tight packing, 256 for Metal/D3D12-aligned staging rows.
// offset_alignment: 1 for tight packing, 256/512 for staging buffer placement.
uint64_t GetHostFootprints(const TextureKey& key, uint32_t row_alignment, uint32_t offset_alignment,
                           std::vector<HostSubresource>* subresources);

struct GuestTextureMemory {
  const uint8_t* base = nullptr;
  size_t base_size = 0;
  const uint8_t* mips = nullptr;
  size_t mips_size = 0;
};

struct UntileStats {
  uint64_t blocks = 0;
  uint64_t blocks_out_of_range = 0;
};

// Word-level endian swap copy (32-bit word granularity matching Xenos texture fetch).
void SwapCopy(uint8_t* dst, const uint8_t* src, size_t size, xenos::Endian endian);

// Untiles and endian-swaps guest texture memory into host subresources, applying format conversion.
bool UntileTexture(const TextureKey& key, const GuestTextureLayout& layout,
                   const GuestTextureMemory& memory,
                   const std::vector<HostSubresource>& subresources, uint8_t* dst,
                   std::vector<uint8_t>* scratch, UntileStats* stats = nullptr);

bool UntileTexture(const TextureKey& key, const GuestTextureMemory& memory,
                   const std::vector<HostSubresource>& subresources, uint8_t* dst,
                   std::vector<uint8_t>* scratch, UntileStats* stats = nullptr);

// Inverse of UntileTexture for kCopy formats (tiles & endian-swaps host subresources into guest
// base/mips buffers). Used to verify untile(tile(x)) == x across all formats and dimensions.
bool TileTexture(const TextureKey& key, const GuestTextureLayout& layout,
                 const std::vector<HostSubresource>& subresources, const uint8_t* src,
                 uint8_t* guest_base, size_t guest_base_size, uint8_t* guest_mips,
                 size_t guest_mips_size);

}  // namespace pgr4::metal
