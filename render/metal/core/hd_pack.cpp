#include "hd_pack.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>

namespace pgr4::metal {
namespace {

constexpr uint32_t kMaxEntries = 1u << 20;
constexpr uint32_t kMaxFileBytes = 256u << 20;  // 8192 x 8192 with 8 bits a texel and its levels is 85 MB
// Made for shaders this renderer does not have: the rain drops, scratches and frost on the cars. With the
// game's own shaders the game's own textures stay.
constexpr uint64_t kForOtherShaders[] = {0x320A02826343FE4Bull, 0xA8F8B1ADE995A485ull,
                                         0xBBF69F56E74D0D9Full};
constexpr uint32_t kStored = 0, kXpressHuff = 4;

template <class T>
T Get(const uint8_t* p) {
  T v;
  std::memcpy(&v, p, sizeof v);
  return v;
}

bool Fail(std::string* error, const char* text) {
  if (error) *error = text;
  return false;
}

// Canonical Huffman codes of up to 15 bits: a table for the first 11 bits, limits for longer codes.
struct HuffmanTable {
  static constexpr uint32_t kFast = 11, kMax = 15, kSymbols = 512;
  uint16_t fast[1u << kFast];     // symbol << 4 | length, 0 = a longer code or none
  uint32_t limit[kMax + 1];       // first 15-bit value beyond the codes of this length
  int32_t base[kMax + 1];         // index into `sorted` = (value >> (15 - length)) + base
  uint16_t sorted[kSymbols];

  bool Build(const uint8_t* packed) {
    uint32_t count[16] = {};
    uint8_t length[kSymbols];
    for (uint32_t i = 0; i < kSymbols; ++i) {
      length[i] = (packed[i / 2] >> (i % 2 * 4)) & 15;
      ++count[length[i]];
    }
    uint32_t code = 0, index = 0, next[16];
    for (uint32_t n = 1; n <= kMax; ++n) {
      code <<= 1;
      base[n] = int32_t(index) - int32_t(code);
      next[n] = index;
      index += count[n];
      code += count[n];
      if (code > (1u << n)) return false;
      limit[n] = code << (kMax - n);
    }
    if (!index) return false;
    for (uint32_t i = 0; i < kSymbols; ++i)
      if (length[i]) sorted[next[length[i]]++] = uint16_t(i);
    // Codes in order fill the table from its start.
    uint32_t at = 0, symbol = 0;
    for (uint32_t n = 1; n <= kFast; ++n) {
      for (uint32_t k = 0; k < count[n]; ++k) {
        const uint16_t value = uint16_t(sorted[symbol++] << 4 | n);
        for (uint32_t r = 0; r < 1u << (kFast - n); ++r) fast[at++] = value;
      }
    }
    std::memset(fast + at, 0, sizeof(uint16_t) * ((1u << kFast) - at));
    return true;
  }

  // `bits`: the next 15 bits. Returns symbol << 4 | length, 0 = no such code.
  uint32_t Find(uint32_t bits) const {
    if (const uint32_t f = fast[bits >> (kMax - kFast)]) return f;
    for (uint32_t n = kFast + 1; n <= kMax; ++n)
      if (bits < limit[n]) return uint32_t(sorted[int32_t(bits >> (kMax - n)) + base[n]]) << 4 | n;
    return 0;
  }
};

}  // namespace

bool XpressHuffDecode(const uint8_t* in, size_t in_size, uint8_t* out, size_t out_size) {
  const uint8_t* const in_end = in + in_size;
  size_t at = 0;
  HuffmanTable table;
  while (at < out_size) {
    // Every 64 KB of output have their own codes.
    if (in_end - in < 260 || !table.Build(in)) return false;
    in += 256;
    uint32_t bits = uint32_t(Get<uint16_t>(in)) << 16 | Get<uint16_t>(in + 2);
    in += 4;
    int spare = 16;  // valid bits in `bits` beyond the 16 that must always be there
    const auto take = [&](uint32_t n) {
      bits <<= n;
      spare -= int(n);
      if (spare < 0) {
        // The stream's last words may be missing: zeros, the length of the output ends the loop.
        if (in_end - in >= 2) bits |= uint32_t(Get<uint16_t>(in)) << -spare, in += 2;
        spare += 16;
      }
    };
    const size_t block_end = std::min(out_size, at + 65536);
    while (at < block_end) {
      const uint32_t found = table.Find(bits >> 17);
      if (!found) return false;
      take(found & 15);
      const uint32_t symbol = found >> 4;
      if (symbol < 256) {
        out[at++] = uint8_t(symbol);
        continue;
      }
      size_t length = symbol & 15;
      const uint32_t distance_bits = (symbol - 256) >> 4;
      if (length == 15) {
        if (in == in_end) return false;
        length = *in++;
        if (length == 255) {
          if (in_end - in < 2) return false;
          length = Get<uint16_t>(in), in += 2;
          if (!length) {
            if (in_end - in < 4) return false;
            length = Get<uint32_t>(in), in += 4;
          }
          if (length < 15) return false;
          length -= 15;
        }
        length += 15;
      }
      length += 3;
      size_t distance = size_t(1) << distance_bits;
      if (distance_bits) {
        distance += bits >> (32 - distance_bits);
        take(distance_bits);
      }
      if (distance > at || length > out_size - at) return false;
      uint8_t* to = out + at;
      const uint8_t* from = to - distance;
      at += length;
      if (distance >= 8 && out_size - at >= 8) {
        for (size_t i = 0; i < length; i += 8) std::memcpy(to + i, from + i, 8);
      } else {
        for (size_t i = 0; i < length; ++i) to[i] = from[i];
      }
    }
  }
  return true;
}

bool CompressionApiDecode(const uint8_t* in, size_t in_size, uint8_t* out, size_t out_size) {
  // u32 magic, u16 header size, u8 checksum, u8 algorithm, u64 size, u64 chunk size; then per chunk its
  // packed u32 size and data. A chunk that did not shrink is stored.
  if (in_size < 24 || Get<uint32_t>(in) != 0xC0E5510Au || Get<uint16_t>(in + 4) != 24 ||
      in[7] != kXpressHuff || Get<uint64_t>(in + 8) != out_size)
    return false;
  const uint64_t chunk = Get<uint64_t>(in + 16);
  if (!chunk) return false;
  size_t from = 24, at = 0;
  while (at < out_size) {
    if (in_size - from < 4) return false;
    const size_t packed = Get<uint32_t>(in + from);
    from += 4;
    const size_t size = size_t(std::min<uint64_t>(chunk, out_size - at));
    if (packed > in_size - from || packed > size) return false;
    if (packed == size) {
      std::memcpy(out + at, in + from, size);
    } else if (!XpressHuffDecode(in + from, packed, out + at, size)) {
      return false;
    }
    from += packed, at += size;
  }
  return true;
}

bool HdPack::Open(const std::string& path, std::string* error) {
  entries_.clear();
  rejected_ = 0;
  path_ = path;
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  if (!file) return Fail(error, "cannot be opened");
  const uint64_t file_size = uint64_t(std::streamoff(file.tellg()));
  uint8_t head[16];
  file.seekg(0);
  if (file_size < sizeof head || !file.read(reinterpret_cast<char*>(head), sizeof head) ||
      std::memcmp(head, "PGR4HDP1", 8))
    return Fail(error, "is not an HD texture pack");
  const uint32_t count = Get<uint32_t>(head + 8);
  const uint64_t data = 16 + uint64_t(count) * 32;
  if (count > kMaxEntries || data > file_size) return Fail(error, "has a damaged index");
  std::vector<uint8_t> index(size_t(count) * 32);
  if (!file.read(reinterpret_cast<char*>(index.data()), std::streamsize(index.size())))
    return Fail(error, "has a damaged index");
  entries_.reserve(count);
  for (uint32_t i = 0; i < count; ++i) {
    const uint8_t* p = index.data() + size_t(i) * 32;
    if (Get<uint32_t>(p + 24) != 0) continue;  // a normal map or the list of areas
    const HdPackEntry e{Get<uint64_t>(p), Get<uint64_t>(p + 8), Get<uint32_t>(p + 16),
                        Get<uint32_t>(p + 20), Get<uint32_t>(p + 28)};
    if (std::find(std::begin(kForOtherShaders), std::end(kForOtherShaders), e.hash) !=
        std::end(kForOtherShaders))
      continue;
    const bool good = e.hash && e.offset >= data && e.offset <= file_size &&
                      e.packed <= file_size - e.offset && e.packed && e.size >= 128 &&
                      e.size <= kMaxFileBytes &&
                      (e.algorithm == kStored ? e.packed == e.size
                                              : e.algorithm == kXpressHuff && e.packed < e.size);
    if (good) entries_.push_back(e);
    else ++rejected_;
  }
  std::sort(entries_.begin(), entries_.end(),
            [](const HdPackEntry& a, const HdPackEntry& b) { return a.hash < b.hash; });
  return true;
}

const HdPackEntry* HdPack::Find(uint64_t hash) const {
  const auto it = std::lower_bound(entries_.begin(), entries_.end(), hash,
                                   [](const HdPackEntry& e, uint64_t h) { return e.hash < h; });
  return it != entries_.end() && it->hash == hash ? &*it : nullptr;
}

bool HdPack::Read(const HdPackEntry& entry, uint8_t* out, std::vector<uint8_t>& scratch,
                  std::string* error) const {
  std::ifstream file(path_, std::ios::binary);
  if (!file || !file.seekg(std::streamoff(entry.offset))) return Fail(error, "cannot be read");
  if (entry.algorithm == kStored) {
    return file.read(reinterpret_cast<char*>(out), entry.size) ? true
                                                               : Fail(error, "cannot be read");
  }
  scratch.resize(entry.packed);
  if (!file.read(reinterpret_cast<char*>(scratch.data()), entry.packed))
    return Fail(error, "cannot be read");
  return CompressionApiDecode(scratch.data(), scratch.size(), out, entry.size)
             ? true
             : Fail(error, "is damaged");
}

bool ParseHdDds(const uint8_t* file, size_t size, HdImage* out, std::string* error) {
  using F = MetalPixelFormat;
  *out = {};
  if (size < 128 || std::memcmp(file, "DDS ", 4) || Get<uint32_t>(file + 4) != 124)
    return Fail(error, "is not a DDS file");
  const auto u32 = [&](size_t at) { return Get<uint32_t>(file + at); };
  const auto code = [](const char (&s)[5]) { return Get<uint32_t>(reinterpret_cast<const uint8_t*>(s)); };
  const uint32_t height = u32(12), width = u32(16), mips = std::max(u32(28), 1u);
  const uint32_t caps2 = u32(112), pixel_flags = u32(80), fourcc = u32(84);
  out->volume = (caps2 & 0x200000u) && u32(24) > 1;
  const uint32_t depth = out->volume ? u32(24) : 1;
  out->data_offset = 128;
  if (caps2 & 0xFE00u) return Fail(error, "is a cube map");
  if (pixel_flags & 4) {
    if (fourcc == code("DXT1")) out->format = F::kBC1_RGBA;
    else if (fourcc == code("DXT2") || fourcc == code("DXT3")) out->format = F::kBC2_RGBA;
    else if (fourcc == code("DXT4") || fourcc == code("DXT5")) out->format = F::kBC3_RGBA;
    else if (fourcc == code("ATI1") || fourcc == code("BC4U")) out->format = F::kBC4_RUnorm;
    else if (fourcc == code("ATI2") || fourcc == code("BC5U")) out->format = F::kBC5_RGUnorm;
    else if (fourcc == code("DX10")) {
      if (size < 148) return Fail(error, "is cut short");
      if (u32(140) > 1) return Fail(error, "is an array");
      out->data_offset = 148;
      switch (u32(128)) {  // DXGI_FORMAT: typeless, unorm or sRGB
        case 70: case 71: case 72: out->format = F::kBC1_RGBA; break;
        case 73: case 74: case 75: out->format = F::kBC2_RGBA; break;
        case 76: case 77: case 78: out->format = F::kBC3_RGBA; break;
        case 79: case 80: out->format = F::kBC4_RUnorm; break;
        case 82: case 83: out->format = F::kBC5_RGUnorm; break;
        case 27: case 28: case 29: out->format = F::kRGBA8Unorm; break;
        case 87: case 90: case 91: out->format = F::kRGBA8Unorm, out->swap_red_blue = true; break;
        default: break;
      }
    }
  } else if ((pixel_flags & 0x40) && u32(88) == 32 && u32(96) == 0xFF00) {
    if (u32(92) == 0xFF && u32(100) == 0xFF0000) out->format = F::kRGBA8Unorm;
    else if (u32(92) == 0xFF0000 && u32(100) == 0xFF)
      out->format = F::kRGBA8Unorm, out->swap_red_blue = true;
  }
  if (out->format == F::kInvalid) return Fail(error, "has an unknown pixel format");
  // The limits of a Metal texture.
  const uint32_t largest = std::max({width, height, depth});
  if (!width || !height || largest > (out->volume ? 2048u : 16384u) || mips > 15 ||
      !(largest >> (mips - 1)))
    return Fail(error, "has an impossible size");
  const bool blocks = out->format != F::kRGBA8Unorm;
  out->block_bytes = !blocks ? 4
                     : out->format == F::kBC1_RGBA || out->format == F::kBC4_RUnorm ? 8 : 16;
  for (uint32_t m = 0; m < mips; ++m) {
    HdLevel l;
    l.width = std::max(width >> m, 1u);
    l.height = std::max(height >> m, 1u);
    l.depth = std::max(depth >> m, 1u);
    l.rows = blocks ? (l.height + 3) / 4 : l.height;
    l.row_bytes = (blocks ? (l.width + 3) / 4 : l.width) * out->block_bytes;
    l.offset = out->data_bytes;
    out->data_bytes += l.bytes();
    out->levels.push_back(l);
  }
  if (out->data_bytes > size - out->data_offset) return Fail(error, "is cut short");
  return true;
}

int HdExtraLevels(const HdImage& image, const TextureKey& key) {
  const MetalHostFormat* host = GetMetalHostFormat(key.format);
  if (!host || host->unorm != image.format || image.levels.empty() || !key.width || !key.height)
    return -1;
  if (image.volume != key.is_3d()) return -1;
  const HdLevel& top = image.levels[0];
  if (top.width < key.width || top.height < key.height || top.depth < key.depth() ||
      uint64_t(top.width) * key.height != uint64_t(top.height) * key.width)
    return -1;
  // The nearest level: 3 times the size counts as 2 levels.
  int extra = 0;
  while (extra < 14 && uint64_t(top.width) * 5 >= (uint64_t(key.width) << extra) * 7) ++extra;
  return extra;
}

}  // namespace pgr4::metal
