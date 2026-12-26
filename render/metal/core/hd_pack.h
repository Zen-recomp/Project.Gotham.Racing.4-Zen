// Reader of a player-supplied HD texture pack (textures_hd.pak). Portable C++20, no platform calls.
//
//   "PGR4HDP1", u32 entries, u32 0, then per entry: u64 name (HdTextureHash), u64 offset, u32 packed
//   size, u32 file size, u32 kind (0 = texture, others are ignored), u32 algorithm; then the data.
//   Everything little-endian. Each entry is a DDS file: stored (0), or packed by the Compression API of
//   Windows with XPRESS and Huffman codes (4). The packs in use have no other algorithm.
//
// The pack is untrusted: every size and offset is checked, a damaged entry fails alone.
// Decoder written from the public specification [MS-XCA], sections 2.1 and 2.2.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "texture_layout.h"

namespace pgr4::metal {

struct HdPackEntry {
  uint64_t hash = 0, offset = 0;
  uint32_t packed = 0, size = 0, algorithm = 0;
};

class HdPack {
 public:
  // Reads and checks the index. False: no pack, or not one (`error` says why).
  bool Open(const std::string& path, std::string* error = nullptr);
  // Null when the pack has no usable texture of that name. Any thread once open.
  const HdPackEntry* Find(uint64_t hash) const;
  // Writes the whole DDS file, entry.size bytes, to `out`. Any thread; `scratch` belongs to the caller.
  bool Read(const HdPackEntry& entry, uint8_t* out, std::vector<uint8_t>& scratch,
            std::string* error = nullptr) const;
  size_t Count() const { return entries_.size(); }
  // Entries that cannot be used: data beyond the end of the file, bad sizes, unknown algorithm.
  size_t Rejected() const { return rejected_; }
  const std::vector<HdPackEntry>& Entries() const { return entries_; }  // sorted by hash

 private:
  std::string path_;
  std::vector<HdPackEntry> entries_;
  size_t rejected_ = 0;
};

// One XPRESS Huffman stream ([MS-XCA] 2.2) of exactly `out_size` bytes when unpacked.
bool XpressHuffDecode(const uint8_t* in, size_t in_size, uint8_t* out, size_t out_size);

// The Compression API's buffer format around such streams.
bool CompressionApiDecode(const uint8_t* in, size_t in_size, uint8_t* out, size_t out_size);

struct HdLevel {
  uint32_t width = 0, height = 0, depth = 0;
  uint32_t rows = 0;       // of blocks, in one depth slice
  uint32_t row_bytes = 0;  // tightly packed
  uint64_t offset = 0;     // from the first level
  uint64_t bytes() const { return uint64_t(rows) * row_bytes * depth; }
};

struct HdImage {
  MetalPixelFormat format = MetalPixelFormat::kInvalid;  // unsigned: BC1..BC5 or RGBA8
  bool swap_red_blue = false;                            // the file holds BGRA
  bool volume = false;
  uint32_t block_bytes = 0;
  uint32_t data_offset = 0;                              // of the first level in the file
  uint64_t data_bytes = 0;
  std::vector<HdLevel> levels;
};

// Checks a DDS file against its size. 2D and volume textures only.
bool ParseHdDds(const uint8_t* file, size_t size, HdImage* out, std::string* error = nullptr);

// How many levels finer the image is than the game's texture (rounded), 0 = same size. -1 = it does not
// fit: another format, another shape, or smaller.
int HdExtraLevels(const HdImage& image, const TextureKey& key);

}  // namespace pgr4::metal
