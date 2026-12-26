// pgr4 - the GPU registers of each draw, read from the game's own Direct3D device.
//
// Ported from pgr4-native (src/native/d3d_state.cpp, MIT, Copyright (c) 2026 the pgr4-native authors; see
// LICENSES/pgr4-native-MIT.txt). Function numbers in comments are Title Update 2 addresses; the disc
// executable has the same library at other addresses (d3d_surface.inc, gfx_hooks.cpp).
#include "guest_state.h"

#include <cmath>  // before simde

#include <simde/x86/sse2.h>

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <span>
#include <utility>

namespace pgr4::gfx {
namespace {

// The state the flushing calls send by dirty mask: (device offset, first register, registers,
// dirty mask (device + 8 * mask), the mask bit of the first register, registers per bit). The
// float constants (sub_826DE030) come first, then the register blocks of sub_826DDC90; their
// counts are the dirty-mask widths in sub_826D0340 (the shadow areas between the offsets are
// longer for 0x2000: 19 dwords, of which only 16 are ever flushed). The flush functions shift a
// block's bits to the top of the word and walk them with count-leading-zeros, so bit `top - k`
// covers the k-th group of `per` registers.
struct Block {
  uint32_t offset, reg, count;
  uint8_t mask, top, per, groups;
  uint64_t bits;  // the block's bits in its mask
  constexpr Block(uint32_t offset, uint32_t reg, uint32_t count, uint8_t mask, uint8_t top,
                  uint8_t per)
      : offset(offset),
        reg(reg),
        count(count),
        mask(mask),
        top(top),
        per(per),
        groups(uint8_t(count / per)),
        bits((~0ull >> (64 - count / per)) << (top + 1 - count / per)) {}
};
constexpr Block kFlushBlocks[] = {
    {dev::kVsConstants, 0x4000, 1024, 0, 63, 16},   // mask +0: c0..c255, 4 per bit
    {dev::kPsConstants, 0x4400, 1024, 1, 63, 16},   // mask +8
    {10368, 0x2000, 16, 2, 57, 1},                  // mask +16 bits 57..42
    {10444, 0x2100, 21, 2, 41, 1},                  // mask +16 bits 41..21
    {10528, 0x2180, 5, 2, 16, 1},                   // mask +16 bits 16..12
    {10548, 0x2200, 12, 2, 11, 1},                  // mask +16 bits 11..0
    {10596, 0x2280, 21, 3, 54, 1},                  // mask +24 bits 54..34
    {10680, 0x2300, 38, 4, 37, 1},                  // mask +32 bits 37..0
    {10832, 0x2380, 8, 4, 45, 1},                   // mask +32 bits 45..38
    {dev::kClipPlanes, 0x2388, 24, 4, 54, 4},       // mask +32 bits 54..49, sub_826DDD50
    {dev::kFetchConstants, 0x4800, 192, 3, 31, 6},  // mask +24 bits 31..0, sub_826DDED0
    {dev::kBoolLoop, 0x4900, 40, 4, 56, 40},        // mask +32 bit 56
};
// The register blocks alone. Their shadow is what the GPU has after every flushing call; the
// float constants' shadow may also hold values the game wrote without a dirty bit.
constexpr std::span<const Block> kRegisterBlocks = std::span(kFlushBlocks).subspan<2>();

// The blocks holding the registers the shader load (kShaderLoadBits) writes into the shadow.
constexpr uint64_t kShaderLoadBlocks = (0xFFFFull << 42) | (0x1Full << 12) | 0xFFFull;  // mask +16
// Vertex fetch constant 31 (mask +24 bit 0): BeginVertices' inline vertex buffer.
constexpr uint64_t kFetch31 = 1ull;

// Update<6> (fetch constants) compares 8 registers per group: the last group's two extra lanes
// are the first VS constants, in the device and in raw_.
static_assert(dev::kFetchConstants + 192 * 4 == dev::kVsConstants);
static_assert(0x4800 + 192 + 2 <= kGuestRegisterCount);

// Bit k: register k of the four at p (guest order) equals raw[k].
inline uint32_t Same4(const uint8_t* p, const uint32_t* raw) {
  const simde__m128i a = simde_mm_loadu_si128(reinterpret_cast<const simde__m128i*>(p));
  const simde__m128i b = simde_mm_loadu_si128(reinterpret_cast<const simde__m128i*>(raw));
  return uint32_t(simde_mm_movemask_ps(simde_mm_castsi128_ps(simde_mm_cmpeq_epi32(a, b))));
}

// Registers reg..reg + kN - 1: those whose value at p (guest order) differs from raw[0..kN - 1]
// are taken into raw and regs (host order). 128-bit compares: a function
// with 256-bit registers ends in VZEROUPPER, which the Zenbleed workaround makes slow on the
// Deck's Zen 2.
template <uint32_t kN>
[[gnu::always_inline]] inline bool Update(const uint8_t* p, uint32_t* raw, uint32_t* regs) {
  static_assert(kN == 1 || kN == 6 || kN % 4 == 0);
  uint64_t differ;
  if constexpr (kN == 1) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    differ = v != raw[0];
  } else {
    uint64_t same = 0;
    for (uint32_t i = 0; i < kN; i += 4) same |= uint64_t(Same4(p + i * 4, raw + i)) << i;
    differ = ~same & (~0ull >> (64 - kN));
  }
  const bool changed = differ != 0;
  for (; differ; differ &= differ - 1) {
    const uint32_t i = uint32_t(std::countr_zero(differ));
    uint32_t v;
    std::memcpy(&v, p + i * 4, 4);
    raw[i] = v;
    regs[i] = __builtin_bswap32(v);
  }
  return changed;
}

// The groups of kFlushBlocks[kI] whose bit is set in `mask`, in register order. True if a value changed.
template <size_t kI>
[[gnu::always_inline]] inline bool FlushBlock(const uint8_t* base, uint32_t device, uint64_t mask,
                                              uint32_t* raw, uint32_t* regs) {
  constexpr Block b = kFlushBlocks[kI];
  uint64_t m = (mask & b.bits) << (63 - b.top);  // group g at bit 63 - g
  if (!m) return false;
  const uint8_t* const p = HostPtr(base, device + b.offset);
  bool changed = false;
  do {
    const uint32_t g = uint32_t(std::countl_zero(m));
    m ^= (1ull << 63) >> g;
    const uint32_t first = b.reg + g * b.per;
    changed |= Update<b.per>(p + g * b.per * 4, raw + first, regs + first);
  } while (m);
  return changed;
}

// Shader-rebind dirty bits in the mask at +16 (sub_826DEDC8): 19 vertex shader, 20 pixel shader.
constexpr uint64_t kVsRebind = 1ull << 19, kPsRebind = 1ull << 20;

}  // namespace

uint64_t HashBytes(const void* data, size_t size) {
  const uint8_t* p = static_cast<const uint8_t*>(data);
  constexpr uint64_t k0 = 0x9E3779B97F4A7C15ull, k1 = 0xC2B2AE3D27D4EB4Full;
  auto fold = [](uint64_t a, uint64_t b) {
    const unsigned __int128 m = static_cast<unsigned __int128>(a) * b;
    return uint64_t(m) ^ uint64_t(m >> 64);
  };
  auto load = [](const uint8_t* q) {
    uint64_t v;
    std::memcpy(&v, q, 8);
    return v;
  };
  uint64_t a = k0 ^ size, b = k1 + size;
  size_t n = size;
  for (; n >= 32; n -= 32, p += 32) {
    a = fold(load(p) ^ k0 ^ a, load(p + 8) ^ k1) + a;
    b = fold(load(p + 16) ^ k1 ^ b, load(p + 24) ^ k0) + b;
  }
  uint8_t tail[32] = {};
  std::memcpy(tail, p, n);
  a = fold(load(tail) ^ k0 ^ a, load(tail + 8) ^ k1) + a;
  b = fold(load(tail + 16) ^ k1 ^ b, load(tail + 24) ^ k0) + b;
  const uint64_t h = fold(a ^ k1, b ^ k0);
  return h ? h : 1;  // 0 means "none"
}

void GuestStateTracker::Copy(uint32_t reg, const uint8_t* base, uint32_t src, uint32_t count) {
  const uint8_t* const p = HostPtr(base, src);
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t v;
    std::memcpy(&v, p + i * 4, 4);
    Put(reg + i, __builtin_bswap32(v));
  }
}

void GuestStateTracker::CopyFlushed(const uint8_t* base, uint32_t device,
                                    const uint64_t flushed[6]) {
  [&]<size_t... kI>(std::index_sequence<kI...>) {
    ((FlushBlock<kI>(base, device, flushed[kFlushBlocks[kI].mask], raw_, regs_)
          ? Touch(kFlushBlocks[kI].reg)
          : void()),
     ...);
  }(std::make_index_sequence<std::size(kFlushBlocks)>());
}

void GuestStateTracker::Verify(const uint8_t* base, uint32_t device, uint32_t fn_addr) {
  static uint64_t checks = 0, differing = 0;
  static uint32_t reported = 0;
  static bool seen[kGuestRegisterCount] = {};
  ++checks;
  for (const Block& b : kRegisterBlocks) {
    const uint8_t* p = HostPtr(base, device + b.offset);
    for (uint32_t i = 0; i < b.count; ++i) {
      const uint32_t reg = b.reg + i;
      uint32_t v;
      std::memcpy(&v, p + i * 4, 4);
      if (v == raw_[reg] || reg == 0x2102) continue;  // VGT_INDX_OFFSET: per draw, not the shadow
      ++differing;
      if (!seen[reg] && reported < 64) {
        seen[reg] = true;
        ++reported;
        std::fprintf(stderr, "PGR4 gfx verify: register %04X shadow %08X tracked %08X after %08X\n", reg,
                     __builtin_bswap32(v), regs_[reg], fn_addr);
      }
    }
  }
  if (checks >= 1024 && (checks & (checks - 1)) == 0)
    std::fprintf(stderr, "PGR4 gfx verify: %llu draws checked, %llu differing register values\n",
                 (unsigned long long)checks, (unsigned long long)differing);
}

// sub_826DEBD8: a shader object's literal constants, LOAD_ALU_CONSTANT'd from guest memory into
// the float constants when the shader is (re)bound. `table` is the object's constant table,
// `data` the virtual base its offsets are relative to.
void GuestStateTracker::LoadLiterals(const uint8_t* base, uint32_t table, uint32_t data) {
  uint32_t rel = Load32(base, table + 20);
  if (!rel) return;
  uint32_t head = table + rel;
  uint32_t cur = head + 20, end = cur + Load32(base, head + 16);
  while (cur < end) {
    uint32_t index = Load16(base, cur), count = Load16(base, cur + 2);
    if (!count) break;
    uint32_t src = Load32(base, cur + 4) + data;
    cur += 8;
    uint32_t first = 0x4000 + ((index * 4) & 0x7FF);
    count &= 0xFFF;
    if (first + count > 0x4800) count = 0x4800 - first;
    Copy(first, base, src, count);
  }
}

CallEntry ReadDirtyMasks(const uint8_t* base, uint32_t device) {
  CallEntry e;
  for (uint32_t i = 0; i < 6; ++i) e.dirty[i] = Load64(base, device + dev::kDirtyMasks + i * 8);
  e.vertex_stride_dwords = *HostPtr(base, device + dev::kVertexStride);
  return e;
}

GuestStateTracker& Tracker() {
  static GuestStateTracker* tracker = new GuestStateTracker();  // 160 KB, never freed
  return *tracker;
}

void GuestStateTracker::Attach(const uint8_t* base, uint32_t device) {
  device_ = device;
  verify_ = std::getenv("PGR4_GFX_VERIFY") != nullptr;
  constexpr uint64_t kAll[6] = {~0ull, ~0ull, ~0ull, ~0ull, ~0ull, ~0ull};
  CopyFlushed(base, device, kAll);
  vs_ = ps_ = {};
  inline_vertices_ = 0;
}

void GuestStateTracker::AfterCall(const uint8_t* base, uint32_t fn_addr, const CallEntry& e,
                                  const uint32_t r[8], uint64_t ret) {
  const uint32_t device = r[0];
  if (!device) return;
  if (device != device_) Attach(base, device);
  // DrawVerticesUP is BeginVertices + a copy + RestorePush; the nested BeginVertices call
  // already reported its flush and its inline vertex buffer.
  const HookFn fn = HookFn(fn_addr);
  if (fn == HookFn::kDrawVerticesUP) return;
  // An immediate VS load belongs to the draw it was made in; one made by Clear/Resolve's own
  // draws (DrawIndx2Inline) never reaches a game draw (the D3D re-dirties the VS after them).
  const bool vs_imm_new = vs_imm_pending_valid_;
  vs_imm_pending_valid_ = false;

  // What the call sent to the GPU. Float constants: only the 4-vec4 groups whose dirty bit the
  // call cleared (sub_826DE030; bit 63 - k = constants 4k..4k+3). The rest of the shadow may
  // hold values the game wrote without a dirty bit (c247-c255 in the tap traces).
  //
  // Register blocks, clip planes, fetch and bool/loop constants: at the end of every flushing
  // call the shadow equals what the GPU has for these (the tap traces show no other
  // differences: the draw flushes whatever is dirty, and Clear/Resolve re-dirty what they
  // overwrite in the stream, so the next draw restores it). A game draw changes only what was
  // dirty at its entry and what its shader load wrote; Clear, Resolve, Swap and the D3D's own
  // draws may write the shadow themselves, so after them every block is compared.
  uint64_t flushed[6];
  for (uint32_t m = 0; m < 2; ++m)
    flushed[m] = e.dirty[m] & ~Load64(base, device + dev::kDirtyMasks + m * 8);
  const bool game_draw = fn == HookFn::kDrawIndexedVertices || fn == HookFn::kDrawVertices ||
                         fn == HookFn::kBeginVertices;
  const bool stride_changed =
      fn == HookFn::kBeginVertices && ((r[3] >> 2) & 0xFF) != e.vertex_stride_dwords;
  if (game_draw) {
    const bool shader_load = (e.dirty[2] & kShaderLoadBits) || stride_changed;
    flushed[2] = e.dirty[2] | (shader_load ? kShaderLoadBlocks : 0);
    flushed[3] = e.dirty[3] | (inline_fetch_ ? kFetch31 : 0);
    flushed[4] = e.dirty[4];
    flushed[5] = e.dirty[5];
  } else {
    std::fill(flushed + 2, flushed + 6, ~0ull);
  }
  inline_fetch_ = false;
  CopyFlushed(base, device, flushed);
  if (game_draw && verify_) [[unlikely]]
    Verify(base, device, fn_addr);

  // Window scissor: sub_826C33C0 writes PA_SC_WINDOW_OFFSET/SCISSOR_TL/BR straight into the
  // stream from the rectangle SetScissorRect (fn_826C59D8) keeps at device+10436/+10440 (15-bit
  // signed x | y << 16); Resolve, Clear and the others write their own and then restore it
  // from there. Untiled form (offset 0); with predicated tiling the D3D writes one clamped
  // copy per tile instead.
  {
    const uint32_t tl = Load32(base, device + dev::kScissorTL),
                   br = Load32(base, device + dev::kScissorBR);
    auto field = [](uint32_t v) { return uint32_t(int32_t(v << 17) >> 17); };
    Put(0x2080, 0);
    Put(0x2081, ((field(tl >> 16) << 16) & 0x3FFF0000u) | (field(tl) & 0x3FFFu));
    Put(0x2082, ((field(br >> 16) << 16) & 0x3FFF0000u) | (field(br) & 0x3FFFu));
  }

  if (game_draw || fn == HookFn::kRunCommandBuffer) {
    // Bound shaders and the literal constants sub_826DEDC8 loads when they are rebound (after
    // the constant flush, so they win over the shadow). That load, under the mask +16 bits
    // 17..20, is the only place the D3D changes which ucode the GPU runs and patches a variant
    // for a declaration, so the shader objects are read only then or when the object differs
    // (after an attach, which binds none).
    const uint32_t vs = Load32(base, device + dev::kVertexShader);
    const uint32_t ps = Load32(base, device + dev::kPixelShader);
    uint64_t rebind = e.dirty[2];
    if (stride_changed && vs) rebind |= kVsRebind;  // BeginVertices sets it itself
    const bool shader_load = (rebind & kShaderLoadBits) != 0;
    if (!vs) {
      vs_ = {};
    } else if (vs_imm_new) {
      // sub_826DEA78 ran inside this draw: the GPU now holds the patched copy.
      vs_imm_.swap(vs_imm_pending_);
      vs_ = vs_imm_pending_ref_;
      vs_.immediate = vs_imm_.data();
    } else if (vs_.immediate ? (rebind & kVsRebind) != 0 : shader_load || vs != vs_.object) {
      // IM_LOAD of the object's variant. After an immediate load the D3D reloads the VS only
      // under the VS rebind bit. Variant 1 is used without a pixel shader when the object has
      // one (flag 0x20).
      const uint32_t variant = (!ps && (Load32(base, vs + 872) & 0x20)) ? 1 : 0;
      const uint32_t sub = vs + Load32(base, vs + 896 + variant * 8);
      vs_ = {vs, GpuAddress(Load32(base, vs + 32) + Load32(base, sub + 872)),
             Load32(base, sub + 876) >> 2};
      vs_.binding = HashBytes(HostPtr(base, vs + 416 * variant + 40), 24);
    }
    if (vs && (rebind & (kVsRebind | kPsRebind)))
      LoadLiterals(base, vs + 872, Load32(base, vs + 32));
    if (!ps) {
      ps_ = {};
    } else if (shader_load || ps != ps_.object) {
      const uint32_t sub = ps + Load32(base, ps + 64);
      ps_ = {ps, GpuAddress(Load32(base, ps + 24) + Load32(base, sub + 40)),
             Load32(base, sub + 44) >> 2};
    }
    if (ps && (rebind & kPsRebind)) LoadLiterals(base, ps + 40, Load32(base, ps + 24));
  }

  // Registers the draw functions write straight into the stream (not into the shadow).
  switch (fn) {
    case HookFn::kDrawIndexedVertices:  // VGT_INDX_OFFSET = BaseVertexIndex
    case HookFn::kDrawVertices:         // VGT_INDX_OFFSET = StartVertex
      Put(0x2102, r[2]);
      inline_vertices_ = 0;
      break;
    case HookFn::kDrawIndx2Split:  // Swap's internal draw
      Put(0x2102, 0);
      break;
    case HookFn::kBeginVertices: {
      Put(0x2102, 0);
      uint32_t p = uint32_t(ret);
      if (!p) break;  // no space: nothing was written
      // Vertex fetch 93-95 (fetch constant 31): the inline vertices behind the packets. The
      // D3D re-dirties slot 31 so the next draw restores the shadow's value.
      uint32_t bytes = r[2] * r[3];
      const uint32_t f = 0x4800 + 31 * 6;
      Put(f + 0, 1);
      Put(f + 1, 0);
      Put(f + 2, 1);
      Put(f + 3, 0);
      Put(f + 4, GpuAddress(p) | 3);
      Put(f + 5, 0x10000002u | (((bytes >> 2) & 0xFFFFFFu) << 2));
      inline_fetch_ = true;
      inline_vertices_ = GpuAddress(p);
      break;
    }
    default:
      break;
  }
}

void GuestStateTracker::AfterImmediateVs(const uint8_t* base, const uint32_t r[8]) {
  // sub_826DEA78(device, patch, vs object, ..., variant): reserves 5 + n dwords, writes
  // INVALIDATE_STATE (0xC0003B00, 0x100) and IM_LOAD_IMMEDIATE (header, 0 = vertex, n), copies
  // the n ucode dwords of variant [vs + 896 + 8 * variant], patches them in place and leaves
  // the push cursor (device+48) on the last of them. No space: nothing is written.
  const uint32_t device = r[0], vs = r[2], variant = r[7];
  if (!device || !vs || variant > 7) return;
  const uint32_t sub = vs + Load32(base, vs + 896 + variant * 8);
  const uint32_t dwords = Load32(base, sub + 876) >> 2;
  if (!dwords || dwords > 0x3FFF) return;
  const uint32_t start = Load32(base, device + dev::kPush) - (dwords - 1) * 4;
  if (Load32(base, start - 12) != (0xC0002B00u | (((dwords + 1) & 0x3FFFu) << 16)) ||
      Load32(base, start - 8) != 0 || Load32(base, start - 4) != dwords) {
    static uint32_t misses = 0;
    if (++misses <= 4)
      std::fprintf(stderr, "PGR4 gfx: no IM_LOAD_IMMEDIATE before push cursor %08X (vs %08X)\n", start,
                   vs);
    return;
  }
  vs_imm_pending_.resize(dwords);
  std::memcpy(vs_imm_pending_.data(), HostPtr(base, start), size_t(dwords) * 4);
  vs_imm_pending_ref_ = {vs, GpuAddress(start), dwords, nullptr, ++vs_imm_seq_};
  vs_imm_pending_valid_ = true;
}

bool GuestStateTracker::ReadDrawState(const uint8_t* base, const HookArgs& a, DrawState* s) {
  const uint32_t device = a.device;
  if (!device || device != device_) return false;
  // Field by field rather than from a DrawState{}: the render thread's queue entries are
  // value-initialized already, and this runs for every draw on the guest thread.
  s->regs = regs_;
  s->fn = a.fn;
  s->device = device;
  s->primitive = a.r[1] & 0x3F;
  s->indexed = false;
  s->index_address = 0;
  s->index_32bit = false;
  s->index_endian = 0;
  s->base_vertex = 0;
  s->inline_vertices = 0;
  switch (a.fn) {
    case HookFn::kDrawIndexedVertices: {  // (dev, prim, base vertex, start index, index count)
      s->base_vertex = a.r[2];
      s->count = a.r[4];
      s->indexed = true;
      if (const uint32_t ib = Load32(base, device + dev::kIndexBuffer)) {
        uint32_t d0 = Load32(base, ib);
        s->index_32bit = d0 >> 31;
        s->index_endian = (d0 >> 29) & 3;
        s->index_address = GpuAddress(Load32(base, ib + 24) + a.r[3] * (s->index_32bit ? 4 : 2));
      }
      break;
    }
    case HookFn::kDrawVertices:  // (dev, prim, start vertex, vertex count)
      s->base_vertex = a.r[2];
      s->count = a.r[3];
      break;
    case HookFn::kBeginVertices:   // (dev, prim, vertex count, stride)
    case HookFn::kDrawVerticesUP:  // (dev, prim, vertex count, data, stride)
      s->count = a.r[2];
      s->inline_vertices = inline_vertices_;
      break;
    default:
      return false;
  }
  s->vs = vs_;
  s->ps = ps_;
  return true;
}

}  // namespace pgr4::gfx
