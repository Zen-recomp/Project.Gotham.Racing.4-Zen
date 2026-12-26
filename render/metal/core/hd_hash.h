// The 64-bit content hash that names the entries of an HD texture pack: XXH3 (64 bits, seed 0, default
// secret) of the texture's base level as it lies in guest memory (tiled, big-endian), mixed with its size
// and format. XXH3 is written from the public xxHash specification; only its form for inputs of more
// than 240 bytes, as no smaller texture can be in a pack.
#pragma once

#include <cstddef>
#include <cstdint>

#include "texture_layout.h"

namespace pgr4::metal {

// 0 for size <= 240.
uint64_t Xxh3Long(const uint8_t* data, size_t size);

// `base`, `base_bytes`: GetGuestExtents()'s base range. 0 = has no name in a pack.
uint64_t HdTextureHash(const TextureKey& key, const uint8_t* base, size_t base_bytes);

// Whether the pack format can hold a replacement: a plain 2D or 3D texture that stays block compressed
// or 8_8_8_8 on the GPU.
bool HdEligible(const TextureKey& key);

// The two together, for TextureUntilePool::SetHash(). 0 also below 64 texels, which packs do not hold.
uint64_t HdContentHash(const TextureKey& key, const uint8_t* base, size_t base_bytes);

}  // namespace pgr4::metal
