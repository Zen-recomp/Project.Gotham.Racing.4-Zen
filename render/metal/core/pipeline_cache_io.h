// Only hashes, options and fixed-function state may enter the distributable list.
// The player's private file also holds the complete translation, never ucode.
#pragma once
#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../../shader/version.h"
#include "pipeline_state.h"

namespace pgr4::metal {
struct ShaderCacheKey {
  uint64_t ucode_hash = 0, options_hash = 0;
  bool operator==(const ShaderCacheKey&) const = default;
  uint64_t Hash() const {
    uint64_t h = ucode_hash ^ (options_hash * 0x9E3779B97F4A7C15ull);
    h ^= h >> 33;
    h *= 0xFF51AFD7ED558CCDull;
    return h ^ (h >> 33);
  }
};
struct ShaderCacheKeyHasher {
  size_t operator()(const ShaderCacheKey& k) const { return k.Hash(); }
};
struct PipelineStateDescHasher {
  size_t operator()(const PipelineStateDesc& d) const { return d.Hash(); }
};

struct SavedShaderEntry : gfx::ShaderResult {
  uint64_t ucode_hash = 0;
  gfx::ShaderOptions options{};
  ShaderCacheKey Key() const { return {ucode_hash, HashShaderOptions(options)}; }
  SavedShaderEntry() = default;
  SavedShaderEntry(uint64_t h, const gfx::ShaderOptions& o, const gfx::ShaderResult& r = {})
      : gfx::ShaderResult(r), ucode_hash(h), options(o) {}
  // Source-level compatibility for the portable manifest I/O test. The new
  // format always derives the option hash from the options themselves.
  SavedShaderEntry(uint64_t h, uint64_t, bool pixel, std::string source) : ucode_hash(h) {
    if (pixel) options.stage = gfx::ShaderStage::kPixel;
    msl = std::move(source);
    ok = true;
  }
};
struct SavedPipelineEntry {
  PipelineStateDesc desc{};
  uint32_t vs_index = UINT32_MAX, ps_index = UINT32_MAX;
};
struct PipelineCacheManifest {
  std::vector<SavedShaderEntry> shaders;
  std::vector<SavedPipelineEntry> pipelines;
};

namespace cache_io {
static_assert(std::endian::native == std::endian::little);
constexpr uint32_t kCache = 0x34524750, kList = 0x4c534750, kFormat = 2;
constexpr size_t kMaxFile = 256u << 20, kMaxEntries = 1u << 18;
struct Header {
  uint32_t magic, format, translator, shaders, pipelines, desc_bytes;
  uint64_t checksum;
};
static_assert(sizeof(Header) == 32 && sizeof(PipelineStateDesc) == 96);

struct Writer {
  std::vector<uint8_t>& out;
  bool Bytes(const void* data, size_t n) {
    if (n > kMaxFile - out.size()) return false;
    auto offset = out.size();
    out.resize(offset + n);
    if (n) std::memcpy(out.data() + offset, data, n);
    return true;
  }
  template <class T>
  bool Field(const T& v) {
    static_assert(std::is_trivially_copyable_v<T>);
    return Bytes(&v, sizeof(v));
  }
  bool Field(bool b) { return Field(uint8_t(b)); }
  template <class T>
  bool Array(const T& a, size_t limit) {
    return a.size() <= limit && Field(uint32_t(a.size())) &&
           Bytes(a.data(), a.size() * sizeof(a[0]));
  }
};
struct Reader {
  const uint8_t* data;
  size_t left;
  bool Bytes(void* dest, size_t n) {
    if (n > left) return false;
    if (n) std::memcpy(dest, data, n);
    data += n;
    left -= n;
    return true;
  }
  template <class T>
  bool Field(T& v) {
    static_assert(std::is_trivially_copyable_v<T>);
    return Bytes(&v, sizeof(v));
  }
  bool Field(bool& b) {
    uint8_t v;
    if (!Field(v) || v > 1) return false;
    b = v != 0;
    return true;
  }
  template <class T>
  bool Array(T& a, size_t limit) {
    uint32_t count;
    if (!Field(count) || count > limit || count > left / sizeof(a[0])) return false;
    a.resize(count);
    return Bytes(a.data(), count * sizeof(a[0]));
  }
};

// Never copy ShaderOptions padding or treat untrusted bytes as C++ bool.
template <class IO, class S>
bool Variant(IO& io, S& s) {
  auto& o = s.options;
  return io.Field(s.ucode_hash) && io.Field(o.stage) && io.Field(o.program_cntl) &&
         io.Field(o.interpolator_count) && io.Field(o.rect_list) && io.Field(o.point_sprite) &&
         io.Field(o.clip_planes) && io.Field(o.param_gen_pos) && io.Field(o.centroid_mask) &&
         io.Field(o.alpha_func) && io.Field(o.color_targets) && io.Field(o.float10_targets) &&
         io.Field(o.texture_kind) && io.Field(o.texture_signs);
}
template <class IO, class S>
bool Translation(IO& io, S& s) {
  static_assert(sizeof(gfx::TextureBinding) == 7);
  return io.Field(s.ok) && io.Array(s.error, 65536) && io.Array(s.msl, 16u << 20) &&
         io.Array(s.textures, 16) && io.Field(s.vertex_fetch_slots) && io.Field(s.color_exports) &&
         io.Field(s.writes_depth) && io.Field(s.kills) && io.Field(s.uses_memexport) &&
         io.Field(s.interpolators_used) && io.Field(s.float_constants) &&
         io.Array(s.float_constant_map, 256);
}
template <class IO, class M>
bool Records(IO& io, M& m, bool list) {
  for (auto& s : m.shaders)
    if (!Variant(io, s) || (!list && !Translation(io, s))) return false;
  for (auto& p : m.pipelines)
    if (!io.Field(p.desc) || !io.Field(p.vs_index) || !io.Field(p.ps_index)) return false;
  return true;
}
inline bool ValidState(const PipelineStateDesc& d) {
  if (!std::has_single_bit(d.sample_count) || d.sample_count > 8 || d.rasterization_enabled > 1 ||
      d.alpha_to_coverage > 1 || d.color_target_mask > 15 || d.rt_7e3_mask > 15)
    return false;
  for (auto byte : d.pad)
    if (byte) return false;
  for (auto fmt : {d.depth_format, d.stencil_format})
    if (fmt != MetalPixelFormat::kInvalid && fmt != MetalPixelFormat::kDepth32Float &&
        fmt != MetalPixelFormat::kDepth32Float_Stencil8)
      return false;
  for (auto& c : d.color) {
    if (c.format >= MetalPixelFormat::kBC1_RGBA || c.pad || c.write_mask > 15 ||
        c.blend_enable > 1 || c.is_7e3 > 1 || c.op_rgb > MetalBlendOp::kMax ||
        c.op_alpha > MetalBlendOp::kMax)
      return false;
    for (auto f : {c.src_rgb, c.dst_rgb, c.src_alpha, c.dst_alpha})
      if (f > MetalBlendFactor::kSrcAlphaSaturated) return false;
  }
  return true;
}
inline bool Valid(const PipelineCacheManifest& m, bool list, bool strict = true) {
  if (m.shaders.size() > kMaxEntries || m.pipelines.size() > kMaxEntries) return false;
  std::unordered_set<ShaderCacheKey, ShaderCacheKeyHasher> shaders;
  std::unordered_set<PipelineStateDesc, PipelineStateDescHasher> pipelines;
  for (auto& s : m.shaders) {
    auto& o = s.options;
    if (!s.ucode_hash || o.stage > gfx::ShaderStage::kPixel || o.interpolator_count > 16 ||
        (o.rect_list && o.point_sprite) || o.clip_planes > 63 ||
        (o.param_gen_pos >= 16 && o.param_gen_pos != 255) || o.alpha_func > 7 ||
        o.color_targets > 15 || o.float10_targets > 15 || !shaders.insert(s.Key()).second)
      return false;
    for (auto k : o.texture_kind)
      if (k > gfx::TextureKind::kCube) return false;
    if (list) continue;
    if (!s.ok || s.msl.empty() || s.uses_memexport || s.color_exports > 15 ||
        s.interpolators_used > 65535 || s.float_constants > 256 ||
        (s.float_constant_map.empty() ? (s.float_constants != 256 && s.float_constants != 0)
                                      : s.float_constant_map.size() != s.float_constants))
      return false;
    if (std::adjacent_find(s.float_constant_map.begin(), s.float_constant_map.end(),
                           std::greater_equal<uint8_t>{}) != s.float_constant_map.end())
      return false;
    size_t index = 0;
    for (auto& t : s.textures)
      if (t.fetch_slot >= 32 || t.metal_index != index++ || t.kind > gfx::TextureKind::kCube ||
          t.mag_filter > 3 || t.min_filter > 3 || t.mip_filter > 3 || t.aniso_filter > 7)
        return false;
  }
  auto matches = [&](uint32_t i, gfx::ShaderStage stage, uint64_t hash, uint64_t options) {
    if (i >= m.shaders.size()) return false;
    auto& s = m.shaders[i];
    return s.options.stage == stage && hash == s.ucode_hash &&
           ((!strict && !options) || options == HashShaderOptions(s.options));
  };
  for (auto& p : m.pipelines) {
    auto& d = p.desc;
    if (!ValidState(d) || !pipelines.insert(d).second ||
        !matches(p.vs_index, gfx::ShaderStage::kVertex, d.vs_hash, d.vs_options_hash) ||
        (p.ps_index == UINT32_MAX
             ? d.ps_hash || d.ps_options_hash
             : !matches(p.ps_index, gfx::ShaderStage::kPixel, d.ps_hash, d.ps_options_hash)))
      return false;
  }
  return true;
}
inline uint64_t Checksum(const Header& h, const uint8_t* data, size_t size) {
  return HashBytes64(data + sizeof(h), size - sizeof(h),
                     HashBytes64(&h, offsetof(Header, checksum)));
}
}  // namespace cache_io

inline bool SerializePipelineManifest(const PipelineCacheManifest& m, std::vector<uint8_t>& bytes,
                                      bool list = false) {
  using namespace cache_io;
  bytes.clear();
  if (!Valid(m, list, list)) return false;
  Header h{list ? kList : kCache,
           kFormat,
           list ? 0u : gfx::kTranslatorVersion,
           uint32_t(m.shaders.size()),
           uint32_t(m.pipelines.size()),
           sizeof(PipelineStateDesc),
           0};
  Writer w{bytes};
  if (!w.Field(h) || !Records(w, m, list)) {
    bytes.clear();
    return false;
  }
  h.checksum = Checksum(h, bytes.data(), bytes.size());
  std::memcpy(bytes.data(), &h, sizeof(h));
  return true;
}
inline bool DeserializePipelineManifest(const uint8_t* data, size_t size,
                                        PipelineCacheManifest& out, bool list = false) {
  using namespace cache_io;
  out = {};
  Header h{};
  Reader r{data, size};
  if (!data || size > kMaxFile || !r.Field(h) || h.magic != (list ? kList : kCache) ||
      h.format != kFormat || h.translator != (list ? 0u : gfx::kTranslatorVersion) ||
      h.desc_bytes != sizeof(PipelineStateDesc) || h.shaders > kMaxEntries ||
      h.pipelines > kMaxEntries || h.shaders * 90ull + h.pipelines * 104ull > r.left ||
      h.checksum != Checksum(h, data, size))
    return false;
  PipelineCacheManifest m;
  m.shaders.resize(h.shaders);
  m.pipelines.resize(h.pipelines);
  if (!Records(r, m, list) || r.left || !Valid(m, list, list)) return false;
  out = std::move(m);
  return true;
}
inline bool SavePipelineCacheManifest(const std::string& path, const PipelineCacheManifest& m,
                                      bool list = false) {
  std::vector<uint8_t> bytes;
  if (path.empty() || !SerializePipelineManifest(m, bytes, list)) return false;
  const auto tmp = path + ".tmp";
  std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
  if (!f) return false;
  f.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  f.close();
  std::error_code ec;
  // Same directory, one atomic replacement. Never remove a good destination.
  if (f) std::filesystem::rename(tmp, path, ec);
  if (f && !ec) return true;
  std::filesystem::remove(tmp, ec);
  return false;
}
inline bool LoadPipelineCacheManifest(const std::string& path, PipelineCacheManifest& out,
                                      bool list = false) {
  out = {};
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  if (!file) return false;
  const std::streamoff size = file.tellg();
  if (size < std::streamoff(sizeof(cache_io::Header)) || size > std::streamoff(cache_io::kMaxFile))
    return false;
  std::vector<uint8_t> bytes(static_cast<size_t>(size));
  file.seekg(0);
  return file.read(reinterpret_cast<char*>(bytes.data()), size) &&
         DeserializePipelineManifest(bytes.data(), bytes.size(), out, list);
}
}  // namespace pgr4::metal
