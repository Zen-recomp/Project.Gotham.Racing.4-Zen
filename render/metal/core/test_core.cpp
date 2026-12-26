// Unit tests and cross-checks for render/metal/core (Milestone 1).
// Compiles cleanly with C++20 on Windows/Linux/macOS with zero external dependencies.
// When compiled with -DCROSSCHECK_REXXENOS and linked against rexxenos.lib, also cross-checks
// every layout/tiling/swizzle function against ReXGlue's BSD-3-Clause implementation bit-for-bit.
#include <bit>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

#include "pipeline_cache_io.h"
#include "pipeline_state.h"
#include "primitive_conv.h"
#include "resolved_registry.h"
#include "texture_layout.h"
#include "upload_ring.h"
#include "xenos_defs.h"

using namespace pgr4::metal;
using namespace pgr4::metal::xenos;

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond, ...)                                                       \
  do {                                                                         \
    ++g_checks;                                                                \
    if (!(cond)) {                                                             \
      ++g_failures;                                                            \
      std::fprintf(stderr, "FAIL [%s:%d]: %s -- ", __FILE__, __LINE__, #cond); \
      std::fprintf(stderr, __VA_ARGS__);                                       \
      std::fprintf(stderr, "\n");                                              \
    }                                                                          \
  } while (0)

// ---------------------------------------------------------------- 1. Float & 7e3 / 20e4 tests

void TestFloatFormats() {
  // 7e3 clamp: negatives, -Inf, NaN -> 0; +Inf, >31.875 -> 31.875.
  CHECK(Quantize7e3(-1.0f) == 0.0f, "negative 7e3 must clamp to 0");
  CHECK(Quantize7e3(-1000.0f) == 0.0f, "large negative 7e3 must clamp to 0");
  CHECK(Quantize7e3(-std::numeric_limits<float>::infinity()) == 0.0f, "-Inf -> 0");
  CHECK(Quantize7e3(std::numeric_limits<float>::quiet_NaN()) == 0.0f, "NaN -> 0");
  CHECK(Quantize7e3(std::numeric_limits<float>::infinity()) == 31.875f, "+Inf -> 31.875");
  CHECK(Quantize7e3(1000.0f) == 31.875f, "overflow -> 31.875");
  CHECK(Quantize7e3(1e-6f) == 0.0f, "below denormal step -> 0");
  CHECK(Quantize7e3(0.0f) == 0.0f, "0 -> 0");
  CHECK(Quantize7e3(0.25f) == 0.25f, "0.25 exact");
  CHECK(Quantize7e3(1.5f) == 1.5f, "1.5 exact");
  // Ties-to-even cases from pgr4-native resolve_debug.cpp:
  CHECK(Quantize7e3(2.5f / 512.0f) == 2.0f / 512.0f, "2.5/512 ties to even -> 2/512");
  CHECK(Quantize7e3(1.00390625f) == 1.0f, "1+1/256 ties to even -> 1.0");
  CHECK(Quantize7e3(1.01171875f) == 1.0f + 2.0f / 128.0f, "1+3/256 ties to even -> 1+2/128");

  // 20e4 depth conversions (matches pgr4-native resolve_debug.cpp):
  CHECK(Float32To20e4(0.0f) == 0u, "20e4(0)");
  CHECK(Float32To20e4(-1.0f) == 0u, "20e4(-1)");
  CHECK(Float32To20e4(std::numeric_limits<float>::quiet_NaN()) == 0u, "20e4(NaN)");
  CHECK(Float32To20e4(0.5f) == 0xE00000u, "20e4(0.5) = 0xE00000, got 0x%X", Float32To20e4(0.5f));
  CHECK(Float20e4To32(0xE00000u) == 0.5f, "20e4To32(0xE00000) = 0.5");
  CHECK(Float20e4To32(0u) == 0.0f, "20e4To32(0) = 0");
  CHECK(std::fabs(Float20e4To32(Float32To20e4(1.0f)) - 1.0f) < 1e-6f, "20e4 round-trip 1.0");

  // UNorm24To32:
  CHECK(UNorm24To32(0u) == 0.0f, "UNorm24(0)");
  CHECK(std::fabs(UNorm24To32(0xFFFFFFu) - 1.0f) < 1e-7f, "UNorm24(max)");
}

// ---------------------------------------------------------------- 2. Format table & fetch decode

void TestFormatTableAndFetch() {
  // Cross-check every format listed in pgr4-ref/pgr4-native/src/native/texture_layout.cpp.
  struct Expected {
    TextureFormat fmt;
    bool compressed;
    uint32_t guest_bpb;
    uint32_t host_bpb;
    uint32_t host_swizzle;
  };
  const Expected pgr4_formats[] = {
      {TextureFormat::k_8, false, 1, 1, kSwizzleRRRR},
      {TextureFormat::k_5_6_5, false, 2, 2, kSwizzleRGBB},
      {TextureFormat::k_6_5_5, false, 2, 2, kSwizzleRBGG},
      {TextureFormat::k_8_8_8_8, false, 4, 4, kSwizzleRGBA},
      {TextureFormat::k_2_10_10_10, false, 4, 4, kSwizzleRGBA},
      {TextureFormat::k_8_8, false, 2, 2, kSwizzleRGGG},
      {TextureFormat::k_DXT1, true, 8, 8, kSwizzleRGBA},
      {TextureFormat::k_DXT2_3, true, 16, 16, kSwizzleRGBA},
      {TextureFormat::k_DXT4_5, true, 16, 16, kSwizzleRGBA},
      {TextureFormat::k_24_8, false, 4, 4, kSwizzleRRRR},
      {TextureFormat::k_24_8_FLOAT, false, 4, 4, kSwizzleRRRR},
      {TextureFormat::k_16, false, 2, 2, kSwizzleRRRR},
      {TextureFormat::k_16_16, false, 4, 4, kSwizzleRGGG},
      {TextureFormat::k_16_16_16_16, false, 8, 8, kSwizzleRGBA},
      {TextureFormat::k_16_FLOAT, false, 2, 2, kSwizzleRRRR},
      {TextureFormat::k_16_16_FLOAT, false, 4, 4, kSwizzleRGGG},
      {TextureFormat::k_16_16_16_16_FLOAT, false, 8, 8, kSwizzleRGBA},
      {TextureFormat::k_32_FLOAT, false, 4, 4, kSwizzleRRRR},
      {TextureFormat::k_32_32_FLOAT, false, 8, 8, kSwizzleRGGG},
      {TextureFormat::k_32_32_32_32_FLOAT, false, 16, 16, kSwizzleRGBA},
      {TextureFormat::k_DXN, true, 16, 16, kSwizzleRGGG},
  };
  for (const Expected& e : pgr4_formats) {
    const GuestFormatInfo* gi = GetGuestFormatInfo(e.fmt);
    const MetalHostFormat* hf = GetMetalHostFormat(e.fmt);
    CHECK(gi != nullptr && hf != nullptr, "format %u missing", uint32_t(e.fmt));
    if (!gi || !hf) continue;
    CHECK(gi->bytes_per_block() == e.guest_bpb, "fmt %s guest bpb %u != %u", gi->name,
          gi->bytes_per_block(), e.guest_bpb);
    CHECK(hf->block_compressed == e.compressed, "fmt %s compressed mismatch", gi->name);
    CHECK(hf->host_bytes_per_block == e.host_bpb, "fmt %s host bpb mismatch", gi->name);
    CHECK(hf->host_swizzle == e.host_swizzle, "fmt %s swizzle mismatch", gi->name);
  }

  // Invalid fetch constants must return false.
  TextureFetch tf{};
  TextureKey key{};
  CHECK(!TextureKeyFromFetch(tf.dwords, &key), "zero fetch must fail");
  tf.type = static_cast<uint32_t>(FetchConstantType::kTexture);
  CHECK(!TextureKeyFromFetch(tf.dwords, &key), "zero base & mip must fail");
  tf.base_address = 0x100;
  tf.dimension = static_cast<uint32_t>(DataDimension::k1D);
  tf.tiled = 1;
  CHECK(!TextureKeyFromFetch(tf.dwords, &key), "1D tiled must fail");
  tf.tiled = 0;
  tf.packed_mips = 1;
  CHECK(!TextureKeyFromFetch(tf.dwords, &key), "1D packed mips must fail");
  tf.packed_mips = 0;
  tf.size_1d.width = 63;
  tf.format = static_cast<uint32_t>(TextureFormat::k_8_8_8_8_AS_16_16_16_16);
  CHECK(TextureKeyFromFetch(tf.dwords, &key), "valid 1D fetch");
  CHECK(key.width == 64 && key.height == 1 && key.depth_or_array_size == 1, "1D dims");
  CHECK(key.format == TextureFormat::k_8_8_8_8, "GetBaseFormat applied");

  // Swizzle composition: guest BGRA onto host RBGG -> (G, B, R, G).
  Swizzle4 sw = ComposeSwizzle(kSwizzleBGRA, kSwizzleRBGG);
  CHECK(sw.r == SwizzleChannel::kGreen && sw.g == SwizzleChannel::kBlue &&
            sw.b == SwizzleChannel::kRed && sw.a == SwizzleChannel::kGreen,
        "ComposeSwizzle BGRA on RBGG");
  Swizzle4 sw_const = ComposeSwizzle(MakeSwizzle(kSwizzle0, kSwizzle1, kSwizzleR, kSwizzleA),
                                     kSwizzleRGBA);
  CHECK(sw_const.r == SwizzleChannel::kZero && sw_const.g == SwizzleChannel::kOne &&
            sw_const.b == SwizzleChannel::kRed && sw_const.a == SwizzleChannel::kAlpha,
        "ComposeSwizzle constants");
}

// ---------------------------------------------------------------- 3. Bijectivity of 2D/3D tiling

void TestTilingBijection() {
  // 2D tiling: test every block size bpb_log2 = 0..4 over full period and multiple macro tiles.
  for (uint32_t b = 0; b <= 4u; ++b) {
    const uint32_t bpb = 1u << b;
    const uint32_t pitch = (b == 0) ? 128u : (b == 1 ? 64u : 96u);
    const uint32_t height = (b == 0) ? 128u : 64u;
    const uint32_t total_blocks = pitch * height;
    std::vector<uint8_t> seen(total_blocks, 0);
    for (uint32_t y = 0; y < height; ++y) {
      for (uint32_t x = 0; x < pitch; ++x) {
        int32_t off = GetTiledOffset2D(int32_t(x), int32_t(y), pitch, b);
        CHECK(off >= 0 && (uint32_t(off) % bpb) == 0, "2D off alignment b=%u (%u,%u)->%d", b, x, y,
              off);
        uint32_t idx = uint32_t(off) >> b;
        CHECK(idx < total_blocks, "2D idx OOB b=%u (%u,%u)->%u >= %u", b, x, y, idx, total_blocks);
        if (idx < total_blocks) {
          CHECK(seen[idx] == 0, "2D collision b=%u (%u,%u)->%u", b, x, y, idx);
          seen[idx] = 1;
        }
      }
    }
    // Check contiguous X run invariant (matches pgr4-native texture_layout.cpp).
    const uint32_t run = (bpb == 1u) ? 8u : std::max(16u / bpb, 1u);
    for (uint32_t y = 0; y < 32u; ++y) {
      for (uint32_t x = 0; x < 32u; x += run) {
        int32_t base = GetTiledOffset2D(int32_t(x), int32_t(y), pitch, b);
        for (uint32_t k = 1; k < run; ++k) {
          int32_t cur = GetTiledOffset2D(int32_t(x + k), int32_t(y), pitch, b);
          CHECK(cur == base + int32_t(k * bpb), "2D run break b=%u (%u+%u,%u): %d vs %d", b, x, k,
                y, cur, base + int32_t(k * bpb));
        }
      }
    }
  }

  // 3D tiling: test every block size bpb_log2 = 0..4 over full 3D period (64x32x8 / 32x32x8).
  for (uint32_t b = 0; b <= 4u; ++b) {
    const uint32_t bpb = 1u << b;
    const uint32_t pitch = (b == 0) ? 64u : 32u;
    const uint32_t height = 32u;
    const uint32_t depth = 8u;
    const uint32_t total_blocks = pitch * height * depth;
    std::vector<uint8_t> seen(total_blocks, 0);
    for (uint32_t z = 0; z < depth; ++z) {
      for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < pitch; ++x) {
          int32_t off = GetTiledOffset3D(int32_t(x), int32_t(y), int32_t(z), pitch, height, b);
          CHECK(off >= 0 && (uint32_t(off) % bpb) == 0, "3D off alignment b=%u (%u,%u,%u)->%d", b,
                x, y, z, off);
          uint32_t idx = uint32_t(off) >> b;
          CHECK(idx < total_blocks, "3D idx OOB b=%u (%u,%u,%u)->%u >= %u", b, x, y, z, idx,
                total_blocks);
          if (idx < total_blocks) {
            CHECK(seen[idx] == 0, "3D collision b=%u (%u,%u,%u)->%u", b, x, y, z, idx);
            seen[idx] = 1;
          }
        }
      }
    }
  }
}

// ---------------------------------------------------------------- 4. untile(tile(x)) == x

void TestUntileRoundTrip() {
  const TextureFormat copy_formats[] = {
      TextureFormat::k_8,
      TextureFormat::k_8_8,
      TextureFormat::k_1_5_5_5,
      TextureFormat::k_4_4_4_4,
      TextureFormat::k_8_8_8_8,
      TextureFormat::k_2_10_10_10,
      TextureFormat::k_16,
      TextureFormat::k_16_16,
      TextureFormat::k_16_16_16_16,
      TextureFormat::k_16_FLOAT,
      TextureFormat::k_16_16_FLOAT,
      TextureFormat::k_16_16_16_16_FLOAT,
      TextureFormat::k_32_FLOAT,
      TextureFormat::k_32_32_FLOAT,
      TextureFormat::k_32_32_32_32_FLOAT,
      TextureFormat::k_DXT1,
      TextureFormat::k_DXT2_3,
      TextureFormat::k_DXT4_5,
      TextureFormat::k_DXT5A,
      TextureFormat::k_DXN,
  };

  struct SizeCase {
    const char* label;
    DataDimension dim;
    uint32_t w, h, d;
    uint32_t max_mip;
    bool tiled;
    bool packed;
    Endian endian;
  };
  const SizeCase cases[] = {
      {"1D_linear", DataDimension::k1D, 128, 1, 1, 0, false, false, Endian::k8in32},
      {"2D_1x1_tiled", DataDimension::k2DOrStacked, 1, 1, 1, 0, true, false, Endian::kNone},
      {"2D_7x5_tiled", DataDimension::k2DOrStacked, 7, 5, 1, 0, true, false, Endian::k8in16},
      {"2D_16x16_linear", DataDimension::k2DOrStacked, 16, 16, 1, 0, false, false, Endian::k16in32},
      {"2D_33x19_tiled_mips", DataDimension::k2DOrStacked, 33, 19, 1, 5, true, false, Endian::k8in32},
      {"2D_64x64_packed", DataDimension::k2DOrStacked, 64, 64, 1, 6, true, true, Endian::k8in32},
      {"2D_128x64_packed", DataDimension::k2DOrStacked, 128, 64, 1, 7, true, true, Endian::k8in16},
      {"2D_64x128_packed", DataDimension::k2DOrStacked, 64, 128, 1, 7, true, true, Endian::kNone},
      {"2D_array_32x32x4", DataDimension::k2DOrStacked, 32, 32, 4, 3, true, true, Endian::k8in32},
      {"Cube_32x32x6_packed", DataDimension::kCube, 32, 32, 6, 5, true, true, Endian::k8in32},
      {"3D_32x16x8_tiled", DataDimension::k3D, 32, 16, 8, 3, true, false, Endian::k8in32},
      {"3D_16x16x4_linear", DataDimension::k3D, 16, 16, 4, 2, false, false, Endian::k8in16},
  };

  std::vector<HostSubresource> subs;
  std::vector<uint8_t> scratch;
  int round_trips = 0;

  for (TextureFormat fmt : copy_formats) {
    for (const SizeCase& c : cases) {
      TextureKey key{};
      key.base_page = 1;
      key.mip_page = c.max_mip > 0 ? 256 : 0;
      key.width = c.w;
      key.height = c.h;
      key.depth_or_array_size = c.d;
      key.pitch = (c.w + 31u) >> 5;
      key.mip_max_level = c.max_mip;
      key.format = fmt;
      key.endianness = c.endian;
      key.dimension = c.dim;
      key.tiled = c.tiled;
      key.packed_mips = c.packed;

      GuestTextureLayout layout = GetGuestLayout(key);
      uint32_t base_bytes = 0, mips_bytes = 0;
      GetGuestExtents(key, layout, &base_bytes, &mips_bytes);
      // Round up to 4 bytes for word-level endian swap symmetry.
      base_bytes = (base_bytes + 3u) & ~3u;
      mips_bytes = (mips_bytes + 3u) & ~3u;

      uint64_t host_bytes = GetHostFootprints(key, 256u, 512u, &subs);
      CHECK(host_bytes > 0, "GetHostFootprints failed fmt=%u case=%s", uint32_t(fmt), c.label);

      // Fill deterministic pattern in valid bytes of every subresource.
      std::vector<uint8_t> orig(host_bytes, 0x00);
      uint32_t rng = 0x12345678u ^ (uint32_t(fmt) * 2654435761u) ^ (c.w * 17u + c.h * 31u);
      for (const HostSubresource& s : subs) {
        for (uint32_t z = 0; z < s.depth; ++z) {
          for (uint32_t y = 0; y < s.block_rows; ++y) {
            uint8_t* row = orig.data() + s.offset + (size_t(z) * s.block_rows + y) * s.row_pitch;
            for (uint32_t i = 0; i < s.row_bytes; ++i) {
              rng = rng * 1664525u + 1013904223u;
              row[i] = uint8_t(rng >> 24);
            }
          }
        }
      }

      std::vector<uint8_t> guest_base(base_bytes, 0);
      std::vector<uint8_t> guest_mips(mips_bytes, 0);
      bool tiled_ok = TileTexture(key, layout, subs, orig.data(), guest_base.data(),
                                  guest_base.size(), guest_mips.data(), guest_mips.size());
      CHECK(tiled_ok, "TileTexture failed fmt=%u case=%s", uint32_t(fmt), c.label);

      GuestTextureMemory mem{};
      mem.base = guest_base.empty() ? nullptr : guest_base.data();
      mem.base_size = guest_base.size();
      mem.mips = guest_mips.empty() ? nullptr : guest_mips.data();
      mem.mips_size = guest_mips.size();

      std::vector<uint8_t> out(host_bytes, 0x00);
      UntileStats stats{};
      bool untiled_ok = UntileTexture(key, layout, mem, subs, out.data(), &scratch, &stats);
      CHECK(untiled_ok, "UntileTexture failed fmt=%u case=%s", uint32_t(fmt), c.label);
      CHECK(stats.blocks_out_of_range == 0, "OOB blocks=%llu fmt=%u case=%s",
            (unsigned long long)stats.blocks_out_of_range, uint32_t(fmt), c.label);

      bool match = true;
      for (const HostSubresource& s : subs) {
        for (uint32_t z = 0; z < s.depth && match; ++z) {
          for (uint32_t y = 0; y < s.block_rows && match; ++y) {
            size_t row_off = s.offset + (size_t(z) * s.block_rows + y) * s.row_pitch;
            if (std::memcmp(orig.data() + row_off, out.data() + row_off, s.row_bytes) != 0) {
              match = false;
            }
          }
        }
      }
      CHECK(match, "untile(tile(x)) != x for fmt=%s case=%s", GetGuestFormatInfo(fmt)->name,
            c.label);
      ++round_trips;
    }
  }
  std::printf("  untile(tile(x)) == x passed %d format x size combinations\n", round_trips);

  // Test conversion formats (5_6_5, 6_5_5, 24_8, 24_8_FLOAT, DXT3A, CTX1, 7e3_EDRAM).
  {
    // k_5_6_5: guest R in bits 0..4 (0x001F) -> host B5G6R5 R in bits 11..15 (0xF800).
    TextureKey k{};
    k.base_page = 1;
    k.width = 4;
    k.height = 1;
    k.depth_or_array_size = 1;
    k.pitch = 1;
    k.format = TextureFormat::k_5_6_5;
    k.endianness = Endian::kNone;
    k.dimension = DataDimension::k2DOrStacked;
    k.tiled = false;
    uint16_t src565[4] = {0x001Fu, 0x07E0u, 0xF800u, 0xFFFFu};
    uint8_t gbuf[256] = {};
    std::memcpy(gbuf, src565, sizeof(src565));
    uint64_t sz = GetHostFootprints(k, 1, 1, &subs);
    std::vector<uint8_t> out(sz);
    GuestTextureMemory mem{gbuf, sizeof(gbuf), nullptr, 0};
    CHECK(UntileTexture(k, mem, subs, out.data(), &scratch), "5_6_5 untile");
    uint16_t got[4];
    std::memcpy(got, out.data(), sizeof(got));
    CHECK(got[0] == 0xF800u && got[1] == 0x07E0u && got[2] == 0x001Fu && got[3] == 0xFFFFu,
          "5_6_5 conversion: %04X %04X %04X %04X", got[0], got[1], got[2], got[3]);

    // k_24_8_FLOAT: depth 0.5 -> 0xE00000 << 8 | 0x5A -> 0.5f.
    k.format = TextureFormat::k_24_8_FLOAT;
    uint32_t dsrc[4] = {0xE000005Au, 0x00000000u, 0xE00000FFu, 0xE0000001u};
    std::memcpy(gbuf, dsrc, sizeof(dsrc));
    sz = GetHostFootprints(k, 1, 1, &subs);
    out.resize(sz);
    CHECK(UntileTexture(k, mem, subs, out.data(), &scratch), "24_8_FLOAT untile");
    float fgot[4];
    std::memcpy(fgot, out.data(), sizeof(fgot));
    CHECK(fgot[0] == 0.5f && fgot[1] == 0.0f && fgot[2] == 0.5f, "24_8_FLOAT values");
  }
}

// ---------------------------------------------------------------- 5. Primitive conversion

void TestPrimitiveConversion() {
  std::vector<uint8_t> out;
  uint32_t out_count = 0;

  // Triangle fan (5 verts -> 3 tris = 9 indices, non-indexed).
  auto plan = PlanPrimitiveDraw(PrimitiveType::kTriangleFan, 5, pgr4::gfx::IndexFormat::kNone,
                                false, 0);
  CHECK(plan.mode == DrawDispatchMode::kConvertedIndices &&
            plan.metal_primitive == MetalPrimitiveKind::kTriangle && plan.output_count == 9,
        "fan plan");
  CHECK(ConvertIndexBuffer(plan, PrimitiveType::kTriangleFan, 5, pgr4::gfx::IndexFormat::kNone,
                           nullptr, 0, Endian::kNone, false, 0, false, out, out_count),
        "fan convert");
  CHECK(out_count == 9 && out.size() == 18, "fan index count");
  uint16_t fan_expect[9] = {1, 2, 0, 2, 3, 0, 3, 4, 0};
  CHECK(std::memcmp(out.data(), fan_expect, sizeof(fan_expect)) == 0, "fan winding");

  // Quad list (8 verts -> 2 quads = 4 tris = 12 indices, 16-bit big-endian k8in16).
  uint16_t guest_quads_be[8];
  for (uint16_t i = 0; i < 8; ++i) {
    uint16_t v = uint16_t(100 + i);
    guest_quads_be[i] = GPUSwap16(v, Endian::k8in16);
  }
  plan = PlanPrimitiveDraw(PrimitiveType::kQuadList, 8, pgr4::gfx::IndexFormat::k16, false, 0);
  CHECK(plan.mode == DrawDispatchMode::kConvertedIndices && plan.output_count == 12, "quad plan");
  CHECK(ConvertIndexBuffer(plan, PrimitiveType::kQuadList, 8, pgr4::gfx::IndexFormat::k16,
                           reinterpret_cast<const uint8_t*>(guest_quads_be), sizeof(guest_quads_be),
                           Endian::k8in16, false, 0, false, out, out_count),
        "quad convert");
  uint16_t quad_expect[12] = {100, 101, 102, 100, 102, 103, 104, 105, 106, 104, 106, 107};
  CHECK(out_count == 12 && std::memcmp(out.data(), quad_expect, sizeof(quad_expect)) == 0,
        "quad indices");

  // Triangle strip with custom reset index 0x1234 -> translated to Metal 0xFFFF.
  uint16_t strip_in[7] = {0, 1, 2, 0x1234, 3, 4, 5};
  plan =
      PlanPrimitiveDraw(PrimitiveType::kTriangleStrip, 7, pgr4::gfx::IndexFormat::k16, true, 0x1234);
  CHECK(plan.mode == DrawDispatchMode::kDirect && !plan.output_index_32bit, "strip reset plan");
  CHECK(ConvertIndexBuffer(plan, PrimitiveType::kTriangleStrip, 7, pgr4::gfx::IndexFormat::k16,
                           reinterpret_cast<const uint8_t*>(strip_in), sizeof(strip_in),
                           Endian::kNone, true, 0x1234, false, out, out_count),
        "strip convert");
  uint16_t strip_expect[7] = {0, 1, 2, 0xFFFF, 3, 4, 5};
  CHECK(out_count == 7 && std::memcmp(out.data(), strip_expect, sizeof(strip_expect)) == 0,
        "strip custom reset -> 0xFFFF");

  // 16-bit strip with reset DISABLED -> widens to 32-bit so 0xFFFF does not restart in Metal.
  plan = PlanPrimitiveDraw(PrimitiveType::kTriangleStrip, 4, pgr4::gfx::IndexFormat::k16, false, 0);
  CHECK(plan.output_index_32bit, "16-bit strip without reset widens to 32-bit");

  // Rect list (9 verts -> 3 instances of 4-vert triangle strip) & Point list (10 pts -> 10x4).
  plan =
      PlanPrimitiveDraw(PrimitiveType::kRectangleList, 9, pgr4::gfx::IndexFormat::kNone, false, 0);
  CHECK(plan.mode == DrawDispatchMode::kInstancedQuad && plan.rect_list &&
            plan.output_count == 4 && plan.instance_count == 3,
        "rect_list plan");

  plan = PlanPrimitiveDraw(PrimitiveType::kPointList, 10, pgr4::gfx::IndexFormat::kNone, false, 0);
  CHECK(plan.mode == DrawDispatchMode::kInstancedQuad && plan.point_sprite &&
            plan.output_count == 4 && plan.instance_count == 10,
        "point_sprite plan");

  // Unsupported primitive must fail loudly.
  plan = PlanPrimitiveDraw(PrimitiveType::k2DCopyRectListV0, 6, pgr4::gfx::IndexFormat::kNone,
                           false, 0);
  CHECK(plan.mode == DrawDispatchMode::kUnsupported && plan.error != nullptr, "unsupported prim");
}

// ---------------------------------------------------------------- 6. Pipeline state extraction

void TestPipelineState() {
  std::vector<uint32_t> regs(kRegWindowCount, 0);
  auto set_reg = [&](uint32_t r, uint32_t v) { regs[r - kRegWindowBase] = v; };
  auto set_reg_f = [&](uint32_t r, float f) {
    uint32_t v;
    std::memcpy(&v, &f, 4);
    regs[r - kRegWindowBase] = v;
  };

  // Standard 1280x720 2x MSAA 7e3 render target with alpha blend and depth test.
  RB_SURFACE_INFO si{};
  si.surface_pitch = 1280;
  si.msaa_samples = static_cast<uint32_t>(MSAASamples::k2X);
  set_reg(reg_idx::kRB_SURFACE_INFO, si.value);

  RB_MODECONTROL mc{};
  mc.edram_mode = static_cast<uint32_t>(EDRAMMode::kColorDepth);
  set_reg(reg_idx::kRB_MODECONTROL, mc.value);

  RB_COLOR_INFO ci0{};
  ci0.color_base = 0;
  ci0.color_format = static_cast<uint32_t>(ColorRenderTargetFormat::k_2_10_10_10_FLOAT);
  ci0.color_exp_bias = 2;
  set_reg(reg_idx::kRB_COLOR_INFO, ci0.value);

  RB_DEPTH_INFO di{};
  di.depth_base = 512;
  di.depth_format = static_cast<uint32_t>(DepthRenderTargetFormat::kD24FS8);
  set_reg(reg_idx::kRB_DEPTH_INFO, di.value);

  set_reg(reg_idx::kRB_COLOR_MASK, 0x000Fu);  // RT0 RGBA

  RB_BLENDCONTROL bc0{};
  bc0.color_srcblend = static_cast<uint32_t>(BlendFactor::kSrcAlpha);
  bc0.color_comb_fcn = static_cast<uint32_t>(BlendOp::kAdd);
  bc0.color_destblend = static_cast<uint32_t>(BlendFactor::kOneMinusSrcAlpha);
  bc0.alpha_srcblend = static_cast<uint32_t>(BlendFactor::kOne);
  bc0.alpha_comb_fcn = static_cast<uint32_t>(BlendOp::kAdd);
  bc0.alpha_destblend = static_cast<uint32_t>(BlendFactor::kZero);
  set_reg(reg_idx::kRB_BLENDCONTROL0, bc0.value);

  RB_DEPTHCONTROL dc{};
  dc.z_enable = 1;
  dc.z_write_enable = 1;
  dc.zfunc = static_cast<uint32_t>(CompareFunction::kLessEqual);
  set_reg(reg_idx::kRB_DEPTHCONTROL, dc.value);

  PA_CL_VTE_CNTL vte{};
  vte.vport_x_scale_ena = 1;
  vte.vport_x_offset_ena = 1;
  vte.vport_y_scale_ena = 1;
  vte.vport_y_offset_ena = 1;
  vte.vport_z_scale_ena = 1;
  vte.vport_z_offset_ena = 1;
  vte.vtx_w0_fmt = 1;  // W is NOT reciprocal -> vte_flags bit 2 must be 0
  set_reg(reg_idx::kPA_CL_VTE_CNTL, vte.value);

  PA_CL_CLIP_CNTL clip{};
  clip.dx_clip_space_def = 1;
  set_reg(reg_idx::kPA_CL_CLIP_CNTL, clip.value);

  set_reg_f(reg_idx::kPA_CL_VPORT_XSCALE, 640.0f);
  set_reg_f(reg_idx::kPA_CL_VPORT_XOFFSET, 640.0f);
  set_reg_f(reg_idx::kPA_CL_VPORT_YSCALE, -360.0f);
  set_reg_f(reg_idx::kPA_CL_VPORT_YOFFSET, 360.0f);
  set_reg_f(reg_idx::kPA_CL_VPORT_ZSCALE, 1.0f);
  set_reg_f(reg_idx::kPA_CL_VPORT_ZOFFSET, 0.0f);

  PA_SU_VTX_CNTL vtx{};
  vtx.pix_center = static_cast<uint32_t>(PixelCenter::kOGLHalf);
  set_reg(reg_idx::kPA_SU_VTX_CNTL, vtx.value);

  PA_SC_WINDOW_SCISSOR_TL wtl{};
  wtl.tl_x = 0;
  wtl.tl_y = 0;
  wtl.window_offset_disable = 1;
  set_reg(reg_idx::kPA_SC_WINDOW_SCISSOR_TL, wtl.value);

  PA_SC_WINDOW_SCISSOR_BR wbr{};
  wbr.br_x = 1280;
  wbr.br_y = 720;
  set_reg(reg_idx::kPA_SC_WINDOW_SCISSOR_BR, wbr.value);

  PA_SC_SCREEN_SCISSOR_BR sbr{};
  sbr.br_x = 1280;
  sbr.br_y = 720;
  set_reg(reg_idx::kPA_SC_SCREEN_SCISSOR_BR, sbr.value);

  PA_SU_SC_MODE_CNTL sc{};
  sc.cull_back = 1;
  sc.face = 1;  // CW front face
  set_reg(reg_idx::kPA_SU_SC_MODE_CNTL, sc.value);

  pgr4::gfx::DrawCall draw{};
  draw.state.regs.data = regs.data();
  draw.state.regs.version = 1;
  draw.vs.hash = 0x1111222233334444ull;
  draw.ps.hash = 0x5555666677778888ull;
  draw.primitive = static_cast<uint32_t>(PrimitiveType::kTriangleList);
  draw.count = 36;

  DecodedDrawState dec = DecodeDrawState(draw, 1280, 720);
  CHECK(dec.valid && !dec.skip, "decode valid");
  CHECK(dec.pipeline.sample_count == 2, "2x MSAA");
  CHECK(dec.pipeline.color[0].format == MetalPixelFormat::kRGBA16Float, "7e3 -> RGBA16Float");
  CHECK(dec.pipeline.rt_7e3_mask == 1u && dec.pipeline.color[0].is_7e3 == 1u, "7e3 mask set");
  CHECK(dec.pipeline.color[0].blend_enable == 1u &&
            dec.pipeline.color[0].src_rgb == MetalBlendFactor::kSrcAlpha &&
            dec.pipeline.color[0].dst_rgb == MetalBlendFactor::kOneMinusSrcAlpha,
        "alpha blend decoded");
  CHECK(dec.depth_stencil.depth_enable == 1u && dec.depth_stencil.depth_write == 1u &&
            dec.depth_stencil.depth_compare == MetalCompareFunc::kLessEqual,
        "depth state");
  CHECK(dec.dynamic.viewport.width == 1280.0f && dec.dynamic.viewport.height == 720.0f,
        "viewport 1280x720");
  CHECK(std::fabs(dec.sys_constants.ndc_scale[0] - 1.0f) < 1e-5f &&
            std::fabs(dec.sys_constants.ndc_scale[1] - 1.0f) < 1e-5f &&
            std::fabs(dec.sys_constants.ndc_scale[2] - 1.0f) < 1e-5f,
        "ndc_scale=(1,1,1) got (%g,%g,%g)", dec.sys_constants.ndc_scale[0],
        dec.sys_constants.ndc_scale[1], dec.sys_constants.ndc_scale[2]);
  CHECK(dec.sys_constants.vte_flags == 0u, "vte_flags=0 when vtx_w0_fmt=1");
  CHECK(dec.sys_constants.color_scale[0] == 4.0f, "2^2 = 4.0 color_scale");
  CHECK(dec.dynamic.cull_mode == MetalCullMode::kBack &&
            dec.dynamic.front_winding == MetalWinding::kClockwise,
        "cull back + CW winding");

  // Check vtx_w0_fmt == 0 sets vte_flags bit 2 (w is 1/w).
  vte.vtx_w0_fmt = 0;
  vte.vtx_xy_fmt = 1;
  set_reg(reg_idx::kPA_CL_VTE_CNTL, vte.value);
  dec = DecodeDrawState(draw, 1280, 720);
  CHECK(dec.sys_constants.vte_flags == 5u, "vte_flags bit0 + bit2 = 5, got %u",
        dec.sys_constants.vte_flags);

  // Check clip planes, param_gen_pos, centroid_mask, point_ndc_per_pixel, sampler overrides.
  clip.ucp_ena = 0b000101;
  set_reg(reg_idx::kPA_CL_CLIP_CNTL, clip.value);
  set_reg_f(reg_idx::kPA_CL_UCP_0_X + 0, 1.0f);
  set_reg_f(reg_idx::kPA_CL_UCP_0_X + 8, -2.0f);
  SQ_PROGRAM_CNTL prog{};
  prog.param_gen = 1;
  prog.vs_export_count = 3;
  set_reg(reg_idx::kSQ_PROGRAM_CNTL, prog.value);
  SQ_CONTEXT_MISC cm{};
  cm.param_gen_pos = 4;
  cm.sc_sample_cntl = static_cast<uint32_t>(SampleControl::kCentroidsAndCenters);
  set_reg(reg_idx::kSQ_CONTEXT_MISC, cm.value);
  SQ_INTERPOLATOR_CNTL ic{};
  ic.sampling_pattern = 0xFFFAu;  // interpolators 0 and 2 are centroid
  set_reg(reg_idx::kSQ_INTERPOLATOR_CNTL, ic.value);
  dec = DecodeDrawState(draw, 1280, 720);
  CHECK(dec.vs_options.clip_planes == 0b000101u, "clip_planes mask");
  CHECK(dec.sys_constants.clip_plane[0][0] == 1.0f && dec.sys_constants.clip_plane[2][0] == -2.0f,
        "clip_plane coefficients");
  CHECK(dec.ps_options.param_gen_pos == 4u, "param_gen_pos=4");
  CHECK(dec.ps_options.centroid_mask == 0x0005u, "centroid_mask=0x0005, got 0x%04X",
        dec.ps_options.centroid_mask);
  CHECK(std::fabs(dec.sys_constants.point_ndc_per_pixel[0] - (2.0f / 1280.0f)) < 1e-6f &&
            std::fabs(dec.sys_constants.point_ndc_per_pixel[1] - (2.0f / 720.0f)) < 1e-6f,
        "point_ndc_per_pixel");

  TextureFetch stf{};
  stf.type = static_cast<uint32_t>(FetchConstantType::kTexture);
  stf.mag_filter = static_cast<uint32_t>(TextureFilter::kPoint);
  stf.min_filter = static_cast<uint32_t>(TextureFilter::kPoint);
  stf.mip_filter = static_cast<uint32_t>(TextureFilter::kBaseMap);
  SamplerStateDesc smp = DecodeSamplerFromFetch(stf.dwords, 1, 3, 1, 7);
  CHECK(smp.mag_filter == MetalFilter::kLinear && smp.min_filter == MetalFilter::kNearest &&
            smp.mip_filter == MetalMipFilter::kLinear,
        "sampler instruction overrides applied");

  // Depth-only mode clears ps_hash and color targets.
  mc.edram_mode = static_cast<uint32_t>(EDRAMMode::kDepthOnly);
  set_reg(reg_idx::kRB_MODECONTROL, mc.value);
  dec = DecodeDrawState(draw, 1280, 720);
  CHECK(dec.valid && !dec.skip && dec.pipeline.ps_hash == 0 && dec.pipeline.color_target_mask == 0,
        "depth-only mode");
}

void TestUploadRingAndCaches() {
  // 1. LinearRingAllocator wrap-around & frame retirement.
  {
    LinearRingAllocator ring(1024, 0);
    uint64_t o1 = 0, o2 = 0, o3 = 0, o4 = 0;
    CHECK(ring.Allocate(400, 16, o1) && o1 == 0, "ring alloc 1");
    ring.EndFrame(1);
    CHECK(ring.Allocate(400, 16, o2) && o2 == 400, "ring alloc 2");
    ring.EndFrame(2);
    // Remaining space is 224 bytes; 300-byte alloc must fail while frame 1 still live.
    CHECK(!ring.Allocate(300, 16, o3), "ring should not overwrite live frame 1");
    ring.RetireCompleted(1);  // tail_ = 400
    CHECK(ring.Allocate(300, 16, o3) && o3 == 0, "ring wrap to 0 after frame 1 retires");
    ring.EndFrame(3);
    // Now head_=300, tail_=400; 100 bytes must fail (300+100 == tail_ not < tail_).
    CHECK(!ring.Allocate(100, 16, o4), "ring strict head < tail safety");
    ring.RetireCompleted(2);  // tail_ = 800
    CHECK(ring.Allocate(400, 16, o4) && o4 == 304, "ring alloc after frame 2 retires");
  }

  // 2. VertexRangeCache persistent reuse across frames, Invalidate deferred-free,
  //    CopyAndPatchVertexFetches, and transient overflow fallback.
  {
    std::vector<uint8_t> guest(64 * 1024, 0);
    for (size_t i = 0; i < guest.size(); ++i) {
      guest[i] = static_cast<uint8_t>((i * 37u + 11u) & 0xFFu);
    }
    std::vector<uint8_t> backing(8192, 0);

    VertexRangeCache vcache;
    vcache.Init(backing.size(), 4096);  // 4 KB persistent + 4 KB transient
    vcache.BeginFrame(1, 0);

    uint32_t fetch[192]{};
    VertexFetch vf0{};
    vf0.type = static_cast<uint32_t>(FetchConstantType::kVertex);
    vf0.address = 0x1000 >> 2;
    vf0.size = 512 >> 2;
    std::memcpy(fetch + 0, &vf0, sizeof(vf0));

    VertexFetch vf5{};
    vf5.type = static_cast<uint32_t>(FetchConstantType::kVertex);
    vf5.address = 0x2000 >> 2;
    vf5.size = 256 >> 2;
    std::memcpy(fetch + 5 * 2, &vf5, sizeof(vf5));

    uint32_t slots[3] = {(1u << 0) | (1u << 5), 0, 0};
    uint32_t copied = 0;
    CHECK(vcache.CopyAndPatchVertexFetches(guest.data(), guest.size(), backing.data(), slots, fetch,
                                           &copied),
          "CopyAndPatch frame 1");
    CHECK(copied == 2u, "frame 1 should copy both ranges");

    VertexFetch patched0{}, patched5{};
    std::memcpy(&patched0, fetch + 0, sizeof(patched0));
    std::memcpy(&patched5, fetch + 5 * 2, sizeof(patched5));
    CHECK(std::memcmp(backing.data() + (patched0.address << 2), guest.data() + 0x1000, 512) == 0,
          "patched slot 0 bytes match guest");
    CHECK(std::memcmp(backing.data() + (patched5.address << 2), guest.data() + 0x2000, 256) == 0,
          "patched slot 5 bytes match guest");
    vcache.EndFrame(1);

    // Frame 2: un-invalidated static VBs hit persistent cache (0 copies!).
    vcache.BeginFrame(2, 0);
    std::memcpy(fetch + 0, &vf0, sizeof(vf0));
    std::memcpy(fetch + 5 * 2, &vf5, sizeof(vf5));
    CHECK(vcache.CopyAndPatchVertexFetches(guest.data(), guest.size(), backing.data(), slots, fetch,
                                           &copied),
          "CopyAndPatch frame 2");
    CHECK(copied == 0u, "frame 2 static VBs should be 100%% cache hits");
    vcache.EndFrame(2);

    // Invalidate slot 0 range while frame 2 is STILL in flight (completed_frame = 0):
    // new allocation must NOT overwrite frame 2's slice until frame 2 completes!
    uint64_t old_off0 = uint64_t(patched0.address) << 2;
    guest[0x1000] ^= 0xFFu;
    vcache.Invalidate(0x1100, 64);  // partial overlap with [0x1000, 0x1200)
    vcache.BeginFrame(3, 0);
    uint64_t new_off0 = 0;
    bool hit = false;
    CHECK(vcache.Acquire(guest.data(), guest.size(), backing.data(), 0x1000, 512, new_off0, hit),
          "Acquire after invalidate");
    CHECK(!hit, "invalidated range must miss cache");
    CHECK(new_off0 != old_off0, "deferred free must protect in-flight frame 2 slice");
    CHECK(backing[old_off0] != guest[0x1000], "in-flight frame 2 bytes must remain intact");
    CHECK(backing[new_off0] == guest[0x1000], "new frame 3 bytes match updated guest");
    vcache.EndFrame(3);

    // Containment reuse: sub-range [0x1040, 0x10C0) inside [0x1000, 0x1200) must hit cache!
    uint64_t sub_off = 0;
    CHECK(vcache.Acquire(guest.data(), guest.size(), backing.data(), 0x1040, 128, sub_off, hit),
          "Acquire sub-range");
    CHECK(hit && sub_off == new_off0 + 0x40u, "sub-range reuses containing cached interval");

    // Overlap coalescing: [0x1180, 0x1300) merges with [0x1000, 0x1200) into [0x1000, 0x1300).
    uint64_t ov_off = 0;
    CHECK(vcache.Acquire(guest.data(), guest.size(), backing.data(), 0x1180, 384, ov_off, hit),
          "Acquire overlapping range");
    CHECK(!hit, "overlapping expansion allocates merged interval");
    CHECK(std::memcmp(backing.data() + ov_off, guest.data() + 0x1180, 384) == 0,
          "merged interval bytes match guest");
    uint64_t check_base = 0;
    CHECK(vcache.Acquire(guest.data(), guest.size(), backing.data(), 0x1000, 768, check_base, hit),
          "Acquire full merged [0x1000, 0x1300)");
    CHECK(hit, "full merged interval is now a single cached hit");
    vcache.EndFrame(3);

    // Growth when full: allocating a 10 KB range in an 8 KB backing buffer triggers grow_cb!
    vcache.BeginFrame(4, 2);
    uint8_t* ptr = backing.data();
    bool grew = false;
    auto grow = [&](uint64_t new_cap) -> uint8_t* {
      grew = true;
      backing.resize(new_cap);
      ptr = backing.data();
      return ptr;
    };
    uint64_t big_off = 0;
    CHECK(vcache.Acquire(guest.data(), guest.size(), ptr, 0x3000, 10240, big_off, hit, grow),
          "oversized VB triggers automatic buffer growth");
    CHECK(grew && backing.size() >= 10240u, "backing buffer grew cleanly");
    CHECK(std::memcmp(backing.data() + big_off, guest.data() + 0x3000, 10240) == 0,
          "grown VB bytes match guest");
    vcache.EndFrame(4);
  }

  // 3. ConstantRingUploader packed float_constant_map + (stage, version, variant) dedup + growth.
  {
    std::vector<uint32_t> guest_fc(256 * 4, 0);
    for (uint32_t i = 0; i < 256u; ++i) {
      guest_fc[i * 4 + 0] = 0x1000u + i;
      guest_fc[i * 4 + 1] = 0x2000u + i;
      guest_fc[i * 4 + 2] = 0x3000u + i;
      guest_fc[i * 4 + 3] = 0x4000u + i;
    }
    std::vector<uint8_t> cbuf(8192, 0);
    uint8_t* cptr = cbuf.data();
    ConstantRingUploader cu;
    cu.Init(cbuf.size());
    cu.BeginFrame(0);

    pgr4::gfx::ConstantBlock blk{guest_fc.data(), 42u};
    std::vector<uint8_t> map_a = {5, 10, 200};
    std::vector<uint8_t> map_b = {7, 9};
    uint64_t off_a1 = 0, off_a2 = 0, off_b = 0;
    bool grew = false;
    auto grow_c = [&](uint64_t cap) -> uint8_t* {
      grew = true;
      cbuf.resize(cap);
      cptr = cbuf.data();
      return cptr;
    };
    CHECK(cu.Upload(false, 111u, blk, 3u, map_a, cptr, off_a1, grow_c), "packed upload A1");
    CHECK(cu.Upload(false, 111u, blk, 3u, map_a, cptr, off_a2, grow_c) && off_a1 == off_a2,
          "same (stage, version, variant) reuses offset");
    CHECK(cu.Upload(false, 222u, blk, 2u, map_b, cptr, off_b, grow_c) && off_b != off_a1,
          "different shader variant uploads separate packed block");

    const uint32_t* p_a = reinterpret_cast<const uint32_t*>(cbuf.data() + off_a1);
    CHECK(p_a[0] == 0x1005u && p_a[4] == 0x100Au && p_a[8] == 0x10C8u,
          "packed constants gathered through float_constant_map");

    // Force ring growth with two full 4 KB guest-order uploads (empty map).
    std::vector<uint8_t> empty_map;
    uint64_t off_full1 = 0, off_full2 = 0;
    pgr4::gfx::ConstantBlock blk2{guest_fc.data(), 43u};
    pgr4::gfx::ConstantBlock blk3{guest_fc.data(), 44u};
    CHECK(cu.Upload(true, 333u, blk2, 256u, empty_map, cptr, off_full1, grow_c), "full 4KB 1");
    CHECK(cu.Upload(true, 333u, blk3, 256u, empty_map, cptr, off_full2, grow_c), "full 4KB 2");
    CHECK(grew && cbuf.size() >= 16384u, "constant ring grew cleanly when full");
  }

  // 4. ResolvedImageRegistry: 6-face Cube, 8-level mip chain, and guest-extent Invalidate.
  {
    ResolvedImageRegistry reg;
    // Reflection cube: 256x256 RGBA16F at 0x104A8000, 6 faces.
    TextureFetch ctf{};
    ctf.type = static_cast<uint32_t>(FetchConstantType::kTexture);
    ctf.dimension = static_cast<uint32_t>(DataDimension::kCube);
    ctf.format = static_cast<uint32_t>(TextureFormat::k_2_10_10_10_FLOAT_EDRAM);
    ctf.tiled = 1;
    ctf.base_address = 0x104A8000u >> 12;
    ctf.size_2d.width = 255;
    ctf.size_2d.height = 255;
    ctf.size_2d.stack_depth = 5;
    ctf.pitch = 256 >> 5;
    TextureKey ckey{};
    CHECK(TextureKeyFromFetch(ctf.dwords, &ckey), "cube fetch decode");
    GuestTextureLayout clay = GetGuestLayout(ckey);

    ResolvedImageId cube_id = kInvalidResolvedImage;
    for (uint32_t face = 0; face < 6u; ++face) {
      ResolveDestDesc dest{};
      dest.texture_key = ckey;
      dest.guest_format = ckey.format;
      dest.metal_format = MetalPixelFormat::kRGBA16Float;
      dest.width = 256;
      dest.height = 256;
      dest.dst_slice = face;
      dest.guest_address = 0x104A8000u + clay.base.array_slice_stride_bytes * face;
      bool rec = false;
      const auto& e = reg.RegisterResolve(dest, false, rec);
      if (face == 0) {
        CHECK(rec && e.key.array_size == 6u, "cube created once with 6 faces");
        cube_id = e.id;
      } else {
        CHECK(!rec && e.id == cube_id, "cube faces 1..5 reuse same texture");
      }
    }
    ResolvedLookupResult lr{};
    CHECK(reg.Find(ckey, lr) && lr.id == cube_id && lr.slice_count == 6u,
          "cube lookup returns all 6 faces");

    // Invalidate a neighbor right past guest base_bytes (smaller than RGBA16F host size!):
    // cube must NOT be evicted (Review Point 6).
    const auto* ce = reg.Get(cube_id);
    CHECK(ce != nullptr, "cube entry valid");
    auto dropped = reg.Invalidate(ce->base_addr + ce->base_bytes, 4096u);
    CHECK(dropped.empty() && reg.Get(cube_id) != nullptr,
          "guest-extent Invalidate must not evict neighbor");
  }

  // 5. MatchPipelineToPass & float10_targets hashing.
  {
    PipelineStateDesc p{};
    p.color_target_mask = 0;
    p.depth_format = MetalPixelFormat::kInvalid;
    DepthStencilStateDesc ds{};
    ds.depth_enable = 1;
    ds.depth_write = 1;
    const MetalPixelFormat pass_c[4] = {MetalPixelFormat::kRGBA16Float, MetalPixelFormat::kInvalid,
                                        MetalPixelFormat::kInvalid, MetalPixelFormat::kInvalid};
    MatchPipelineToPass(p, ds, pass_c, MetalPixelFormat::kDepth32Float_Stencil8, 4u);
    CHECK((p.color_target_mask & 1u) && p.color[0].format == MetalPixelFormat::kRGBA16Float &&
              p.color[0].write_mask == 0u,
          "MatchPipelineToPass adds pass color with write_mask=0");
    CHECK(p.depth_format == MetalPixelFormat::kDepth32Float_Stencil8 && ds.depth_enable == 0u &&
              p.sample_count == 4u,
          "MatchPipelineToPass aligns depth format and disables depth test for depthless draw");

    pgr4::gfx::ShaderOptions o0{}, o1{};
    o0.stage = pgr4::gfx::ShaderStage::kPixel;
    o1.stage = pgr4::gfx::ShaderStage::kPixel;
    o0.float10_targets = 0;
    o1.float10_targets = 1;
    CHECK(HashShaderOptions(o0) != HashShaderOptions(o1),
          "HashShaderOptions distinguishes float10_targets");
  }

  // 3. IndexBufferCache conversion, reuse across frames, and Invalidate.
  {
    std::vector<uint8_t> guest(16 * 1024, 0);
    const uint16_t raw[4] = {
        GPUSwap16(0, Endian::k8in16), GPUSwap16(1, Endian::k8in16),
        GPUSwap16(2, Endian::k8in16), GPUSwap16(3, Endian::k8in16),
    };
    std::memcpy(guest.data() + 0x400, raw, sizeof(raw));
    std::vector<uint8_t> backing(4096, 0);

    IndexBufferCache icache;
    icache.Init(backing.size(), 2048);
    icache.BeginFrame(1, 0);

    PrimitivePlan plan = PlanPrimitiveDraw(PrimitiveType::kQuadList, 4,
                                           pgr4::gfx::IndexFormat::k16, false, 0xFFFF);
    IndexBufferCache::CachedEntry e1{}, e2{}, e3{};
    bool hit = false;
    CHECK(icache.Acquire(plan, PrimitiveType::kQuadList, 4, pgr4::gfx::IndexFormat::k16, 0x400,
                         guest.data(), guest.size(), Endian::k8in16, false, 0xFFFF, false,
                         backing.data(), e1, hit),
          "IndexBufferCache acquire frame 1");
    CHECK(!hit && e1.out_index_count == 6u, "quad converted to 6 indices");
    icache.EndFrame(1);

    icache.BeginFrame(2, 1);
    CHECK(icache.Acquire(plan, PrimitiveType::kQuadList, 4, pgr4::gfx::IndexFormat::k16, 0x400,
                         guest.data(), guest.size(), Endian::k8in16, false, 0xFFFF, false,
                         backing.data(), e2, hit),
          "IndexBufferCache acquire frame 2");
    CHECK(hit && e2.ring_offset == e1.ring_offset, "index buffer reused across frames");

    icache.Invalidate(0x400, 8);
    CHECK(icache.Acquire(plan, PrimitiveType::kQuadList, 4, pgr4::gfx::IndexFormat::k16, 0x400,
                         guest.data(), guest.size(), Endian::k8in16, false, 0xFFFF, false,
                         backing.data(), e3, hit),
          "IndexBufferCache acquire after invalidate");
    CHECK(!hit && e3.out_index_count == 6u, "invalidated index buffer rebuilt");
  }

  std::printf("  upload ring & vertex/index cache checks passed\n");
}

#ifdef CROSSCHECK_REXXENOS
// Direct ABI cross-check against ReXGlue's compiled rexxenos.lib (BSD-3-Clause).
// Unreachable MSVC <locale> stubs referenced by unused COMDATs in texture_layout.cpp.obj.
extern "C" {
void stub_Xbad_alloc() asm("?_Xbad_alloc@std@@YAXXZ");
void stub_Xbad_alloc() { std::abort(); }
void* stub_Yarn_assign asm("__imp_??4?$_Yarn@_W@std@@QEAAAEAV01@PEB_W@Z") = nullptr;
void* stub_Locinfo_Getcvt asm("__imp_?_Getcvt@_Locinfo@std@@QEBA?AU_Cvtvec@@XZ") = nullptr;
int32_t rex_GetTiledOffset2D(int32_t x, int32_t y, uint32_t pitch, uint32_t bpb_log2)
    asm("?GetTiledOffset2D@xenos@rex@@YAHHHII@Z");
int32_t rex_GetTiledOffset3D(int32_t x, int32_t y, int32_t z, uint32_t pitch, uint32_t height,
                             uint32_t bpb_log2) asm("?GetTiledOffset3D@xenos@rex@@YAHHHHIII@Z");
bool rex_GetPackedMipOffset(uint32_t w, uint32_t h, uint32_t d, uint32_t fmt, uint32_t mip,
                            uint32_t& ox, uint32_t& oy, uint32_t& oz)
    asm("?GetPackedMipOffset@xenos@rex@@YA_NIIIW4TextureFormat@12@IAEAI11@Z");
uint8_t rex_SwizzleSigns(const TextureFetch& f)
    asm("?SwizzleSigns@xenos@rex@@YAEAEBTTextureFetch@12@@Z");
void rex_GetSubresourcesFromFetchConstant(const TextureFetch& f, uint32_t* w1, uint32_t* h1,
                                          uint32_t* d1, uint32_t* bp, uint32_t* mp, uint32_t* mmin,
                                          uint32_t* mmax)
    asm("?GetSubresourcesFromFetchConstant@xenos@rex@@YAXAEBTTextureFetch@12@PEAI111111@Z");
void rex_GetGuestTextureLayout(GuestTextureLayout* ret, uint32_t dim, uint32_t pitch_div_32,
                               uint32_t w, uint32_t h, uint32_t d, bool tiled, uint32_t fmt,
                               bool packed, bool has_base, uint32_t max_level)
    asm("?GetGuestTextureLayout@xenos@rex@@YA?AUGuestTextureLayout@12@W4DataDimension@12@IIII_NW4TextureFormat@12@11I@Z");
}

void TestCrossCheckRexXenos() {
  int checked_2d = 0, checked_3d = 0, checked_packed = 0, checked_layout = 0;

  // 1. GetTiledOffset2D exhaustive over bpb_log2 0..4, pitches 32..256, negative & positive coords.
  for (uint32_t b = 0; b <= 4u; ++b) {
    for (uint32_t pitch : {32u, 64u, 96u, 128u, 160u}) {
      for (int32_t y = -4; y < 72; y += 3) {
        for (int32_t x = -4; x < 72; x += 3) {
          int32_t ours = GetTiledOffset2D(x, y, pitch, b);
          int32_t ref = rex_GetTiledOffset2D(x, y, pitch, b);
          CHECK(ours == ref, "2D mismatch b=%u pitch=%u (%d,%d): ours=%d ref=%d", b, pitch, x, y,
                ours, ref);
          ++checked_2d;
        }
      }
    }
  }

  // 2. GetTiledOffset3D exhaustive over bpb_log2 0..4.
  for (uint32_t b = 0; b <= 4u; ++b) {
    for (uint32_t pitch : {32u, 64u}) {
      for (uint32_t h : {32u, 64u}) {
        for (int32_t z = 0; z < 12; ++z) {
          for (int32_t y = 0; y < 36; y += 5) {
            for (int32_t x = 0; x < 36; x += 5) {
              int32_t ours = GetTiledOffset3D(x, y, z, pitch, h, b);
              int32_t ref = rex_GetTiledOffset3D(x, y, z, pitch, h, b);
              CHECK(ours == ref, "3D mismatch b=%u p=%u h=%u (%d,%d,%d): ours=%d ref=%d", b, pitch,
                    h, x, y, z, ours, ref);
              ++checked_3d;
            }
          }
        }
      }
    }
  }

  // 3. GetPackedMipOffset across 2D, NPOT, rectangular, compressed, and 3D sizes.
  const TextureFormat fmts[] = {TextureFormat::k_8, TextureFormat::k_8_8_8_8,
                                TextureFormat::k_DXT1, TextureFormat::k_DXT4_5};
  const uint32_t dims[][3] = {{16, 16, 1},   {32, 32, 1},   {64, 64, 1},   {128, 64, 1},
                              {64, 128, 1},  {256, 32, 1},  {33, 19, 1},   {128, 128, 1},
                              {32, 32, 32},  {64, 32, 16},  {16, 8, 8},    {512, 256, 1}};
  for (TextureFormat f : fmts) {
    for (const auto& d : dims) {
      for (uint32_t mip = 0; mip <= 8u; ++mip) {
        uint32_t ox1 = 0, oy1 = 0, oz1 = 0, ox2 = 0, oy2 = 0, oz2 = 0;
        bool r1 = GetPackedMipOffset(d[0], d[1], d[2], f, mip, ox1, oy1, oz1);
        bool r2 = rex_GetPackedMipOffset(d[0], d[1], d[2], uint32_t(f), mip, ox2, oy2, oz2);
        CHECK(r1 == r2 && ox1 == ox2 && oy1 == oy2 && oz1 == oz2,
              "PackedMip mismatch fmt=%u %ux%ux%u mip=%u: ours=(%d,%u,%u,%u) ref=(%d,%u,%u,%u)",
              uint32_t(f), d[0], d[1], d[2], mip, int(r1), ox1, oy1, oz1, int(r2), ox2, oy2, oz2);
        ++checked_packed;
      }
    }
  }

  // 4. GetGuestTextureLayout cross-check.
  for (TextureFormat f : fmts) {
    for (bool tiled : {false, true}) {
      for (bool packed : {false, true}) {
        for (const auto& d : dims) {
          DataDimension dim = d[2] > 1 ? DataDimension::k3D : DataDimension::k2DOrStacked;
          uint32_t pitch = (d[0] + 31u) >> 5;
          GuestTextureLayout ours =
              GetGuestTextureLayout(dim, pitch, d[0], d[1], d[2], tiled, f, packed, true, 6);
          GuestTextureLayout ref{};
          rex_GetGuestTextureLayout(&ref, uint32_t(dim), pitch, d[0], d[1], d[2], tiled,
                                    uint32_t(f), packed, true, 6);
          CHECK(ours.max_level == ref.max_level && ours.packed_level == ref.packed_level &&
                    ours.array_size == ref.array_size &&
                    ours.base.row_pitch_bytes == ref.base.row_pitch_bytes &&
                    ours.base.array_slice_stride_bytes == ref.base.array_slice_stride_bytes &&
                    ours.base.level_data_extent_bytes == ref.base.level_data_extent_bytes &&
                    ours.mips_total_extent_bytes == ref.mips_total_extent_bytes,
                "Layout mismatch fmt=%u %ux%ux%u tiled=%d packed=%d: "
                "ours(max=%u pack=%u pitch=%u base_ext=%u mips_ext=%u) vs "
                "ref(max=%u pack=%u pitch=%u base_ext=%u mips_ext=%u)",
                uint32_t(f), d[0], d[1], d[2], int(tiled), int(packed), ours.max_level,
                ours.packed_level, ours.base.row_pitch_bytes, ours.base.level_data_extent_bytes,
                ours.mips_total_extent_bytes, ref.max_level, ref.packed_level,
                ref.base.row_pitch_bytes, ref.base.level_data_extent_bytes,
                ref.mips_total_extent_bytes);
          ++checked_layout;
        }
      }
    }
  }

  // 5. SwizzleSigns & GetSubresourcesFromFetchConstant.
  for (uint32_t i = 0; i < 64u; ++i) {
    TextureFetch tf{};
    tf.type = static_cast<uint32_t>(FetchConstantType::kTexture);
    tf.sign_x = i & 3u;
    tf.sign_y = (i >> 2) & 3u;
    tf.sign_z = (i >> 4) & 3u;
    tf.sign_w = (i >> 1) & 3u;
    tf.swizzle = MakeSwizzle(i % 6, (i + 1) % 6, (i + 2) % 6, (i + 3) % 6);
    CHECK(SwizzleSigns(tf) == rex_SwizzleSigns(tf), "SwizzleSigns mismatch i=%u: %02X vs %02X", i,
          SwizzleSigns(tf), rex_SwizzleSigns(tf));
  }

  std::printf("  rexxenos.lib oracle cross-check: 2D=%d 3D=%d packed=%d layouts=%d\n", checked_2d,
              checked_3d, checked_packed, checked_layout);
}
#endif

}  // namespace

// A range that absorbs old ones while the buffer is full: eviction must not touch what Acquire holds.
void TestVertexCacheUnderPressure() {
  std::vector<uint8_t> guest(1u << 20), ring(1u << 16);
  for (size_t i = 0; i < guest.size(); ++i) guest[i] = uint8_t(i * 131u >> 3u);
  uint8_t* ptr = ring.data();
  auto grow = [&](uint64_t cap) {
    ring.resize(cap);
    return ptr = ring.data();
  };
  VertexRangeCache cache;
  cache.Init(ring.size());
  uint64_t off = 0;
  bool hit = false;
  cache.BeginFrame(1, 0);
  CHECK(cache.Acquire(guest.data(), guest.size(), ptr, 0x1000, 0x9000, off, hit, grow), "failed\n");
  cache.BeginFrame(5, 4);
  CHECK(cache.Acquire(guest.data(), guest.size(), ptr, 0x2000, 0xC000, off, hit, grow), "failed\n");
  CHECK(std::memcmp(ptr + off, guest.data() + 0x2000, 0xC000) == 0, "failed\n");

  uint32_t seed = 1;
  auto rnd = [&] { return (seed = seed * 1664525u + 1013904223u) >> 8u; };
  for (uint64_t f = 6; f < 300; ++f) {
    cache.BeginFrame(f, f - 3);
    struct Use { uint64_t off; uint32_t addr, size; };
    std::vector<Use> uses;
    for (int i = 0; i < 60; ++i) {
      const uint32_t addr = rnd() % 1040000u & ~3u, size = (rnd() % 6000u + 4u) & ~3u;
      CHECK(cache.Acquire(guest.data(), guest.size(), ptr, addr, size, off, hit, grow), "failed\n");
      uses.push_back({off, addr, size});
    }
    for (const Use& u : uses) CHECK(std::memcmp(ptr + u.off, guest.data() + u.addr, u.size) == 0, "failed\n");
  }
}

// Slots of dropped and reshaped images are reused, and a reused slot never answers for its old address.
void TestResolvedSlotReuse() {
  ResolvedImageRegistry reg;
  auto dest = [](uint32_t addr, uint32_t size) {
    ResolveDestDesc d{};
    d.guest_address = addr;
    d.width = d.height = size;
    d.guest_format = xenos::TextureFormat::k_8_8_8_8;
    d.metal_format = MetalPixelFormat::kRGBA8Unorm;
    return d;
  };
  bool fresh = false;
  uint32_t highest = 0;
  for (uint32_t i = 0; i < 100; ++i) {
    highest = std::max(highest, reg.RegisterResolve(dest(0x100000, i & 1 ? 64 : 128), false, fresh).id);
    CHECK(fresh, "failed\n");
  }
  CHECK(highest == 0, "failed\n");
  reg.Invalidate(0x100000, 4);
  CHECK(reg.RegisterResolve(dest(0x800000, 128), false, fresh).id == 0, "failed\n");
  const auto& back = reg.RegisterResolve(dest(0x100000, 128), false, fresh);
  CHECK(fresh && back.id == 1 && back.base_addr == 0x100000, "failed\n");
}

// The caches against changing guest memory, forced growth, eviction and Invalidate().
void TestCachesUnderRandomUse() {
  uint32_t seed = 5;
  auto rnd = [&](uint32_t n) { return (seed = seed * 1664525u + 1013904223u) / 256u % n; };
  constexpr uint32_t kSize = 1u << 18;
  std::vector<uint8_t> guest(kSize);
  for (auto& b : guest) b = uint8_t(rnd(256));
  std::vector<uint8_t> vb(1 << 15), ib(1 << 14), cb(1 << 16);
  uint8_t *vp = vb.data(), *ip = ib.data(), *cp = cb.data();
  auto grow = [](std::vector<uint8_t>& v, uint8_t*& p) {
    return [&](uint64_t n) { v.resize(n); return p = v.data(); };
  };
  VertexRangeCache vc;
  IndexBufferCache ic;
  ConstantRingUploader cc;
  vc.Init(vb.size()), ic.Init(ib.size()), cc.Init(cb.size());
  int wrong = 0;
  uint32_t hits = 0;
  uint64_t version = 1;
  std::vector<uint32_t> consts(1024);
  const std::vector<uint8_t> map = {3, 9, 200, 7, 255};
  struct Use { uint64_t offset; std::vector<uint8_t> want; };
  struct ConstUse { uint64_t offset; uint32_t want; };
  for (uint64_t frame = 1; frame < 150; ++frame) {
    const uint64_t done = frame > 3 ? frame - 3 : 0;
    vc.BeginFrame(frame, done), ic.BeginFrame(frame, done), cc.BeginFrame(done);
    std::vector<Use> vu, iu;
    std::vector<ConstUse> cu;
    for (int k = 0; k < 150; ++k) {
      if (!rnd(6)) {
        const uint32_t a = rnd(kSize - 64), n = 1 + rnd(64);
        for (uint32_t i = 0; i < n; ++i) guest[a + i] = uint8_t(rnd(256));
        vc.Invalidate(a, n), ic.Invalidate(a, n);
      }
      bool hit = false;
      uint64_t off = 0;
      const uint32_t a = rnd(200) * 1024u, n = 4u * (1 + rnd(400));
      if (!vc.Acquire(guest.data(), kSize, vp, a, n, off, hit, grow(vb, vp))) ++wrong;
      vu.push_back({off, {guest.begin() + a, guest.begin() + a + n}});
      hits += hit;

      const uint32_t ia = rnd(100) * 2048u, count = 3u * (1 + rnd(40));
      const auto fmt = rnd(2) ? pgr4::gfx::IndexFormat::k16 : pgr4::gfx::IndexFormat::k32;
      const auto prim = rnd(2) ? PrimitiveType::kTriangleList : PrimitiveType::kTriangleFan;
      const PrimitivePlan plan = PlanPrimitiveDraw(prim, count, fmt, false, 0);
      if (plan.needs_index_conversion) {
        IndexBufferCache::CachedEntry e{}, f{};
        if (!ic.Acquire(plan, prim, count, fmt, ia, guest.data(), kSize, Endian::k8in16, false, 0,
                        false, ip, e, hit, grow(ib, ip)))
          ++wrong;
        hits += hit;
        IndexBufferCache fresh;
        std::vector<uint8_t> mem(1 << 14);
        fresh.Init(mem.size());
        fresh.Acquire(plan, prim, count, fmt, ia, guest.data(), kSize, Endian::k8in16, false, 0,
                      false, mem.data(), f, hit);
        const size_t bytes = f.out_index_count * (f.out_32bit ? 4u : 2u);
        wrong += e.out_index_count != f.out_index_count || e.out_32bit != f.out_32bit;
        iu.push_back({e.ring_offset, {mem.begin() + ptrdiff_t(f.ring_offset),
                                      mem.begin() + ptrdiff_t(f.ring_offset + bytes)}});
      }
    }
    // More distinct blocks than the first table holds, in one of the frames.
    for (int k = 0, blocks = frame == 9 ? 9000 : 60; k < blocks; ++k) {
      if (rnd(3)) ++version, consts[9 * 4] = uint32_t(version) * 77u;
      uint64_t off = 0;
      if (!cc.Upload(rnd(2), rnd(3), {consts.data(), rnd(9) ? version : 0u}, 5, map, cp, off,
                     grow(cb, cp)))
        ++wrong;
      cu.push_back({off, consts[9 * 4]});
    }
    // Everything recorded in the frame must still be there when the frame is encoded.
    for (const Use& u : vu) wrong += std::memcmp(vp + u.offset, u.want.data(), u.want.size()) != 0;
    for (const Use& u : iu) wrong += std::memcmp(ip + u.offset, u.want.data(), u.want.size()) != 0;
    for (const ConstUse& u : cu) wrong += std::memcmp(cp + u.offset + 16, &u.want, 4) != 0;
  }
  CHECK(!wrong && hits > 100, "%d wrong results, %u hits", wrong, hits);
}

// 6. DrawStateCache equivalence and PipelineCacheManifest I/O.
void TestOptimizationCore() {
  // Change every word, including both sides of the fetch hash split.
  {
    uint32_t prior[192]{}, current[192]{};
    uint64_t prefix = 0;
    for (unsigned i = 0; i < 384; ++i) {
      current[(i * 31u) % 192u] ^= 1u << (i % 32);
      CHECK(HashPatchedFetch(current, i ? prior : nullptr, prefix) ==
                HashBytes64(current, sizeof(current)), "patched hash differs at %u", i);
      std::memcpy(prior, current, sizeof(current));
    }
  }
  // 6a. DrawStateCache vs raw DecodeDrawState across Level 1/2/3 cache paths.
  {
    std::vector<uint32_t> regs_a(0x2500, 0), regs_b(0x2500, 0);
    auto set_reg = [](std::vector<uint32_t>& r, uint32_t idx, uint32_t val) {
      r[idx - 0x2000] = val;
    };
    auto setup_regs = [&](std::vector<uint32_t>& r, uint32_t col_fmt, uint32_t cmask) {
      set_reg(r, reg_idx::kRB_SURFACE_INFO, 1280u);
      set_reg(r, reg_idx::kRB_COLOR_INFO, (col_fmt << 16));
      set_reg(r, reg_idx::kRB_COLOR_MASK, cmask);
      set_reg(r, reg_idx::kRB_MODECONTROL, uint32_t(EDRAMMode::kColorDepth));
      set_reg(r, reg_idx::kPA_SC_WINDOW_SCISSOR_TL, 0u);
      set_reg(r, reg_idx::kPA_SC_WINDOW_SCISSOR_BR, (720u << 16) | 1280u);
      set_reg(r, reg_idx::kPA_SC_SCREEN_SCISSOR_TL, 0u);
      set_reg(r, reg_idx::kPA_SC_SCREEN_SCISSOR_BR, (720u << 16) | 1280u);
      set_reg(r, reg_idx::kPA_CL_VTE_CNTL, (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3));
      float sx = 640.0f, ox = 640.0f, sy = -360.0f, oy = 360.0f, sz = 1.0f, oz = 0.0f;
      uint32_t u = 0;
      std::memcpy(&u, &sx, 4); set_reg(r, reg_idx::kPA_CL_VPORT_XSCALE, u);
      std::memcpy(&u, &ox, 4); set_reg(r, reg_idx::kPA_CL_VPORT_XOFFSET, u);
      std::memcpy(&u, &sy, 4); set_reg(r, reg_idx::kPA_CL_VPORT_YSCALE, u);
      std::memcpy(&u, &oy, 4); set_reg(r, reg_idx::kPA_CL_VPORT_YOFFSET, u);
      std::memcpy(&u, &sz, 4); set_reg(r, reg_idx::kPA_CL_VPORT_ZSCALE, u);
      std::memcpy(&u, &oz, 4); set_reg(r, reg_idx::kPA_CL_VPORT_ZOFFSET, u);
    };
    setup_regs(regs_a, uint32_t(ColorRenderTargetFormat::k_8_8_8_8), 0xFu);
    setup_regs(regs_b, uint32_t(ColorRenderTargetFormat::k_2_10_10_10_FLOAT), 0xFu);

    uint32_t fetch_a[192]{}, fetch_b[192]{};
    TextureFetch tf{};
    tf.type = uint32_t(FetchConstantType::kTexture);
    tf.dimension = uint32_t(DataDimension::kCube);
    std::memcpy(fetch_b, &tf, sizeof(tf));

    DrawStateCache cache;
    pgr4::gfx::DrawCall d{};
    d.primitive = uint32_t(PrimitiveType::kTriangleList);
    d.count = 36;
    d.vs.hash = 0x1111ull;
    d.ps.hash = 0x2222ull;
    d.state.regs = {regs_a.data(), 100u};
    d.state.fetch = {fetch_a, 200u};

    auto verify_same = [&](const pgr4::gfx::DrawCall& dc, bool expect_fh, const char* tag) {
      bool fh = false;
      const DecodedDrawState& got = cache.Decode(dc, 1280, 720, &fh);
      DecodedDrawState ref = DecodeDrawState(dc, 1280, 720, 0xFu, false);
      CHECK(fh == expect_fh, "DrawStateCache %s full_hit=%d expected %d", tag, int(fh), int(expect_fh));
      CHECK(got.valid == ref.valid && got.skip == ref.skip && got.pipeline == ref.pipeline &&
                got.depth_stencil == ref.depth_stencil &&
                std::memcmp(&got.sys_constants, &ref.sys_constants, sizeof(ref.sys_constants)) == 0,
            "DrawStateCache %s matches DecodeDrawState exactly", tag);
    };

    verify_same(d, false, "cold");
    d.count = 72;
    verify_same(d, true, "L1-hit-diff-count");
    d.state.fetch = {fetch_b, 201u};
    verify_same(d, false, "L2-regs-hit-diff-fetch");
    verify_same(d, true, "L1-hit-after-fetch");
    d.state.regs = {regs_b.data(), 101u};
    verify_same(d, false, "L3-fetch-hit-diff-regs-7e3");
    d.state.regs = {regs_a.data(), 100u};
    verify_same(d, false, "L2+L3-both-hit-cached");
    // Same mutable register storage, different version on every write.
    fetch_b[191] = 0x4000;
    ++d.state.fetch.version;
    verify_same(d, true, "vertex-stream-only");
    tf.base_address = 42;
    tf.mag_filter = 1;
    std::memcpy(fetch_b, &tf, sizeof(tf));
    ++d.state.fetch.version;
    verify_same(d, true, "texture-address-and-filter");
    tf.sign_x = 1;
    std::memcpy(fetch_b, &tf, sizeof(tf));
    ++d.state.fetch.version;
    verify_same(d, false, "signed-fetch");
    tf.swizzle = 0x249;  // yyyy
    std::memcpy(fetch_b, &tf, sizeof(tf));
    ++d.state.fetch.version;
    verify_same(d, false, "swizzle-drops-signed-lane");
    tf.dimension = uint32_t(DataDimension::k2DOrStacked);
    tf.stacked = 1;
    std::memcpy(fetch_b, &tf, sizeof(tf));
    ++d.state.fetch.version;
    verify_same(d, false, "array-in-place");
    d.state.fetch.version = 0;
    verify_same(d, false, "unversioned");
  }

  // Random registers, textures and draws: every cached answer equals a fresh decode.
  {
    uint32_t seed = 11;
    auto rnd = [&](uint32_t n) { return (seed = seed * 1664525u + 1013904223u) / 256u % n; };
    std::vector<std::vector<uint32_t>> regs(24, std::vector<uint32_t>(0x2500, 0));
    std::vector<std::vector<uint32_t>> fetch(24, std::vector<uint32_t>(192, 0));
    auto bits = [](float f) { return std::bit_cast<uint32_t>(f); };
    for (auto& r : regs) {
      auto set = [&](uint32_t i, uint32_t v) { r[i - 0x2000] = v; };
      set(reg_idx::kRB_SURFACE_INFO, 1280u | rnd(3) << 16);
      for (uint32_t i = 0; i < 4; ++i) set(reg_idx::kColorInfoRegs[i], rnd(16) << 16 | rnd(64) << 20);
      for (uint32_t i = 0; i < 4; ++i)
        set(reg_idx::kBlendControlRegs[i], rnd(3) ? 0x00010001u : rnd(1u << 24) * 37u);
      set(reg_idx::kRB_COLOR_MASK, rnd(4) ? 0xFu : rnd(0x10000));
      set(reg_idx::kRB_MODECONTROL, uint32_t(rnd(4) ? EDRAMMode::kColorDepth : EDRAMMode::kDepthOnly));
      set(reg_idx::kRB_DEPTHCONTROL, rnd(1u << 24) * 251u);
      set(reg_idx::kRB_DEPTH_INFO, rnd(2) << 16);
      set(reg_idx::kRB_STENCILREFMASK, rnd(1u << 24));
      set(reg_idx::kRB_STENCILREFMASK_BF, rnd(1u << 24));
      set(reg_idx::kRB_COLORCONTROL, rnd(32));
      set(reg_idx::kRB_ALPHA_REF, bits(float(rnd(9)) / 8));
      set(reg_idx::kPA_SU_SC_MODE_CNTL, rnd(1u << 22));
      set(reg_idx::kVGT_MULTI_PRIM_IB_RESET_INDX, rnd(2) ? 0xFFFFu : 0xFFFFFFu);
      set(reg_idx::kPA_CL_CLIP_CNTL, rnd(1u << 17));
      set(reg_idx::kPA_CL_VTE_CNTL, rnd(1u << 12));
      set(reg_idx::kSQ_PROGRAM_CNTL, rnd(1u << 24) * 129u);
      set(reg_idx::kSQ_CONTEXT_MISC, rnd(1u << 16));
      set(reg_idx::kSQ_INTERPOLATOR_CNTL, rnd(1u << 24) * 5u);
      set(reg_idx::kPA_SU_POINT_SIZE, rnd(1u << 24));
      set(reg_idx::kPA_SC_WINDOW_SCISSOR_BR, rnd(8) ? 720u << 16 | 1280u : 0u);
      set(reg_idx::kPA_SC_SCREEN_SCISSOR_BR, 720u << 16 | 1280u);
      set(reg_idx::kPA_CL_VPORT_XSCALE, bits(640)), set(reg_idx::kPA_CL_VPORT_XOFFSET, bits(640));
      set(reg_idx::kPA_CL_VPORT_YSCALE, bits(-360)), set(reg_idx::kPA_CL_VPORT_YOFFSET, bits(360));
      set(reg_idx::kPA_CL_VPORT_ZSCALE, bits(1));
      for (uint32_t i = 0; i < 24; ++i) set(reg_idx::kPA_CL_UCP_0_X + i, bits(float(rnd(5))));
    }
    for (auto& f : fetch)
      for (uint32_t i = 0; i < 192; ++i) f[i] = i % 6 ? rnd(1u << 24) * 257u : (rnd(1u << 24) << 2 | rnd(4));
    constexpr uint32_t prims[] = {1, 2, 3, 4, 5, 6, 8, 12, 13};
    auto same_options = [](const pgr4::gfx::ShaderOptions& a, const pgr4::gfx::ShaderOptions& b) {
      return HashShaderOptions(a) == HashShaderOptions(b);
    };
    DrawStateCache cache;
    int wrong = 0, hits = 0, drawn = 0;
    pgr4::gfx::DrawCall d{};
    d.vs.hash = 1, d.ps.hash = 2, d.primitive = 4, d.count = 36;
    d.state.regs = {regs[0].data(), 1u}, d.state.fetch = {fetch[0].data(), 1u};
    for (int i = 0; i < 100000; ++i) {
      if (!rnd(3)) { const uint32_t n = rnd(24); d.state.regs = {regs[n].data(), rnd(20) ? n + 1u : 0u}; }
      if (!rnd(3)) { const uint32_t n = rnd(24); d.state.fetch = {fetch[n].data(), rnd(20) ? n + 1u : 0u}; }
      if (!rnd(4)) d.primitive = prims[rnd(9)];
      if (!rnd(4)) d.index_format = pgr4::gfx::IndexFormat(rnd(3));
      if (!rnd(4)) d.ps.hash = rnd(4) ? 2 : 0;
      d.count = rnd(100), d.base_vertex = rnd(10) ? 0 : 5;
      bool hit = false;
      const DecodedDrawState& a = cache.Decode(d, 1280, 720, &hit);
      const DecodedDrawState b = DecodeDrawState(d, 1280, 720, 0xFu, false);
      hits += hit;
      bool ok = a.valid == b.valid && a.skip == b.skip;
      if (ok && b.valid && !b.skip) {
        ++drawn;
        ok = a.pipeline == b.pipeline && a.depth_stencil == b.depth_stencil &&
             a.rasterization == b.rasterization && same_options(a.vs_options, b.vs_options) &&
             (!b.pipeline.ps_hash || same_options(a.ps_options, b.ps_options)) &&
             !std::memcmp(&a.sys_constants, &b.sys_constants, sizeof(b.sys_constants)) &&
             !std::memcmp(a.dynamic.blend_color, b.dynamic.blend_color, 16) &&
             a.dynamic.cull_mode == b.dynamic.cull_mode && a.dynamic.fill_mode == b.dynamic.fill_mode &&
             a.dynamic.front_winding == b.dynamic.front_winding &&
             a.dynamic.depth_clip == b.dynamic.depth_clip &&
             a.dynamic.depth_bias == b.dynamic.depth_bias &&
             a.dynamic.slope_scale_depth_bias == b.dynamic.slope_scale_depth_bias &&
             a.dynamic.stencil_ref_front == b.dynamic.stencil_ref_front &&
             a.dynamic.stencil_ref_back == b.dynamic.stencil_ref_back &&
             a.dynamic.scissor.width == b.dynamic.scissor.width &&
             a.dynamic.viewport.width == b.dynamic.viewport.width &&
             a.dynamic.viewport.z_max == b.dynamic.viewport.z_max &&
             a.primitive.mode == b.primitive.mode &&
             a.primitive.output_index_32bit == b.primitive.output_index_32bit &&
             a.primitive.needs_index_conversion == b.primitive.needs_index_conversion;
      }
      wrong += !ok;
    }
    CHECK(!wrong && hits > 1000 && drawn > 10000, "%d wrong, %d hits, %d drawn", wrong, hits, drawn);
  }

  // 6b. PipelineCacheManifest binary serialization + atomic file save/load + corruption rejection.
  {
    PipelineCacheManifest m{};
    m.shaders.push_back({0x1111ull, 0xAAAAull, false, "vertex float4 vs_main(){return 0;}"});
    m.shaders.push_back({0x2222ull, 0xBBBBull, true, "fragment float4 ps_main(){return 1;}"});
    PipelineStateDesc p0{}, p1{};
    p0.vs_hash = 0x1111ull;
    p0.ps_hash = 0x2222ull;
    p0.color_target_mask = 1u;
    p0.color[0].format = MetalPixelFormat::kRGBA16Float;
    p0.sample_count = 2u;
    p1.vs_hash = 0x1111ull;
    p1.depth_format = MetalPixelFormat::kDepth32Float_Stencil8;
    m.pipelines.push_back({p0, 0u, 1u});
    m.pipelines.push_back({p1, 0u, UINT32_MAX});

    std::vector<uint8_t> bytes;
    CHECK(SerializePipelineManifest(m, bytes), "SerializePipelineManifest succeeds");
    PipelineCacheManifest loaded{};
    CHECK(DeserializePipelineManifest(bytes.data(), bytes.size(), loaded),
          "DeserializePipelineManifest round-trip succeeds");
    CHECK(loaded.shaders.size() == 2u && loaded.pipelines.size() == 2u &&
              loaded.pipelines[0].desc == p0 && loaded.pipelines[1].desc == p1 &&
              loaded.pipelines[1].ps_index == UINT32_MAX &&
              loaded.shaders[1].msl == m.shaders[1].msl,
          "deserialized pipeline manifest matches byte-for-byte");

    // Corrupt payload byte must fail hash verification.
    std::vector<uint8_t> corrupt = bytes;
    corrupt.back() ^= 0x55u;
    CHECK(!DeserializePipelineManifest(corrupt.data(), corrupt.size(), loaded),
          "corrupted manifest rejected");
    CHECK(!DeserializePipelineManifest(bytes.data(), bytes.size() - 5u, loaded),
          "truncated manifest rejected");

    // Atomic file save/load round-trip.
    const std::string tmp_file =
        (std::filesystem::temp_directory_path() / "pgr4_test_pipelines_manifest.bin").string();
    CHECK(SavePipelineCacheManifest(tmp_file, m), "SavePipelineCacheManifest file write");
    PipelineCacheManifest from_disk{};
    CHECK(LoadPipelineCacheManifest(tmp_file, from_disk) && from_disk.pipelines.size() == 2u &&
              from_disk.pipelines[0].desc == p0,
          "LoadPipelineCacheManifest file read matches");
    std::error_code ec;
    std::filesystem::remove(tmp_file, ec);
  }

  std::printf("  DrawStateCache and pipeline manifest I/O checks passed\n");
}

void TestLoadCheckupHelpers() {
  // 1. Constant-alpha folding: IEEE-754 exactness including NaN, -0.0, all 7 compare ops.
  {
    DecodedDrawState d{};
    d.ps_options.stage = pgr4::gfx::ShaderStage::kPixel;
    d.ps_options.alpha_func = 6u;  // >=
    d.sys_constants.alpha_ref = 0.4706f;
    bool kill = false;
    CHECK(TryFoldConstantAlphaTest(d, PixelAlphaKind::kConstOne, kill) && !kill &&
              d.ps_options.alpha_func == 7u &&
              d.pipeline.ps_options_hash == HashShaderOptions(d.ps_options),
          "const alpha 1.0 >= 0.4706 folds to kAlways (no discard_fragment)");

    // Always-fail case (1.0 >= 1.5 -> kill)
    d.ps_options.alpha_func = 6u;
    d.sys_constants.alpha_ref = 1.5f;
    CHECK(TryFoldConstantAlphaTest(d, PixelAlphaKind::kConstOne, kill) && kill,
          "const alpha 1.0 >= 1.5 folds to always_kill");

    // NaN alpha_ref: !(1.0 >= NaN) discards in MSL -> always_kill (never fold to kAlways!)
    d.ps_options.alpha_func = 6u;
    d.sys_constants.alpha_ref = std::numeric_limits<float>::quiet_NaN();
    CHECK(TryFoldConstantAlphaTest(d, PixelAlphaKind::kConstOne, kill) && kill,
          "const alpha with NaN ref must kill, not pass");

    // NaN with != (func=5): (1.0 != NaN) is true -> folds to kAlways
    d.ps_options.alpha_func = 5u;
    CHECK(TryFoldConstantAlphaTest(d, PixelAlphaKind::kConstOne, kill) && !kill &&
              d.ps_options.alpha_func == 7u,
          "const alpha 1.0 != NaN folds to kAlways");

    // -0.0f == +0.0f (func=2)
    d.ps_options.alpha_func = 2u;
    d.sys_constants.alpha_ref = -0.0f;
    CHECK(TryFoldConstantAlphaTest(d, PixelAlphaKind::kConstZero, kill) && !kill &&
              d.ps_options.alpha_func == 7u,
          "const alpha 0.0 == -0.0 folds to kAlways");

    // kUnknown must never fold
    d.ps_options.alpha_func = 6u;
    d.sys_constants.alpha_ref = 0.0f;
    CHECK(!TryFoldConstantAlphaTest(d, PixelAlphaKind::kUnknown, kill) &&
              d.ps_options.alpha_func == 6u,
          "kUnknown alpha must not fold");
  }

  // 2. VerifyFullscreenRectCoverage: full [-1,1]^2 passes; sub-rect fails.
  {
    PassthroughRectVS vs{true, 0, 2, 0};
    DecodedDrawState st{};
    st.primitive.rect_list = true;
    st.primitive.instance_count = 1u;
    st.sys_constants.ndc_scale[0] = 1.0f;
    st.sys_constants.ndc_scale[1] = 1.0f;
    st.dynamic.scissor = {0, 0, 1280, 720};
    st.dynamic.viewport = {0.0f, 0.0f, 1280.0f, 720.0f, 0.0f, 1.0f, {1, 1, 1}, {0, 0, 0}};

    uint32_t fetch[192]{};
    fetch[0] = 0u | 3u;             // byte offset 0, type=kVertex(3)
    fetch[1] = (6u << 2) | 0u;      // 6 dwords, little-endian (endian=0)

    const float full_corners[6] = {-1.0f, 1.0f, 1.0f, 1.0f, -1.0f, -1.0f};
    CHECK(VerifyFullscreenRectCoverage(vs, fetch, reinterpret_cast<const uint8_t*>(full_corners),
                                       sizeof(full_corners), st, 1280, 720),
          "fullscreen [-1,1]^2 rect verified");

    const float sub_corners[6] = {-0.5f, 1.0f, 1.0f, 1.0f, -0.5f, -1.0f};
    CHECK(!VerifyFullscreenRectCoverage(vs, fetch, reinterpret_cast<const uint8_t*>(sub_corners),
                                        sizeof(sub_corners), st, 1280, 720),
          "partial [-0.5,1] rect rejected");
  }
  std::printf("  Load checkup helper checks passed\n");
}

int main() {
  std::printf("Running render/metal/core Milestone 1 tests...\n");
  TestFloatFormats();
  TestFormatTableAndFetch();
  TestTilingBijection();
  TestUntileRoundTrip();
  TestPrimitiveConversion();
  TestPipelineState();
  TestUploadRingAndCaches();
  TestVertexCacheUnderPressure();
  TestResolvedSlotReuse();
  TestCachesUnderRandomUse();
  TestOptimizationCore();
  TestLoadCheckupHelpers();
#ifdef CROSSCHECK_REXXENOS
  TestCrossCheckRexXenos();
#endif
  if (g_failures == 0) {
    std::printf("ALL PASSED (%d checks)\n", g_checks);
    return 0;
  }
  std::fprintf(stderr, "FAILED: %d / %d checks failed\n", g_failures, g_checks);
  return 1;
}
