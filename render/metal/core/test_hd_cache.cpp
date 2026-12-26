// Tests of HdTextureCache with made packs and a stand-in for the GPU: what is shown when, the upload
// limit, the memory budget, switching, damaged entries, leaks.
#include "hd_cache.h"

#include <chrono>
#include <cstring>
#include <fstream>
#include <random>

#include "hd_hash.h"
#include "hd_shader.h"
#include "texture_staging.h"

using namespace pgr4::metal;
using Bytes = std::vector<uint8_t>;

namespace {

int g_checks = 0, g_failed = 0;
#define CHECK(x) \
  do { \
    ++g_checks; \
    if (!(x)) ++g_failed, std::printf("FAILED line %d: %s\n", __LINE__, #x); \
  } while (0)

std::atomic<int> g_live{0};             // GPU objects
std::atomic<uint64_t> g_staging{0}, g_staging_peak{0};

struct FakeBuffer {
  Bytes data;
  explicit FakeBuffer(size_t n) : data(n) {
    ++g_live;
    const uint64_t now = g_staging += n;
    uint64_t peak = g_staging_peak;
    while (now > peak && !g_staging_peak.compare_exchange_weak(peak, now)) {}
  }
  ~FakeBuffer() { --g_live, g_staging -= data.size(); }
};
struct FakeTexture {
  HdImage image;
  uint32_t first;
  bool is_signed;
  std::vector<Bytes> levels;
  FakeTexture(const HdImage& i, uint32_t f, bool s) : image(i), first(f), is_signed(s) {
    ++g_live;
    for (size_t l = f; l < i.levels.size(); ++l) levels.emplace_back(size_t(i.levels[l].bytes()));
  }
  ~FakeTexture() { --g_live; }
};

HdTextureCache::Host FakeHost() {
  HdTextureCache::Host h;
  h.staging = [](size_t n, uint8_t** p) -> std::shared_ptr<void> {
    auto b = std::make_shared<FakeBuffer>(n);
    *p = b->data.data();
    return b;
  };
  h.texture = [](const HdImage& i, uint32_t f, bool s) -> std::shared_ptr<void> {
    return std::make_shared<FakeTexture>(i, f, s);
  };
  return h;
}

struct Made {
  uint64_t hash;
  TextureKey key;
  Bytes dds;
  uint32_t header;
};

uint8_t Texel(uint64_t hash, size_t i) { return uint8_t((hash * 0x9E3779B97F4A7C15ull >> 32) + i * 31 + (i >> 9)); }

// An image `scale` times the size of the game's w x h texture with all its levels.
Made Make(uint64_t hash, uint32_t w, uint32_t h, uint32_t scale, uint32_t depth = 1, bool rgba = false) {
  Made m{hash, {}, {}, rgba ? 148u : 128u};
  m.key.base_page = 1, m.key.width = w, m.key.height = h, m.key.depth_or_array_size = depth;
  m.key.format = rgba ? xenos::TextureFormat::k_8_8_8_8 : xenos::TextureFormat::k_DXT1;
  if (depth > 1) m.key.dimension = xenos::DataDimension::k3D;
  uint32_t mips = 1;
  while (std::max(w, h) * scale >> mips) ++mips;
  size_t bytes = 0;
  for (uint32_t i = 0; i < mips; ++i) {
    const uint32_t lw = std::max(w * scale >> i, 1u), lh = std::max(h * scale >> i, 1u);
    bytes += size_t(rgba ? lw * lh * 4 : (lw + 3) / 4 * ((lh + 3) / 4) * 8) * std::max(depth >> i, 1u);
  }
  m.dds.resize(m.header + bytes);
  const auto set = [&](size_t at, uint32_t v) { std::memcpy(&m.dds[at], &v, 4); };
  std::memcpy(m.dds.data(), "DDS ", 4);
  set(4, 124), set(12, h * scale), set(16, w * scale), set(24, depth), set(28, mips), set(76, 32), set(80, 4);
  std::memcpy(&m.dds[84], rgba ? "DX10" : "DXT1", 4);
  if (rgba) set(128, 28), set(140, 1);
  if (depth > 1) set(112, 0x200000);
  for (size_t i = 0; i < bytes; ++i) m.dds[m.header + i] = Texel(hash, i);
  return m;
}

const char* kPath = "test_hd_cache.tmp";

void Write(const std::vector<Made>& made, uint64_t damaged = 0) {
  std::ofstream f(kPath, std::ios::binary);
  const auto put = [&](const auto& v) { f.write(reinterpret_cast<const char*>(&v), sizeof v); };
  f.write("PGR4HDP1", 8), put(uint32_t(made.size())), put(0u);
  uint64_t at = 16 + 32 * made.size();
  for (const Made& m : made) {
    const uint32_t size = uint32_t(m.dds.size());
    put(m.hash), put(at), put(size), put(size), put(0u), put(0u);
    at += size;
  }
  for (const Made& m : made) {
    Bytes b = m.dds;
    if (m.hash == damaged) b[0] = 'X';
    f.write(reinterpret_cast<const char*>(b.data()), std::streamsize(b.size()));
  }
}

struct Rig {
  HdTextureCache cache;
  uint64_t frame = 0, most_in_a_frame = 0;
  explicit Rig(uint64_t budget = 1ull << 30, uint64_t waiting = 64ull << 20) {
    CHECK(cache.Open(kPath, FakeHost(), {budget, waiting, 2}));
  }
  void Frame(bool on = true, uint64_t limit = 1ull << 20) {
    cache.BeginFrame(++frame, on);
    uint64_t sum = 0;
    cache.Upload(limit, [&](const HdTextureCache::Copy& c) {
      auto& t = *static_cast<FakeTexture*>(c.texture);
      const auto& b = *static_cast<FakeBuffer*>(c.staging);
      const HdLevel& l = t.image.levels[t.first + c.level];
      const uint32_t texels = t.image.format == MetalPixelFormat::kRGBA8Unorm ? 1 : 4;
      CHECK(c.offset % t.image.block_bytes == 0 && c.y % texels == 0 && c.width == l.width);
      CHECK(c.y + c.height <= l.height && (c.height % texels == 0 || c.y + c.height == l.height));
      CHECK(c.offset + c.bytes <= b.data.size());
      std::memcpy(&t.levels[c.level][(size_t(c.z) * l.rows + c.y / texels) * l.row_bytes],
                  &b.data[c.offset], c.bytes);
      sum += c.bytes;
    });
    most_in_a_frame = std::max(most_in_a_frame, sum);
  }
  HdTextureCache::Ready Use(const Made& m, bool is_signed = false) {
    return cache.Use(m.hash, is_signed, m.key);
  }
  // Frames until all of `made` are shown, or `tries` frames.
  bool Wait(const std::vector<Made>& made, int tries = 5000) {
    for (int i = 0; i < tries; ++i) {
      Frame();
      size_t n = 0;
      for (const Made& m : made) n += Use(m).texture != nullptr;
      if (n == made.size()) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
  }
  bool Same(const Made& m) {
    const auto r = Use(m);
    if (!r.texture) return false;
    const auto& t = *static_cast<FakeTexture*>(r.texture);
    size_t at = 0;
    for (uint32_t l = 0; l < t.first; ++l) at += size_t(t.image.levels[l].bytes());
    for (const Bytes& level : t.levels)
      for (uint8_t v : level)
        if (v != Texel(m.hash, at++)) return false;
    return at == m.dds.size() - m.header;
  }
};

void Shaders() {
  CHECK(FixedSizeTextures("texture2d<float> tex0 [[texture(0)]]; float4 f=tex0.sample(smp0,q.xy,bias(0.f));") == 0);
  CHECK(FixedSizeTextures("tex1.sample(smp1,q.xy,level(lod));tex11.sample(smp11,q.xy,gradient2d(a,b));") == 2);
  CHECK(FixedSizeTextures("float3{float(tex12.get_width()),1.f}; level(tex3)") == 1u << 12);
  SamplerStateDesc d;
  d.min_filter = MetalFilter::kLinear, d.mip_filter = MetalMipFilter::kLinear, d.lod_max = 6;
  SamplerStateDesc e = d;
  AdjustSamplerForHd(e, 0);
  CHECK(e == d);
  AdjustSamplerForHd(e, 2);
  CHECK(e.lod_min == 0 && e.lod_max == 8);
  d.lod_min = 1, e = d;
  AdjustSamplerForHd(e, 2);
  CHECK(e.lod_min == 3 && e.lod_max == 8);
  d.mip_filter = MetalMipFilter::kNotMipmapped, d.lod_min = 0, e = d;
  AdjustSamplerForHd(e, 2);
  CHECK(e.mip_filter == MetalMipFilter::kLinear && e.lod_max == 2);
  d.min_filter = MetalFilter::kNearest, e = d;
  AdjustSamplerForHd(e, 2);
  CHECK(e == d);
}

void Basic() {
  std::vector<Made> made = {Make(11, 256, 256, 4), Make(12, 64, 128, 4), Make(13, 64, 64, 4, 16),
                            Make(14, 100, 64, 3, 1, true), Make(15, 512, 512, 4)};
  Write(made);
  Rig rig;
  rig.Frame();
  CHECK(!rig.Use(made[0]).texture);  // the original first
  CHECK(!rig.cache.Has(99) && !rig.cache.Has(0) && rig.cache.Has(11));
  CHECK(!rig.cache.Use(99, false, made[0].key).texture);
  CHECK(rig.Wait(made));
  for (const Made& m : made) CHECK(rig.Same(m) && rig.Use(m).extra_levels == 2);
  CHECK(rig.most_in_a_frame <= (1u << 20) + 8192);
  // Signed ones are separate textures.
  for (int i = 0; i < 3000 && !rig.Use(made[0], true).texture; ++i)
    rig.Frame(), std::this_thread::sleep_for(std::chrono::milliseconds(1));
  CHECK(rig.Use(made[0], true).texture && rig.Use(made[0], true).texture != rig.Use(made[0]).texture);
  CHECK(rig.cache.GetStats().ready == 6 && g_live == 6);
  // Off: everything is freed, nothing is shown; on: it comes back.
  rig.Frame(false);
  CHECK(!rig.Use(made[0]).texture && g_live == 0 && rig.cache.GetStats().bytes == 0);
  CHECK(rig.Wait(made) && rig.Same(made[4]));
}

// Switched off while textures are being loaded: nothing may stay in memory.
void SwitchWhileLoading() {
  std::vector<Made> made;
  for (uint64_t i = 1; i <= 12; ++i) made.push_back(Make(i, 256, 256, 4));
  Write(made);
  Rig rig;
  for (int round = 0; round < 10; ++round) {
    rig.Frame();
    for (const Made& m : made) rig.Use(m);
    std::this_thread::sleep_for(std::chrono::microseconds(100 * round));
    bool empty = false;
    for (int i = 0; i < 300 && !empty; ++i) {
      rig.Frame(false);
      empty = i > 3 && g_live == 0;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(empty && g_staging == 0);
  }
  CHECK(rig.Wait(made));
}

void Contents() {
  HdContents c;
  c.Uploaded(5, 1);
  CHECK(c.Settled(1));
  for (uint64_t f = 2; f < 50; ++f) c.Uploaded(5, f);  // a neighbour in the same page was written
  CHECK(c.Settled(50));
  c.Uploaded(6, 100);
  CHECK(c.Settled(100));  // once: another texture took the place
  for (uint64_t f = 101; f < 140; ++f) {
    c.Uploaded(5 + f % 2, f);
    CHECK(f < 103 || !c.Settled(f));
  }
  CHECK(!c.Settled(168) && c.Settled(169));
  c.Uploaded(9, 300);
  CHECK(c.Settled(300));
}

void Budget() {
  std::vector<Made> made;
  for (uint64_t i = 1; i <= 12; ++i) made.push_back(Make(i, 128, 128, 4));  // 175 KB each
  Write(made);
  const uint64_t one = made[0].dds.size();
  Rig rig(one * 4 + one / 2);
  CHECK(rig.Wait({made.begin(), made.begin() + 4}));
  // In use: the next two fit without their finest level only, the others not at all.
  for (int i = 0; i < 300; ++i) {
    rig.Frame();
    for (const Made& m : made) rig.Use(m);
    std::this_thread::sleep_for(std::chrono::microseconds(300));
    CHECK(rig.cache.GetStats().bytes <= one * 4 + one / 2);
  }
  CHECK(rig.Use(made[0]).texture && rig.cache.GetStats().evicted == 0);
  CHECK(rig.cache.GetStats().reduced >= 1 && rig.cache.GetStats().refused >= 1);
  for (const Made& m : made) {
    const auto r = rig.Use(m);
    if (r.texture) CHECK(rig.Same(m) && r.extra_levels == (static_cast<FakeTexture*>(r.texture)->first ? 1u : 2u));
  }
  // Another place: the old ones leave.
  for (uint64_t i = 0; i < 2 * kHdIdleFrames; ++i) rig.Frame();
  CHECK(rig.Wait({made.begin() + 8, made.end()}, 2000));
  CHECK(rig.cache.GetStats().evicted >= 3 && rig.cache.GetStats().bytes <= one * 4 + one / 2);
}

void Damage() {
  std::vector<Made> made = {Make(1, 64, 64, 4), Make(2, 64, 64, 4), Make(3, 64, 64, 4)};
  made[1].key.width = 128;  // the game's texture has another shape
  Write(made, 3);
  Rig rig;
  CHECK(rig.Wait({made[0]}));
  for (int i = 0; i < 200; ++i) {
    rig.Frame();
    CHECK(!rig.Use(made[1]).texture && !rig.Use(made[2]).texture);
    std::this_thread::sleep_for(std::chrono::microseconds(200));
  }
  CHECK(rig.cache.GetStats().failed == 2 && rig.Same(made[0]));
}

void Stress() {
  std::vector<Made> made;
  uint64_t sum = 0;
  for (uint64_t i = 1; i <= 40; ++i) made.push_back(Make(i, 64u << i % 3, 64, 4)), sum += made.back().dds.size();
  Write(made);
  std::mt19937 random(3);
  g_staging_peak = 0;
  for (int round = 0; round < 4; ++round) {
    Rig rig(sum / 2, 300000);
    bool on = true;
    for (int i = 0; i < 1500; ++i) {
      if (random() % 100 == 0) on = !on;
      rig.Frame(on, 1 + random() % 200000);
      for (int k = 0; k < 6; ++k) {
        const Made& m = made[(random() % 12 + size_t(i) / 60) % made.size()];
        const auto r = rig.Use(m);
        CHECK(on || !r.texture);
        if (r.texture && random() % 16 == 0) CHECK(rig.Same(m));
      }
      if (i % 8 == 0) std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    CHECK(rig.cache.GetStats().bytes <= sum / 2);
  }
  CHECK(g_live == 0 && g_staging == 0);
  CHECK(g_staging_peak <= 300000 + 200000);
}

// The hash a texture gets while it is prepared, and what it costs there.
void Hashing() {
  std::vector<uint8_t> memory(32u << 20), slab(64u << 20);
  std::mt19937 random(5);
  for (size_t i = 0; i < memory.size(); i += 4) {
    const uint32_t v = random();
    std::memcpy(&memory[i], &v, 4);
  }
  std::vector<TextureUploadSpec> jobs;
  uint64_t at = 0;
  for (uint32_t i = 0; i < 60; ++i) {
    TextureUploadSpec s;
    s.key.base_page = 1 + i * 128, s.key.width = s.key.height = i % 3 ? 512 : 1024;
    s.key.depth_or_array_size = 1, s.key.pitch = s.key.width / 32, s.key.tiled = true;
    s.key.endianness = xenos::Endian::k8in16;
    s.key.format = i % 2 ? xenos::TextureFormat::k_DXT1 : xenos::TextureFormat::k_DXT4_5;
    s.layout = GetGuestLayout(s.key);
    GetGuestExtents(s.key, s.layout, &s.base_bytes, &s.mips_bytes);
    s.staging_bytes = GetHostFootprints(s.key, 256, 256, &s.subresources);
    s.staging_offset = at, at += (s.staging_bytes + 255) & ~255ull;
    jobs.push_back(std::move(s));
  }
  const pgr4::gfx::GuestMemory guest{memory.data(), memory.size()};
  TextureUntilePool pool;
  pool.Init(4);
  double best[2] = {1e9, 1e9};
  for (int i = 0; i < 40; ++i) {
    pool.SetHash(i % 2 ? HdContentHash : nullptr);
    const auto t = std::chrono::steady_clock::now();
    pool.Execute(guest, jobs, {slab.data()});
    best[i % 2] = std::min(best[i % 2], std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count());
    if (i % 2 == 0) CHECK(jobs[0].content_hash == (i ? jobs[0].content_hash : 0));
  }
  for (const auto& j : jobs)
    CHECK(j.content_hash && j.content_hash == HdTextureHash(j.key, &memory[size_t(j.key.base_page) << 12], j.base_bytes));
  std::printf("60 textures, %.1f MB: prepared in %.2f ms, with hashes %.2f ms\n", double(at) / 1048576, best[0], best[1]);
}

}  // namespace

int main() {
  Shaders();
  Basic();
  SwitchWhileLoading();
  Contents();
  Budget();
  Damage();
  Stress();
  Hashing();
  std::remove(kPath);
  std::printf(g_failed ? "%d of %d checks FAILED\n" : "hd cache: all passed\n", g_failed, g_checks);
  return g_failed != 0;
}
