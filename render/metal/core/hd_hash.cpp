#include "hd_hash.h"

#include <cstring>

namespace pgr4::metal {
namespace {

constexpr uint8_t kSecret[192] = {
    0xb8, 0xfe, 0x6c, 0x39, 0x23, 0xa4, 0x4b, 0xbe, 0x7c, 0x01, 0x81, 0x2c, 0xf7, 0x21, 0xad, 0x1c,
    0xde, 0xd4, 0x6d, 0xe9, 0x83, 0x90, 0x97, 0xdb, 0x72, 0x40, 0xa4, 0xa4, 0xb7, 0xb3, 0x67, 0x1f,
    0xcb, 0x79, 0xe6, 0x4e, 0xcc, 0xc0, 0xe5, 0x78, 0x82, 0x5a, 0xd0, 0x7d, 0xcc, 0xff, 0x72, 0x21,
    0xb8, 0x08, 0x46, 0x74, 0xf7, 0x43, 0x24, 0x8e, 0xe0, 0x35, 0x90, 0xe6, 0x81, 0x3a, 0x26, 0x4c,
    0x3c, 0x28, 0x52, 0xbb, 0x91, 0xc3, 0x00, 0xcb, 0x88, 0xd0, 0x65, 0x8b, 0x1b, 0x53, 0x2e, 0xa3,
    0x71, 0x64, 0x48, 0x97, 0xa2, 0x0d, 0xf9, 0x4e, 0x38, 0x19, 0xef, 0x46, 0xa9, 0xde, 0xac, 0xd8,
    0xa8, 0xfa, 0x76, 0x3f, 0xe3, 0x9c, 0x34, 0x3f, 0xf9, 0xdc, 0xbb, 0xc7, 0xc7, 0x0b, 0x4f, 0x1d,
    0x8a, 0x51, 0xe0, 0x4b, 0xcd, 0xb4, 0x59, 0x31, 0xc8, 0x9f, 0x7e, 0xc9, 0xd9, 0x78, 0x73, 0x64,
    0xea, 0xc5, 0xac, 0x83, 0x34, 0xd3, 0xeb, 0xc3, 0xc5, 0x81, 0xa0, 0xff, 0xfa, 0x13, 0x63, 0xeb,
    0x17, 0x0d, 0xdd, 0x51, 0xb7, 0xf0, 0xda, 0x49, 0xd3, 0x16, 0x55, 0x26, 0x29, 0xd4, 0x68, 0x9e,
    0x2b, 0x16, 0xbe, 0x58, 0x7d, 0x47, 0xa1, 0xfc, 0x8f, 0xf8, 0xb8, 0xd1, 0x7a, 0xd0, 0x31, 0xce,
    0x45, 0xcb, 0x3a, 0x8f, 0x95, 0x16, 0x04, 0x28, 0xaf, 0xd7, 0xfb, 0xca, 0xbb, 0x4b, 0x40, 0x7e,
};
constexpr uint64_t kPrime32_1 = 0x9E3779B1u, kPrime32_2 = 0x85EBCA77u, kPrime32_3 = 0xC2B2AE3Du;
constexpr uint64_t kPrime64_1 = 0x9E3779B185EBCA87ull, kPrime64_2 = 0xC2B2AE3D27D4EB4Full,
                   kPrime64_3 = 0x165667B19E3779F9ull, kPrime64_4 = 0x85EBCA77C2B2AE63ull,
                   kPrime64_5 = 0x27D4EB2F165667C5ull;
constexpr size_t kStripe = 64, kStripesPerBlock = (sizeof(kSecret) - kStripe) / 8;

// The hosts this runs on (arm64, x86-64) are little-endian, as the specification's reads are.
inline uint64_t Read64(const uint8_t* p) {
  uint64_t v;
  std::memcpy(&v, p, 8);
  return v;
}

inline void Accumulate(uint64_t* __restrict acc, const uint8_t* __restrict in,
                       const uint8_t* __restrict secret) {
  uint64_t value[8], mixed[8];
  for (int i = 0; i < 8; ++i) value[i] = Read64(in + 8 * i);
  for (int i = 0; i < 8; ++i) mixed[i] = value[i] ^ Read64(secret + 8 * i);
  for (int i = 0; i < 8; ++i) acc[i] += value[i ^ 1];
  for (int i = 0; i < 8; ++i) acc[i] += (mixed[i] & 0xFFFFFFFFu) * (mixed[i] >> 32);
}

inline uint64_t MulFold(uint64_t a, uint64_t b) {
  const unsigned __int128 p = static_cast<unsigned __int128>(a) * b;
  return static_cast<uint64_t>(p) ^ static_cast<uint64_t>(p >> 64);
}

}  // namespace

uint64_t Xxh3Long(const uint8_t* data, size_t size) {
  if (!data || size <= 240) return 0;
  uint64_t acc[8] = {kPrime32_3, kPrime64_1, kPrime64_2, kPrime64_3,
                     kPrime64_4, kPrime32_2, kPrime64_5, kPrime32_1};
  constexpr size_t kBlock = kStripe * kStripesPerBlock;
  const size_t blocks = (size - 1) / kBlock;
  for (size_t b = 0; b < blocks; ++b) {
    for (size_t s = 0; s < kStripesPerBlock; ++s)
      Accumulate(acc, data + b * kBlock + s * kStripe, kSecret + 8 * s);
    for (int i = 0; i < 8; ++i) {
      acc[i] = (acc[i] ^ (acc[i] >> 47) ^ Read64(kSecret + sizeof(kSecret) - kStripe + 8 * i)) *
               kPrime32_1;
    }
  }
  const uint8_t* rest = data + blocks * kBlock;
  const size_t stripes = (size - 1 - blocks * kBlock) / kStripe;
  for (size_t s = 0; s < stripes; ++s) Accumulate(acc, rest + s * kStripe, kSecret + 8 * s);
  Accumulate(acc, data + size - kStripe, kSecret + sizeof(kSecret) - kStripe - 7);
  uint64_t h = uint64_t(size) * kPrime64_1;
  for (int i = 0; i < 4; ++i) {
    h += MulFold(acc[2 * i] ^ Read64(kSecret + 11 + 16 * i),
                 acc[2 * i + 1] ^ Read64(kSecret + 19 + 16 * i));
  }
  h ^= h >> 37;
  h *= 0x165667919E3779F9ull;
  return h ^ (h >> 32);
}

uint64_t HdTextureHash(const TextureKey& key, const uint8_t* base, size_t base_bytes) {
  const uint64_t h = Xxh3Long(base, base_bytes);
  return h ? h ^ (uint64_t(key.width) << 48 | uint64_t(key.height) << 32 |
                  uint64_t(static_cast<uint32_t>(key.format)) << 24)
           : 0;
}

bool HdEligible(const TextureKey& key) {
  if (!key.base_page || key.dimension == xenos::DataDimension::kCube) return false;
  if (!key.is_3d() && key.array_size() != 1) return false;
  const MetalHostFormat* host = GetMetalHostFormat(key.format);
  return host && host->conversion == TextureConversion::kCopy &&
         (host->block_compressed || host->unorm == MetalPixelFormat::kRGBA8Unorm);
}

uint64_t HdContentHash(const TextureKey& key, const uint8_t* base, size_t base_bytes) {
  if (key.width < 64 || key.height < 64 || !HdEligible(key)) return 0;
  return HdTextureHash(key, base, base_bytes);
}

}  // namespace pgr4::metal
