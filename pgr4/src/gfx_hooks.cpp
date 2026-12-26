// pgr4 - catches the game's Direct3D calls and turns them into the calls of render/frame_api.h.
//
// PGR4_CAPTURE_DIR=<dir>: follow the calls; when <dir>/want exists, record the next whole frame to
// <dir>/<text in want>.pgr4cap (render/capture.h). Off by default, then the hooks only forward.
// With the native renderer running (live.h) the same calls go to it instead.
// PGR4_GFX_VERIFY=1: compare the tracked registers with the device's shadow after every draw.
//
// The hook order and the decoding of clears, resolves and tiling follow pgr4-native
// (src/pgr4_d3d_trace.cpp, src/native/resolve.cpp, render_targets.cpp; MIT, Copyright (c) 2026 the
// pgr4-native authors; see LICENSES/pgr4-native-MIT.txt).

#include "generated/default/pgr4_funcs.h"

#include "../../render/capture.h"
#include "guest_state.h"
#include "live.h"
#include "vertex_layouts.h"

#include <rex/xenos/texture.h>
#include <rex/xenos/ucode.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

bool Pgr4ReadFrameBuffer(const u8* base, const u32 fetch[6], std::vector<u8>& rgba, u32& width,
                         u32& height);  // pgr4_hooks.cpp

namespace pgr4::gfx {
namespace {

namespace xenos = rex::xenos;
namespace ucode = rex::xenos::ucode;

constexpr uint32_t kPhysicalSize = 512u << 20;
const uint8_t* Physical(const uint8_t* base) { return HostPtr(base, 0xA0000000u); }

const char* CaptureDir() {
  static const char* dir = std::getenv("PGR4_CAPTURE_DIR");
  return dir && *dir ? dir : nullptr;
}
// PGR4_SHADER_LOG=<file>: for each shader the game draws with, how long it was known before.
const char* ShaderLog() {
  static const char* path = std::getenv("PGR4_SHADER_LOG");
  return path && *path ? path : nullptr;
}
bool Following() { return CaptureDir() || LiveRenderer() || ShaderLog(); }

// ---------------------------------------------------------------- recorder

class Recorder {
 public:
  bool Open(const std::string& path) {
    file_ = std::fopen(path.c_str(), "wb");
    if (!file_) return false;
    std::fwrite(kCaptureMagic, 1, 8, file_);
    blobs_.clear(), textures_.clear(), calls_ = 0, bytes_ = 0;
    return true;
  }
  bool active() const { return file_ != nullptr; }

  void Call(uint32_t kind, const uint64_t blobs[7], const std::vector<uint32_t>& args,
            const std::vector<CapturedCall::Range>& ranges) {
    const uint32_t head[2] = {kTagCall, uint32_t(16 + 56 + args.size() * 4 + ranges.size() * 16)};
    const uint32_t h[4] = {kind, uint32_t(args.size()), uint32_t(ranges.size()), 0};
    std::fwrite(head, 1, 8, file_), std::fwrite(h, 1, 16, file_), std::fwrite(blobs, 1, 56, file_);
    std::fwrite(args.data(), 4, args.size(), file_);
    std::fwrite(ranges.data(), 16, ranges.size(), file_);
    ++calls_;
  }
  uint64_t Blob(const void* data, size_t size) {
    const uint64_t hash = HashBytes(data, size);
    if (blobs_.insert(hash).second) {
      const uint32_t head[2] = {kTagBlob, uint32_t(8 + size)};
      std::fwrite(head, 1, 8, file_), std::fwrite(&hash, 1, 8, file_);
      std::fwrite(data, 1, size, file_);
      bytes_ += size;
    }
    return hash;
  }
  // Memory at a physical address. `once`: hashed only the first time in the frame (textures).
  void Memory(const uint8_t* base, uint32_t address, uint32_t size, bool once,
              std::vector<CapturedCall::Range>& out) {
    if (!size || address >= kPhysicalSize) return;
    size = std::min(size, kPhysicalSize - address);
    for (const CapturedCall::Range& r : out)
      if (r.address == address && r.size == size) return;
    uint64_t hash = 0;
    if (once) {
      uint64_t& known = textures_[(uint64_t(address) << 32) | size];
      if (!known) known = Blob(Physical(base) + address, size);
      hash = known;
    } else {
      hash = Blob(Physical(base) + address, size);
    }
    out.push_back({address, size, hash});
  }
  void Close(const CaptureImage& image) {
    const uint32_t head[4] = {kTagReference, uint32_t(8 + image.rgba.size()), image.width,
                              image.height};
    std::fwrite(head, 1, 16, file_), std::fwrite(image.rgba.data(), 1, image.rgba.size(), file_);
    const bool ok = !std::ferror(file_);
    std::fclose(file_), file_ = nullptr;
    std::fprintf(stderr, "PGR4 capture: %s, %u calls, %zu blobs, %.1f MB\n", ok ? "done" : "FAILED",
                 calls_, blobs_.size(), double(bytes_) / 1e6);
  }

 private:
  std::FILE* file_ = nullptr;
  std::unordered_set<uint64_t> blobs_;
  std::unordered_map<uint64_t, uint64_t> textures_;
  uint32_t calls_ = 0;
  uint64_t bytes_ = 0;
};

Recorder g_recorder;
std::string g_capture_name;
uint32_t g_command_buffers = 0;  // RunCommandBuffer calls while recording

// ---------------------------------------------------------------- what a draw reads

struct ShaderInputs {
  uint32_t vertex[3] = {};  // vertex fetch slots, 0..95
  uint32_t texture = 0;     // texture fetch slots, 0..31
};

// Walks the control flow of a shader (host-endian dwords) and collects its fetches.
ShaderInputs ScanShader(const uint32_t* words, uint32_t dwords) {
  ShaderInputs in;
  uint32_t end = dwords / 3;  // control flow ends where the first exec's instructions begin
  for (uint32_t i = 0; i < end; ++i) {
    ucode::ControlFlowInstruction pair[2];
    ucode::UnpackControlFlowInstructions(words + i * 3, pair);
    for (const ucode::ControlFlowInstruction& cf : pair) {
      if (!ucode::IsControlFlowOpcodeExec(cf.opcode_value)) continue;
      const uint32_t address = cf.exec.GetAddress(), count = cf.exec.GetCount();
      const uint32_t sequence = cf.exec.GetSequence();
      if (count) end = std::min(end, address);
      for (uint32_t k = 0; k < count && (address + k + 1) * 3 <= dwords; ++k) {
        if (!(sequence >> (k * 2) & 1)) continue;
        const uint32_t w = words[(address + k) * 3];
        const uint32_t op = w & 0x1F, group = (w >> 20) & 0x1F;
        if (op == uint32_t(ucode::FetchOpcode::kVertexFetch)) {
          const uint32_t slot = group * 3 + ((w >> 25) & 3);
          if (slot < 96) in.vertex[slot >> 5] |= 1u << (slot & 31);
        } else if (op == uint32_t(ucode::FetchOpcode::kTextureFetch)) {
          in.texture |= 1u << group;
        }
      }
    }
  }
  return in;
}

// The memory a texture fetch constant covers: base level and mips, size 0 = none.
struct TextureRanges {
  MemoryRange base, mips;
};
TextureRanges DecodeRanges(const uint32_t* dwords) {
  TextureRanges out;
  xenos::TextureFetch fetch;
  std::memcpy(&fetch, dwords, 24);
  if (fetch.type != xenos::FetchConstantType::kTexture) return out;
  u32 w, h, d, base_page, mip_page, mip_min, mip_max;
  xenos::GetSubresourcesFromFetchConstant(fetch, &w, &h, &d, &base_page, &mip_page, &mip_min,
                                          &mip_max);
  const xenos::GuestTextureLayout layout = xenos::GetGuestTextureLayout(
      fetch.dimension, fetch.pitch, w + 1, h + 1, d + 1, fetch.tiled,
      xenos::GetBaseFormat(fetch.format), fetch.packed_mips, base_page != 0, mip_max);
  if (base_page)
    out.base = {(base_page << 12) & 0x1FFFFFFF, layout.base.level_data_extent_bytes, true};
  if (mip_page)
    out.mips = {(mip_page << 12) & 0x1FFFFFFF, layout.mips_total_extent_bytes, true};
  return out;
}
const TextureRanges& RangesOf(const uint32_t* dwords, unsigned slot) {
  // Only cache the address calculation, never whether the pages are clean.
  struct Entry {
    uint32_t words[6]{};
    TextureRanges ranges;
  };
  thread_local Entry recent[32];
  Entry& e = recent[slot];
  if (!std::memcmp(e.words, dwords, 24)) return e.ranges;
  std::memcpy(e.words, dwords, 24);
  thread_local std::unordered_map<uint64_t, TextureRanges> known;
  const uint64_t key = HashBytes(dwords, 24);
  const auto it = known.find(key);
  if (it != known.end()) return e.ranges = it->second;
  if (known.size() > 50000) known.clear();
  return e.ranges = known[key] = DecodeRanges(dwords);
}

struct ShaderCode {
  std::vector<uint32_t> words;  // host-endian
  std::vector<uint32_t> raw;    // guest bytes for exact comparison on rebind
  uint64_t hash = 0;
  ShaderInputs in;
};
const ShaderCode* CodeOf(const uint8_t* base, const GuestShader& s) {
  thread_local std::unordered_map<uint64_t, ShaderCode> known;
  if (!s.object || !s.dwords || s.dwords > 0x4000) return nullptr;
  static const bool opt_hooks = [] {
    const char* e = std::getenv("PGR4_OPT_HOOKS");
    return !(e && *e == '0');
  }();
  // Immediate patched VS copies have a monotonic unique sequence number assigned by
  // GuestStateTracker::AfterImmediateVs whenever a new copy is captured, so matching seq
  // proves the exact same buffer without a full memcmp.
  if (opt_hooks && s.immediate && s.immediate_seq != 0) {
    thread_local uint32_t last_imm_seq = 0;
    thread_local const ShaderCode* last_imm_code = nullptr;
    if (s.immediate_seq == last_imm_seq && last_imm_code) return last_imm_code;
    const uint8_t* raw = reinterpret_cast<const uint8_t*>(s.immediate);
    const uint64_t hash = HashBytes(raw, s.dwords * 4) ^ s.dwords;
    ShaderCode& c = known[hash];
    if (c.words.empty()) {
      c.words.resize(s.dwords);
      std::memcpy(c.words.data(), raw, s.dwords * 4);
      c.raw = c.words;
      for (uint32_t& w : c.words) w = __builtin_bswap32(w);
      c.hash = hash ? hash : 1, c.in = ScanShader(c.words.data(), s.dwords);
    }
    last_imm_seq = s.immediate_seq;
    last_imm_code = &c;
    return last_imm_code;
  }
  const uint8_t* raw = s.immediate ? reinterpret_cast<const uint8_t*>(s.immediate)
                                   : Physical(base) + (s.ucode & 0x1FFFFFFF);
  // Neither the object nor its address proves the code is unchanged. Check
  // all bytes, even for an immediate shader patched in place between draws.
  // The map never erases entries, so pointers survive a rehash.
  thread_local const ShaderCode* by_slot[256]{};
  const uint32_t slot = opt_hooks ? (((s.ucode >> 2) ^ s.dwords) & 255u) : (s.dwords % 256u);
  auto& last = by_slot[slot];
  if (last && last->raw.size() == s.dwords &&
      !std::memcmp(raw, last->raw.data(), s.dwords * 4)) return last;
  const uint64_t hash = HashBytes(raw, s.dwords * 4) ^ s.dwords;
  ShaderCode& c = known[hash];
  if (c.words.empty()) {
    c.words.resize(s.dwords);
    std::memcpy(c.words.data(), raw, s.dwords * 4);
    c.raw = c.words;
    for (uint32_t& w : c.words) w = __builtin_bswap32(w);
    c.hash = hash ? hash : 1, c.in = ScanShader(c.words.data(), s.dwords);
  }
  last = &c;
  return last;
}

// ---------------------------------------------------------------- shaders before their first draw

// The library has made a shader object, on whichever thread loads: hand its code to the renderer. A
// vertex shader is handed over in the versions it was drawn with before (vertex_layouts.h).
struct LoadedCode {
  uint64_t hash = 0;
  std::vector<uint32_t> words;  // as stored, big-endian
};
struct LoadedShaders {
  std::mutex mutex;
  std::unordered_map<uint64_t, double> when;               // hash of a version handed over, ms
  std::unordered_map<uint32_t, LoadedCode> vertex;         // object + variant
  std::unordered_set<uint64_t> learned;                    // drawn vertex shader versions
  VertexLayouts layouts;
};
LoadedShaders& Loaded() {
  static LoadedShaders& loaded = *new LoadedShaders;  // never freed: threads may load at exit
  static const bool read = [] {
    if (const char* path = std::getenv("PGR4_VERTEX_LAYOUTS"); path && *path)
      loaded.layouts.Read(path), loaded.layouts.WriteTo(path);
    return true;
  }();
  (void)read;
  return loaded;
}
double NowMs() {
  return std::chrono::duration<double, std::milli>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
uint64_t CodeHash(const void* code, size_t dwords) {
  const uint64_t hash = HashBytes(static_cast<const uint8_t*>(code), dwords * 4) ^ dwords;
  return hash ? hash : 1;
}

void HandOver(std::vector<uint32_t> words, bool pixel) {
  const uint64_t hash = CodeHash(words.data(), words.size());
  LoadedShaders& loaded = Loaded();
  {
    std::lock_guard<std::mutex> lock(loaded.mutex);
    if (!loaded.when.emplace(hash, NowMs()).second) return;
  }
  Live* live = LiveRenderer();
  if (!live) return;
  for (uint32_t& w : words) w = __builtin_bswap32(w);
  live->Prepare(std::move(words), hash, pixel);
}

void OnShaderCode(const uint8_t* base, uint32_t object, uint32_t address, uint32_t dwords,
                  bool pixel, uint32_t variant) {
  if (!dwords || dwords > 0x4000 || address >= kPhysicalSize - dwords * 4) return;
  std::vector<uint32_t> words(dwords);
  std::memcpy(words.data(), Physical(base) + address, dwords * 4);
  if (pixel) return HandOver(std::move(words), true);
  const uint64_t hash = CodeHash(words.data(), dwords);
  LoadedShaders& loaded = Loaded();
  for (auto& version : loaded.layouts.Versions(hash, words)) HandOver(std::move(version), false);
  std::lock_guard<std::mutex> lock(loaded.mutex);
  loaded.vertex[object + variant] = {hash, std::move(words)};
}

// The first draw with a version of a vertex shader shows what the library patched.
void LearnLayout(const DrawState& d, const ShaderCode& code, uint32_t variant) {
  LoadedShaders& loaded = Loaded();
  std::lock_guard<std::mutex> lock(loaded.mutex);
  if (!loaded.learned.insert(code.hash).second) return;
  const auto it = loaded.vertex.find(d.vs.object + variant);
  if (it == loaded.vertex.end()) return;
  std::vector<uint32_t> drawn = code.words;
  for (uint32_t& w : drawn) w = __builtin_bswap32(w);
  loaded.layouts.Learn(it->second.hash, it->second.words, drawn);
}

// Field offsets as in GuestStateTracker::AfterCall.
void OnVertexShader(const uint8_t* base, uint32_t vs) {
  if (!vs || !Following()) return;
  const uint32_t variants = (Load32(base, vs + 872) & 0x20) ? 2 : 1;
  for (uint32_t v = 0; v < variants; ++v) {
    const uint32_t sub = vs + Load32(base, vs + 896 + v * 8);
    OnShaderCode(base, vs, GpuAddress(Load32(base, vs + 32) + Load32(base, sub + 872)),
                 Load32(base, sub + 876) >> 2, false, v);
  }
}
void OnPixelShader(const uint8_t* base, uint32_t ps) {
  if (!ps || !Following()) return;
  const uint32_t sub = ps + Load32(base, ps + 64);
  OnShaderCode(base, ps, GpuAddress(Load32(base, ps + 24) + Load32(base, sub + 40)),
               Load32(base, sub + 44) >> 2, true, 0);
}

void LogShaderUse(const DrawState& d, const ShaderCode* const code[2]) {
  static std::FILE* file = std::fopen(ShaderLog(), "w");
  static std::unordered_set<uint64_t> seen;
  if (!file) return;
  for (int i = 0; i < 2; ++i) {
    if (!code[i] || !seen.insert(code[i]->hash * 2 + i).second) continue;
    LoadedShaders& loaded = Loaded();
    std::lock_guard<std::mutex> lock(loaded.mutex);
    const auto it = loaded.when.find(code[i]->hash);
    std::fprintf(file, "%s %016llx %u dwords, known %.0f ms before, at %.1f s\n", i ? "ps" : "vs",
                 (unsigned long long)code[i]->hash, unsigned(code[i]->words.size()),
                 it == loaded.when.end() ? -1 : NowMs() - it->second, NowMs() / 1000);
    std::fflush(file);
  }
}

struct GuestState StateBlocks() {
  const GuestStateTracker& t = Tracker();
  const uint32_t* r = t.regs();
  using T = GuestStateTracker;
  return {{r + 0x2000, t.version(T::kRegs)},
          {r + 0x4000, t.version(T::kVsFloat)},
          {r + 0x4400, t.version(T::kPsFloat)},
          {r + 0x4900, t.version(T::kBoolLoop)},
          {r + 0x4800, t.version(T::kFetch)}};
}

void StateBlobs(uint64_t blobs[7]) {
  const uint32_t* regs = Tracker().regs();
  blobs[0] = g_recorder.Blob(regs + 0x2000, 0x1000 * 4);
  blobs[1] = g_recorder.Blob(regs + 0x4000, 0x400 * 4);
  blobs[2] = g_recorder.Blob(regs + 0x4400, 0x400 * 4);
  blobs[3] = g_recorder.Blob(regs + 0x4900, 40 * 4);
  blobs[4] = g_recorder.Blob(regs + 0x4800, 192 * 4);
  blobs[5] = blobs[6] = 0;
}

uint32_t Bits(float f) { return std::bit_cast<uint32_t>(f); }

// ---------------------------------------------------------------- the outermost calls

void OnDraw(const uint8_t* base, const HookArgs& a) {
  Live* live = LiveRenderer();
  if (!g_recorder.active() && !live && !ShaderLog()) return;
  DrawState d;
  if (!Tracker().ReadDrawState(base, a, &d)) {
    static uint32_t count = 0;
    if (count++ < 20) std::fprintf(stderr, "PGR4: a draw could not be read\n");
    return;
  }
  const ShaderCode* code[2] = {CodeOf(base, d.vs), CodeOf(base, d.ps)};
  static uint64_t last_vs = 0;
  if (code[0] && code[0]->hash != last_vs) {
    last_vs = code[0]->hash;
    // Variant 1 is the one without a pixel shader, as in GuestStateTracker::AfterCall.
    LearnLayout(d, *code[0], !code[1] && (Load32(base, d.vs.object + 872) & 0x20) ? 1 : 0);
  }
  if (ShaderLog()) {
    LogShaderUse(d, code);
    if (!g_recorder.active() && !live) return;
  }
  ShaderInputs in;
  for (const ShaderCode* c : code) {
    if (!c) continue;
    for (int k = 0; k < 3; ++k) in.vertex[k] |= c->in.vertex[k];
    in.texture |= c->in.texture;
  }
  thread_local std::vector<MemoryRange> reads;
  reads.clear();
  const uint32_t* fetch = d.regs + 0x4800;
  for (uint32_t k = 0; k < 3; ++k) {
    for (uint32_t m = in.vertex[k]; m; m &= m - 1) {
      const uint32_t slot = k * 32 + uint32_t(std::countr_zero(m));
      const uint32_t d0 = fetch[slot * 2], d1 = fetch[slot * 2 + 1];
      if ((d0 & 3) == 3) reads.push_back({d0 & 0x1FFFFFFC, d1 & 0x03FFFFFC, false});
    }
  }
  for (uint32_t m = in.texture; m; m &= m - 1) {
    const unsigned slot = std::countr_zero(m);
    const TextureRanges& r = RangesOf(fetch + slot * 6, slot);
    if (r.base.size) reads.push_back(r.base);
    if (r.mips.size) reads.push_back(r.mips);
  }
  if (d.indexed) reads.push_back({d.index_address, d.count * (d.index_32bit ? 4 : 2), false});

  DrawCall c;
  c.state = StateBlocks();
  if (code[0]) c.vs = {code[0]->hash, code[0]->words.data(), uint32_t(code[0]->words.size())};
  if (code[1]) c.ps = {code[1]->hash, code[1]->words.data(), uint32_t(code[1]->words.size())};
  c.primitive = d.primitive, c.count = d.count;
  c.index_format = !d.indexed      ? IndexFormat::kNone
                   : d.index_32bit ? IndexFormat::k32
                                   : IndexFormat::k16;
  c.index_address = d.index_address, c.index_endian = d.index_endian;
  c.base_vertex = int32_t(d.base_vertex);
  if (live) live->Draw(c, reads);
  if (!g_recorder.active()) return;
  uint64_t blobs[7];
  StateBlobs(blobs);
  for (int i = 0; i < 2; ++i)
    if (code[i]) blobs[5 + i] = g_recorder.Blob(code[i]->words.data(), code[i]->words.size() * 4);
  std::vector<CapturedCall::Range> ranges;
  for (const MemoryRange& r : reads) g_recorder.Memory(base, r.address, r.size, r.texture, ranges);
  g_recorder.Call(CapturedCall::kDraw, blobs,
                  {c.primitive, c.count, uint32_t(c.index_format), c.index_address, c.index_endian,
                   d.base_vertex},
                  ranges);
}

void OnClear(const uint8_t* base, const HookArgs& a) {
  Live* live = LiveRenderer();
  if (!g_recorder.active() && !live) return;
  struct Rect {
    int32_t x0, y0, x1, y1;
  };
  std::vector<Rect> rects;
  auto read = [&](uint32_t p) {
    const Rect r = {int32_t(Load32(base, p)), int32_t(Load32(base, p + 4)),
                    int32_t(Load32(base, p + 8)), int32_t(Load32(base, p + 12))};
    if (r.x1 > r.x0 && r.y1 > r.y0) rects.push_back(r);
  };
  uint32_t flags, stencil;
  float color[4] = {};
  if (a.fn == HookFn::kClear) {  // (device, count, rects, flags, colour, z in f1, stencil in r9)
    const uint32_t c = a.r[4];
    flags = a.r[3], stencil = a.r[6] & 0xFF;
    for (int i = 0; i < 4; ++i) color[i] = float((c >> (i == 3 ? 24 : 16 - 8 * i)) & 0xFF) / 255.0f;
    if (a.r[2])
      for (uint32_t i = 0; i < std::min(a.r[1], 4096u); ++i) read(a.r[2] + i * 16);
    if (a.r[2] && a.r[1] && rects.empty()) return;
  } else {  // ClearF(device, flags, rect, colour, z in f1, stencil in r8)
    flags = a.r[1], stencil = a.r[5] & 0xFF;
    if (a.r[3])
      for (int i = 0; i < 4; ++i) color[i] = LoadFloat(base, a.r[3] + 4 * i);
    if (a.r[2]) {
      read(a.r[2]);
      if (rects.empty()) return;
      // BeginTiling clears one tile's worth of EDRAM; every tile starts from it.
      const uint32_t tiles = std::min(Load32(base, a.device + dev::kTileCount), dev::kMaxTiles);
      if (a.tiling == TilingCall::kBegin && tiles) {
        rects.clear();
        for (uint32_t i = 0; i < tiles; ++i) read(a.device + dev::kTileRects + 16 * i);
      }
    }
  }
  uint32_t bound = 0;
  for (uint32_t i = 0; i < 4; ++i)
    if (Load32(base, a.device + dev::kColorSurfaces + 4 * i)) bound |= 1u << i;
  const bool depth = Load32(base, a.device + dev::kDepthSurface) != 0;
  if (rects.empty()) rects.push_back({0, 0, 0, 0});
  if (live) {
    ClearCall c;
    c.state = StateBlocks();
    c.color_mask = flags & 0xF & bound;
    c.depth = depth && (flags & 0x10), c.stencil = depth && (flags & 0x20);
    std::copy(color, color + 4, c.rgba);
    c.depth_value = float(a.f1), c.stencil_value = stencil;
    for (const Rect& r : rects) {
      c.x = r.x0, c.y = r.y0, c.width = r.x1 - r.x0, c.height = r.y1 - r.y0;
      live->Clear(c);
    }
  }
  if (!g_recorder.active()) return;
  uint64_t blobs[7];
  StateBlobs(blobs);
  for (const Rect& r : rects)
    g_recorder.Call(CapturedCall::kClear, blobs,
                    {flags & 0xF & bound, uint32_t(depth && (flags & 0x10)),
                     uint32_t(depth && (flags & 0x20)), Bits(color[0]), Bits(color[1]),
                     Bits(color[2]), Bits(color[3]), Bits(float(a.f1)), stencil, uint32_t(r.x0),
                     uint32_t(r.y0), uint32_t(r.x1 - r.x0), uint32_t(r.y1 - r.y0)},
                    {});
}

// The fetch constant of a texture object, with physical addresses.
void ReadTexture(const uint8_t* base, uint32_t object, uint32_t out[6]) {
  for (int i = 0; i < 6; ++i) out[i] = Load32(base, object + 28 + 4 * i);
  for (int i : {1, 5})
    if (out[i] & 0xFFFFF000u) out[i] = GpuAddress(out[i] & 0xFFFFF000u) | (out[i] & 0xFFFu);
}

// Resolve(device, flags, source rect, texture, point, level, slice, clear colour, z in f1,
//         stencil on the stack)
void OnResolve(const uint8_t* base, const HookArgs& a) {
  Live* live = LiveRenderer();
  if (!g_recorder.active() && !live) return;
  const uint32_t flags = a.r[1], rect = a.r[2], texture = a.r[3], point = a.r[4];
  const uint32_t level = a.r[5], slice = a.r[6], color_ptr = a.r[7], source = flags & 7;
  if (!texture || source > 4 || level >= xenos::kTextureMaxMips || (flags & 0x2000)) {
    std::fprintf(stderr, "PGR4 capture: unsupported resolve, flags %08X texture %08X level %u\n",
                 flags, texture, level);
    return;
  }
  const uint32_t surface_info = Load32(base, a.device + dev::kSurfaceInfo);
  const uint32_t msaa = (surface_info >> 16) & 3;
  uint32_t select = (flags >> 4) & 7;  // plus one; 0 = by the surface
  if (!select) select = msaa == 0 ? 1 : msaa == 1 ? 5 : 7;
  uint32_t f[6];
  ReadTexture(base, texture, f);
  xenos::TextureFetch fetch;
  std::memcpy(&fetch, f, 24);
  u32 w, h, d, base_page, mip_page, mip_min, mip_max;
  xenos::GetSubresourcesFromFetchConstant(fetch, &w, &h, &d, &base_page, &mip_page, &mip_min,
                                          &mip_max);
  const xenos::GuestTextureLayout layout = xenos::GetGuestTextureLayout(
      fetch.dimension, fetch.pitch, w + 1, h + 1, d + 1, fetch.tiled,
      xenos::GetBaseFormat(fetch.format), fetch.packed_mips, true, std::max(level, mip_max));
  if (level && layout.packed_level != UINT32_MAX && level >= layout.packed_level)
    std::fprintf(stderr, "PGR4 capture: resolve into a packed mip tail, level %u\n", level);
  uint32_t dest = level ? (f[5] & 0xFFFFF000u) + layout.mip_offsets_bytes[level]
                        : (f[1] & 0xFFFFF000u);
  dest += (level ? layout.mips[level] : layout.base).array_layer_stride_bytes * slice;

  int32_t x0 = 0, y0 = 0, x1 = int32_t(std::max(1u, (w + 1) >> level)),
          y1 = int32_t(std::max(1u, (h + 1) >> level)), px = 0, py = 0;
  if (rect) {
    x0 = int32_t(Load32(base, rect)), y0 = int32_t(Load32(base, rect + 4));
    x1 = int32_t(Load32(base, rect + 8)), y1 = int32_t(Load32(base, rect + 12));
  }
  x1 = (x1 + 7) & ~7, y1 = (y1 + 7) & ~7;  // the hardware copies blocks of 8
  if (point) px = int32_t(Load32(base, point)), py = int32_t(Load32(base, point + 4));
  float color[4];
  for (int i = 0; i < 4; ++i)  // the library's own default colour when none is passed
    color[i] = LoadFloat(base, color_ptr ? color_ptr + 4 * i : 0x82240844u);
  if (live) {
    ResolveCall c;
    c.state = StateBlocks();
    c.source = source, c.sample_select = select - 1, c.exp_bias = int32_t(flags) >> 26;
    c.src_x = x0, c.src_y = y0, c.width = x1 - x0, c.height = y1 - y0;
    c.dest_base = dest;
    std::copy(f, f + 6, c.dest_fetch);
    c.dst_x = px, c.dst_y = py, c.dst_level = level, c.dst_slice = slice;
    c.clear_color = (flags & 0x100) != 0, c.clear_depth = (flags & 0x200) != 0;
    std::copy(color, color + 4, c.rgba);
    c.depth_value = float(a.f1), c.stencil_value = Load32(base, a.sp + 92) & 0xFF;
    live->Resolve(c, (level ? layout.mips[level] : layout.base).level_data_extent_bytes);
  }
  if (!g_recorder.active()) return;
  uint64_t blobs[7];
  StateBlobs(blobs);
  std::vector<uint32_t> args = {source, select - 1, uint32_t(int32_t(flags) >> 26), uint32_t(x0),
                                uint32_t(y0), uint32_t(x1 - x0), uint32_t(y1 - y0), dest};
  args.insert(args.end(), f, f + 6);
  for (uint32_t v : {uint32_t(px), uint32_t(py), level, slice, uint32_t((flags & 0x100) != 0),
                     uint32_t((flags & 0x200) != 0), Bits(color[0]), Bits(color[1]), Bits(color[2]),
                     Bits(color[3]), Bits(float(a.f1)), Load32(base, a.sp + 92) & 0xFF})
    args.push_back(v);
  g_recorder.Call(CapturedCall::kResolve, blobs, args, {});
}

void OnSwap(const uint8_t* base, const HookArgs& a) {
  if (Live* live = LiveRenderer()) {
    SwapCall c;
    if (a.r[1]) ReadTexture(base, a.r[1], c.front_fetch);
    c.width = (c.front_fetch[2] & 0x1FFF) + 1, c.height = ((c.front_fetch[2] >> 13) & 0x1FFF) + 1;
    live->Swap(c);
    if (!CaptureDir()) return;
  }
  if (g_recorder.active()) {
    uint32_t f[6] = {};
    if (a.r[1]) ReadTexture(base, a.r[1], f);
    const uint64_t blobs[7] = {};
    std::vector<uint32_t> args(f, f + 6);
    args.push_back((f[2] & 0x1FFF) + 1), args.push_back(((f[2] >> 13) & 0x1FFF) + 1);
    g_recorder.Call(CapturedCall::kSwap, blobs, args, {});
    // Let the reference renderer finish this frame, then take its picture.
    std::this_thread::sleep_for(std::chrono::milliseconds(2500));
    CaptureImage image;
    if (!Pgr4ReadFrameBuffer(base, f, image.rgba, image.width, image.height)) image = {};
    g_recorder.Close(image);
    std::fprintf(stderr, "PGR4 capture: %u command buffers in the frame\n", g_command_buffers);
    return;
  }
  static uint32_t frame = 0;
  if (!CaptureDir() || ++frame % 10) return;
  const std::filesystem::path want = std::filesystem::path(CaptureDir()) / "want";
  std::error_code ec;
  if (!std::filesystem::exists(want, ec)) return;
  std::string name;
  { std::ifstream(want) >> name; }
  std::filesystem::remove(want, ec);
  if (name.empty()) return;
  g_command_buffers = 0;
  if (!g_recorder.Open((std::filesystem::path(CaptureDir()) / (name + ".pgr4cap")).string()))
    std::fprintf(stderr, "PGR4 capture: cannot write %s\n", name.c_str());
}

// ---------------------------------------------------------------- dispatch

// Only the outermost draw, clear, resolve or Swap is the game's: the library makes its own draws
// inside them. The tracker sees every flushing call at every depth.
thread_local uint32_t t_depth = 0;
thread_local TilingCall t_tiling = TilingCall::kNone;
// The game writes the vertices of a top-level BeginVertices after it returns, so that draw waits
// for the next hooked call.
thread_local bool t_pending = false;
thread_local HookArgs t_pending_args;

void FlushPending(const uint8_t* base) {
  if (!t_pending) return;
  t_pending = false;
  OnDraw(base, t_pending_args);
}

template <HookFn kFn>
void Hook(PPCContext& ctx, u8* base, void (*original)(PPCContext&, u8*)) {
  if (!Following() || !ctx.r3.u32) return original(ctx, base);
  FlushPending(base);
  HookArgs a;
  a.fn = kFn, a.device = ctx.r3.u32, a.sp = ctx.r1.u32, a.f1 = ctx.f1.f64, a.tiling = t_tiling;
  const uint32_t r[8] = {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32,
                         ctx.r7.u32, ctx.r8.u32, ctx.r9.u32, ctx.r10.u32};
  std::copy(r, r + 8, a.r);
  const CallEntry entry = ReadDirtyMasks(base, a.device);
  constexpr bool kGameCall = kFn != HookFn::kDrawIndx2Inline && kFn != HookFn::kDrawIndx2Split &&
                             kFn != HookFn::kRunCommandBuffer;
  const bool outer = kGameCall && t_depth == 0;
  if (kGameCall) ++t_depth;
  original(ctx, base);
  if (kGameCall) --t_depth;
  a.ret = ctx.r3.u64;
  Tracker().AfterCall(base, uint32_t(kFn), entry, r, a.ret);
  if (kFn == HookFn::kRunCommandBuffer) ++g_command_buffers;
  if (!outer) return;
  if (kFn == HookFn::kBeginVertices) {
    t_pending = true, t_pending_args = a;
  } else if (kFn == HookFn::kClear || kFn == HookFn::kClearF) {
    OnClear(base, a);
  } else if (kFn == HookFn::kResolve) {
    OnResolve(base, a);
  } else if (kFn == HookFn::kSwap) {
    OnSwap(base, a);
  } else {
    OnDraw(base, a);
  }
}

void Tiling(PPCContext& ctx, u8* base, void (*original)(PPCContext&, u8*), TilingCall call) {
  if (Following()) FlushPending(base);
  const TilingCall outer = std::exchange(t_tiling, call);
  original(ctx, base);
  t_tiling = outer;
}

}  // namespace

void UseVertexLayouts(const std::string& shipped, const std::string& player) {
  Loaded().layouts.Read(shipped);
  Loaded().layouts.Read(player);
  Loaded().layouts.WriteTo(player);
}

}  // namespace pgr4::gfx

using pgr4::gfx::HookFn;
#define PGR4_HOOK(address, fn)                                  \
  REX_EXTERN(__imp__sub_##address);                             \
  REX_HOOK_RAW(sub_##address) {                                 \
    static_assert(uint32_t(HookFn::fn) == 0x##address##u);      \
    pgr4::gfx::Hook<HookFn::fn>(ctx, base, __imp__sub_##address); \
  }
PGR4_HOOK(8269A4F8, kBeginVertices)
PGR4_HOOK(8269A9A8, kDrawVerticesUP)
PGR4_HOOK(8269A9F0, kDrawVertices)
PGR4_HOOK(8269ADD8, kDrawIndexedVertices)
PGR4_HOOK(8269B230, kDrawIndx2Inline)
PGR4_HOOK(826A7318, kDrawIndx2Split)
PGR4_HOOK(8269C378, kClearF)
PGR4_HOOK(8269C4A0, kClear)
PGR4_HOOK(82696978, kResolve)
PGR4_HOOK(82695BE0, kSwap)
PGR4_HOOK(826A10A8, kRunCommandBuffer)
#undef PGR4_HOOK

REX_EXTERN(__imp__sub_8269C6D0);
REX_HOOK_RAW(sub_8269C6D0) {
  pgr4::gfx::Tiling(ctx, base, __imp__sub_8269C6D0, pgr4::gfx::TilingCall::kBegin);
}
REX_EXTERN(__imp__sub_8269CB68);
REX_HOOK_RAW(sub_8269CB68) {
  pgr4::gfx::Tiling(ctx, base, __imp__sub_8269CB68, pgr4::gfx::TilingCall::kEnd);
}

// The library's load of a vertex shader patched for the bound vertex declaration.
REX_EXTERN(__imp__sub_826A9508);
REX_HOOK_RAW(sub_826A9508) {
  const uint32_t r[8] = {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32,
                         ctx.r7.u32, ctx.r8.u32, ctx.r9.u32, ctx.r10.u32};
  __imp__sub_826A9508(ctx, base);
  if (pgr4::gfx::Following()) pgr4::gfx::Tracker().AfterImmediateVs(base, r);
}

// The library prepares a vertex shader object whose code is in place: (object, code). Every creation
// of a vertex shader ends here.
REX_EXTERN(__imp__sub_82694B28);
REX_HOOK_RAW(sub_82694B28) {
  const uint32_t vs = ctx.r3.u32;
  __imp__sub_82694B28(ctx, base);
  pgr4::gfx::OnVertexShader(base, vs);
}
// The same for pixel shaders, and CreatePixelShader(container), which returns the object.
REX_EXTERN(__imp__sub_826948E8);
REX_HOOK_RAW(sub_826948E8) {
  const uint32_t ps = ctx.r3.u32;
  __imp__sub_826948E8(ctx, base);
  pgr4::gfx::OnPixelShader(base, ps);
}
REX_EXTERN(__imp__sub_826951A8);
REX_HOOK_RAW(sub_826951A8) {
  __imp__sub_826951A8(ctx, base);
  pgr4::gfx::OnPixelShader(base, ctx.r3.u32);
}
