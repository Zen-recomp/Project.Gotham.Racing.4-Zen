// Tests of the HD texture pack: hash, index, decoder, DDS. Runs without a pack; made data only.
//   test_hd_pack [rounds]   more rounds = longer fuzzing with damaged input
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <random>

#include "hd_hash.h"
#include "hd_pack.h"

using namespace pgr4::metal;
using Bytes = std::vector<uint8_t>;

namespace {

int g_checks = 0, g_failed = 0;
#define CHECK(x) \
  do { \
    ++g_checks; \
    if (!(x)) ++g_failed, std::printf("FAILED line %d: %s\n", __LINE__, #x); \
  } while (0)

template <class T>
void Put(Bytes& b, T v) {
  const size_t at = b.size();
  b.resize(at + sizeof v);
  std::memcpy(b.data() + at, &v, sizeof v);
}

// A plain encoder: every symbol has 9 bits, matches from a small search. Enough to reach each branch.
Bytes Encode(const Bytes& in) {
  Bytes out;
  size_t at = 0;
  while (at < in.size()) {
    for (int i = 0; i < 256; ++i) out.push_back(0x99);
    // Reserved places of the next 16-bit words, as the decoder reads two ahead.
    size_t place[2] = {out.size(), out.size() + 2};
    out.resize(out.size() + 4);
    uint32_t word = 0, used = 0;
    const auto bits = [&](uint32_t value, uint32_t n) {
      while (n--) {
        if (used == 16) {
          std::memcpy(&out[place[0]], &word, 2);
          place[0] = place[1], place[1] = out.size();
          out.resize(out.size() + 2);
          word = used = 0;
        }
        word = word << 1 | (value >> n & 1);
        ++used;
      }
    };
    const size_t end = std::min(in.size(), at + 65536);
    while (at < end) {
      size_t best = 0, distance = 0;
      for (size_t d : {1, 2, 3, 7, 8, 9, 64, 1000, 40000, 65535}) {
        if (d > at) break;
        size_t n = 0;
        while (at + n < in.size() && n < 200000 && in[at + n] == in[at + n - d]) ++n;
        if (n > best) best = n, distance = d;
      }
      if (best < 3) {
        bits(in[at++], 9);
        continue;
      }
      uint32_t log = 0;
      while (distance >> (log + 1)) ++log;
      const size_t length = best - 3;
      bits(256 + (log << 4) + uint32_t(std::min<size_t>(length, 15)), 9);
      if (length >= 15) {
        if (length - 15 < 255) out.push_back(uint8_t(length - 15));
        else if (length < 65536) out.push_back(255), Put(out, uint16_t(length));
        else out.push_back(255), Put(out, uint16_t(0)), Put(out, uint32_t(length));
      }
      bits(uint32_t(distance - (size_t(1) << log)), log);
      at += best;
    }
    if (used) word <<= 16 - used;
    std::memcpy(&out[place[0]], &word, 2);
  }
  return out;
}

Bytes Container(const Bytes& in, uint64_t chunk) {
  Bytes out;
  Put(out, 0xC0E5510Au), Put(out, uint16_t(24)), out.push_back(0), out.push_back(4);
  Put(out, uint64_t(in.size())), Put(out, chunk);
  for (size_t at = 0; at < in.size(); at += chunk) {
    const Bytes part(in.begin() + ptrdiff_t(at),
                     in.begin() + ptrdiff_t(std::min<size_t>(in.size(), at + chunk)));
    const Bytes packed = Encode(part);
    const Bytes& use = packed.size() < part.size() ? packed : part;
    Put(out, uint32_t(use.size()));
    out.insert(out.end(), use.begin(), use.end());
  }
  return out;
}

Bytes Dds(uint32_t w, uint32_t h, uint32_t depth, uint32_t mips, const char* fourcc, uint32_t bytes) {
  Bytes b(128 + bytes);
  const auto set = [&](size_t at, uint32_t v) { std::memcpy(&b[at], &v, 4); };
  std::memcpy(b.data(), "DDS ", 4);
  set(4, 124), set(12, h), set(16, w), set(24, depth), set(28, mips), set(76, 32), set(80, 4);
  std::memcpy(&b[84], fourcc, 4);
  if (depth > 1) set(112, 0x200000);
  return b;
}

}  // namespace

int main(int argc, char** argv) {
  const int rounds = argc > 1 ? std::atoi(argv[1]) : 3000;
  std::mt19937_64 random(1);

  // XXH3: values of the reference implementation for bytes 0, 1, 2, ... (i * 131 + 7).
  Bytes d(5000);
  for (size_t i = 0; i < d.size(); ++i) d[i] = uint8_t(i * 131 + 7);
  CHECK(Xxh3Long(d.data(), 240) == 0);
  CHECK(Xxh3Long(d.data(), 241) == 0x956CAE592C67279Eull);
  CHECK(Xxh3Long(d.data(), 1024) == 0x70BD377D9574F4BBull);
  CHECK(Xxh3Long(d.data(), 1025) == 0x66C4487C41E127A7ull);
  CHECK(Xxh3Long(d.data(), 5000) == 0xE4007929540F095Cull);

  std::vector<Bytes> samples;
  for (size_t size : {1u, 300u, 65536u, 65537u, 200000u, 400000u}) {
    Bytes zero(size), noise(size), mixed(size);
    for (auto& x : noise) x = uint8_t(random());
    for (size_t i = 0; i < size; ++i)
      mixed[i] = i > 1000 && random() % 100 ? mixed[i - 1000] : uint8_t(random());
    samples.insert(samples.end(), {zero, noise, mixed});
  }
  for (const Bytes& s : samples) {
    const Bytes e = Encode(s);
    Bytes o(s.size());
    CHECK(XpressHuffDecode(e.data(), e.size(), o.data(), o.size()) && o == s);
    const Bytes c = Container(s, 150000);
    std::fill(o.begin(), o.end(), uint8_t(1));
    CHECK(CompressionApiDecode(c.data(), c.size(), o.data(), o.size()) && o == s);
    CHECK(!CompressionApiDecode(c.data(), c.size() - 1, o.data(), o.size()) || s.size() > 60000 ||
          c.size() < s.size());
  }

  HdImage image;
  CHECK(ParseHdDds(Dds(64, 32, 1, 7, "DXT1", 1384).data(), 128 + 1384, &image));
  CHECK(image.levels.size() == 7 && image.data_bytes == 1384 && image.block_bytes == 8);
  CHECK(!ParseHdDds(Dds(64, 32, 1, 7, "DXT1", 1383).data(), 128 + 1383, &image));
  CHECK(!ParseHdDds(Dds(64, 32, 1, 8, "DXT1", 4000).data(), 4128, &image));
  CHECK(!ParseHdDds(Dds(1u << 31, 1u << 31, 1, 1, "DXT1", 64).data(), 192, &image));
  CHECK(ParseHdDds(Dds(64, 64, 4, 1, "DXT5", 16384).data(), 128 + 16384, &image) && image.volume);
  TextureKey key;
  key.base_page = 1, key.width = 32, key.height = 16, key.depth_or_array_size = 1;
  key.format = xenos::TextureFormat::k_DXT1;
  ParseHdDds(Dds(128, 64, 1, 1, "DXT1", 4096).data(), 128 + 4096, &image);
  CHECK(HdExtraLevels(image, key) == 2);
  key.width = 64, key.height = 32;
  CHECK(HdExtraLevels(image, key) == 1);
  key.height = 64;
  CHECK(HdExtraLevels(image, key) == -1);
  key.width = 256, key.height = 128;
  CHECK(HdExtraLevels(image, key) == -1);
  key.width = 32, key.height = 16, key.format = xenos::TextureFormat::k_DXT4_5;
  CHECK(HdExtraLevels(image, key) == -1);

  // A pack: one stored, one packed, one beyond the end, one normal map.
  const char* path = "test_hd_pack.tmp";
  const Bytes dds = Dds(64, 32, 1, 7, "DXT1", 1384), packed = Container(dds, 1u << 20);
  Bytes pack;
  pack.insert(pack.end(), {'P', 'G', 'R', '4', 'H', 'D', 'P', '1'});
  Put(pack, 4u), Put(pack, 0u);
  const auto entry = [&](uint64_t hash, uint64_t at, size_t csize, uint32_t kind, uint32_t algorithm) {
    Put(pack, hash), Put(pack, at), Put(pack, uint32_t(csize)), Put(pack, uint32_t(dds.size()));
    Put(pack, kind), Put(pack, algorithm);
  };
  entry(9, 144, dds.size(), 0, 0), entry(5, 144 + dds.size(), packed.size(), 0, 4);
  entry(7, 145 + dds.size(), packed.size(), 0, 4), entry(5, 144, dds.size(), 1, 0);
  pack.insert(pack.end(), dds.begin(), dds.end());
  pack.insert(pack.end(), packed.begin(), packed.end());
  const auto write = [&](const Bytes& b) {
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(b.data()), std::streamsize(b.size()));
  };
  write(pack);
  {
    HdPack p;
    Bytes scratch, o(dds.size());
    CHECK(p.Open(path) && p.Count() == 2 && p.Rejected() == 1 && !p.Find(7) && !p.Find(0));
    CHECK(p.Find(9) && p.Read(*p.Find(9), o.data(), scratch) && o == dds);
    std::fill(o.begin(), o.end(), uint8_t(0));
    CHECK(p.Find(5) && p.Read(*p.Find(5), o.data(), scratch) && o == dds);
    CHECK(!p.Open("no such file"));
  }

  // Damaged input: any answer is fine, memory errors are not (run with -fsanitize=address,undefined).
  int accepted = 0;
  for (int i = 0; i < rounds; ++i) {
    const Bytes& s = samples[random() % samples.size()];
    Bytes c = random() % 2 ? Container(s, 150000) : Encode(s);
    for (uint64_t k = random() % 20; k-- > 0;) c[random() % c.size()] = uint8_t(random());
    if (random() % 3 == 0) c.resize(random() % c.size());
    c.shrink_to_fit();
    Bytes o(random() % 4 ? s.size() : random() % 100000);
    accepted += CompressionApiDecode(c.data(), c.size(), o.data(), o.size());
    accepted += XpressHuffDecode(c.data(), c.size(), o.data(), o.size());
    Bytes h = dds;
    for (uint64_t k = random() % 6; k-- > 0;) h[random() % 148] = uint8_t(random());
    if (random() % 2) std::memcpy(&h[84], "DX10", 4);
    h.resize(random() % 4 ? h.size() : random() % h.size());
    if (ParseHdDds(h.data(), h.size(), &image))
      CHECK(image.data_offset + image.data_bytes <= h.size() && !image.levels.empty());
    if (i % 20 == 0) {
      Bytes q = pack;
      for (uint64_t k = random() % 6; k-- > 0;) q[random() % 160] = uint8_t(random());
      if (random() % 2) q.resize(random() % q.size());
      write(q);
      HdPack p;
      Bytes scratch;
      if (p.Open(path)) {
        for (const HdPackEntry& e : p.Entries()) {
          Bytes f(e.size);
          p.Read(e, f.data(), scratch);
        }
      }
    }
  }
  std::remove(path);
  std::printf("%d damaged inputs, %d decoded anyway\n", rounds, accepted);
  std::printf(g_failed ? "%d of %d checks FAILED\n" : "hd pack: all passed\n", g_failed, g_checks);
  return g_failed != 0;
}
