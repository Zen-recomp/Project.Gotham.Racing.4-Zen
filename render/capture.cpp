#include "capture.h"

#include <bit>
#include <cstdio>
#include <cstring>
#include <map>

namespace pgr4::gfx {

bool FrameCapture::Load(const std::string& path, std::string* error) {
  auto fail = [&](const std::string& what) {
    if (error) *error = path + ": " + what;
    return false;
  };
  blobs_.clear(), calls_.clear(), reference_ = {};
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return fail("cannot open");
  std::vector<uint8_t> file;
  uint8_t buffer[1 << 16];
  for (size_t n; (n = std::fread(buffer, 1, sizeof(buffer), f)) > 0;)
    file.insert(file.end(), buffer, buffer + n);
  std::fclose(f);
  if (file.size() < 8 || std::memcmp(file.data(), kCaptureMagic, 8)) return fail("not a capture");

  for (size_t at = 8; at < file.size();) {
    uint32_t head[2];
    if (file.size() - at < 8) return fail("truncated record");
    std::memcpy(head, &file[at], 8), at += 8;
    if (file.size() - at < head[1]) return fail("truncated record");
    const uint8_t* p = file.data() + at;
    const size_t size = head[1];
    at += size;
    if (head[0] == kTagBlob) {
      if (size < 8) return fail("bad blob");
      uint64_t hash;
      std::memcpy(&hash, p, 8);
      blobs_[hash].assign(p + 8, p + size);
    } else if (head[0] == kTagReference) {
      if (size < 8) return fail("bad reference picture");
      std::memcpy(&reference_.width, p, 4), std::memcpy(&reference_.height, p + 4, 4);
      reference_.rgba.assign(p + 8, p + size);
      if (reference_.rgba.size() != size_t(reference_.width) * reference_.height * 4)
        return fail("bad reference picture size");
    } else if (head[0] == kTagCall) {
      uint32_t h[4];
      uint64_t b[7];
      if (size < sizeof(h) + sizeof(b)) return fail("bad call");
      std::memcpy(h, p, sizeof(h)), std::memcpy(b, p + sizeof(h), sizeof(b));
      if (size != sizeof(h) + sizeof(b) + uint64_t(h[1]) * 4 + uint64_t(h[2]) * 16)
        return fail("bad call size");
      std::vector<uint32_t> args(h[1]);
      std::memcpy(args.data(), p + sizeof(h) + sizeof(b), args.size() * 4);
      CapturedCall c;
      c.kind = CapturedCall::Kind(h[0]);
      c.ranges.resize(h[2]);
      std::memcpy(c.ranges.data(), p + sizeof(h) + sizeof(b) + args.size() * 4, c.ranges.size() * 16);

      auto words = [&](uint64_t hash) {
        const auto it = blobs_.find(hash);
        return it == blobs_.end() ? nullptr
                                  : reinterpret_cast<const uint32_t*>(it->second.data());
      };
      GuestState s;
      ConstantBlock* const blocks[5] = {&s.regs, &s.vs_float, &s.ps_float, &s.bool_loop, &s.fetch};
      for (int i = 0; i < 5; ++i) {
        // The content hash is as good a version as any: same version = same contents.
        *blocks[i] = {words(b[i]), b[i]};
        if (b[i] && !blocks[i]->data) return fail("missing constants");
      }
      auto shader = [&](uint64_t hash) {
        ShaderRef r;
        if (const uint32_t* w = words(hash)) r = {hash, w, uint32_t(blobs_[hash].size() / 4)};
        return r;
      };
      size_t n = 0;
      auto u = [&] { return n < args.size() ? args[n++] : (++n, 0u); };
      auto i = [&] { return int32_t(u()); };
      auto flt = [&] { return std::bit_cast<float>(u()); };
      if (c.kind == CapturedCall::kDraw) {
        DrawCall& d = c.draw;
        d.state = s, d.vs = shader(b[5]), d.ps = shader(b[6]);
        d.primitive = u(), d.count = u(), d.index_format = IndexFormat(u());
        d.index_address = u(), d.index_endian = u(), d.base_vertex = i();
      } else if (c.kind == CapturedCall::kClear) {
        ClearCall& d = c.clear;
        d.state = s, d.color_mask = u(), d.depth = u(), d.stencil = u();
        for (float& v : d.rgba) v = flt();
        d.depth_value = flt(), d.stencil_value = u();
        d.x = i(), d.y = i(), d.width = i(), d.height = i();
      } else if (c.kind == CapturedCall::kResolve) {
        ResolveCall& d = c.resolve;
        d.state = s, d.source = u(), d.sample_select = u(), d.exp_bias = i();
        d.src_x = i(), d.src_y = i(), d.width = i(), d.height = i(), d.dest_base = u();
        for (uint32_t& v : d.dest_fetch) v = u();
        d.dst_x = i(), d.dst_y = i(), d.dst_level = u(), d.dst_slice = u();
        d.clear_color = u(), d.clear_depth = u();
        for (float& v : d.rgba) v = flt();
        d.depth_value = flt(), d.stencil_value = u();
      } else if (c.kind == CapturedCall::kSwap) {
        for (uint32_t& v : c.swap.front_fetch) v = u();
        c.swap.width = u(), c.swap.height = u();
      } else {
        return fail("unknown call");
      }
      if (n != args.size()) return fail("argument count differs, made by another version");
      calls_.push_back(std::move(c));
    }
  }
  if (calls_.empty()) return fail("no calls");
  return true;
}

void FrameCapture::Replay(IBackend& backend, uint8_t* physical,
                          const std::function<bool(size_t, const CapturedCall&)>& before) const {
  // A range is written again only when its contents changed or something overlapping was written.
  constexpr uint32_t kGranule = 16;  // 64 KB
  std::vector<uint32_t> last_write((512u << 20) >> kGranule, 0);
  std::map<std::pair<uint32_t, uint32_t>, std::pair<uint64_t, uint32_t>> applied;
  uint32_t sequence = 0;
  for (size_t k = 0; k < calls_.size(); ++k) {
    const CapturedCall& c = calls_[k];
    for (const CapturedCall::Range& r : c.ranges) {
      const std::vector<uint8_t>* data = blob(r.blob);
      if (!data || data->size() != r.size || uint64_t(r.address) + r.size > (512u << 20) || !r.size)
        continue;
      auto& [hash, written] = applied[{r.address, r.size}];
      const uint32_t first = r.address >> kGranule, last = (r.address + r.size - 1) >> kGranule;
      bool current = hash == r.blob;
      for (uint32_t g = first; current && g <= last; ++g) current = last_write[g] <= written;
      if (current) continue;
      if (std::memcmp(physical + r.address, data->data(), r.size)) {
        std::memcpy(physical + r.address, data->data(), r.size);
        backend.Invalidate(r.address, r.size);
        ++sequence;
        for (uint32_t g = first; g <= last; ++g) last_write[g] = sequence;
      }
      hash = r.blob, written = sequence;
    }
    if (before && !before(k, c)) continue;
    switch (c.kind) {
      case CapturedCall::kDraw: backend.Draw(c.draw); break;
      case CapturedCall::kClear: backend.Clear(c.clear); break;
      case CapturedCall::kResolve: backend.Resolve(c.resolve); break;
      case CapturedCall::kSwap: backend.Swap(c.swap); break;
    }
  }
}

}  // namespace pgr4::gfx
