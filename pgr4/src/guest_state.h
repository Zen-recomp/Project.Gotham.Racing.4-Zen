// pgr4 - the GPU registers of each draw, read from the game's own Direct3D device.
//
// Ported from pgr4-native (src/native/d3d_state.h, hook_args.h, guest_memory.h; MIT, Copyright (c)
// 2026 the pgr4-native authors; see LICENSES/pgr4-native-MIT.txt).
//
// The device keeps a shadow of the GPU registers and six 64-bit dirty masks. A draw sends the dirty
// parts to the GPU and clears the masks. What the GPU holds differs from the shadow: constants
// written without a dirty bit are never sent, shader literals go to the GPU only, and the draws
// write a few registers themselves. So the tracker follows every flushing call from start-up on.
#pragma once

#include <rex/memory/mapped_ptr.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace pgr4::gfx {

// ---------------------------------------------------------------- guest memory

inline const uint8_t* HostPtr(const uint8_t* base, uint32_t a) {
  return base + a + rex::memory::detail::PhysicalHostOffset(a);
}

// The physical address the GPU sees for a guest virtual address: the low 29 bits, plus 4 KB in the
// 0xE0000000 view.
constexpr uint32_t GpuAddress(uint32_t a) {
  return (a & 0x1FFFFFFFu) + ((((a >> 20) & 0xFFFu) + 0x200u) & 0x1000u);
}

inline uint16_t Load16(const uint8_t* base, uint32_t a) {
  uint16_t v;
  std::memcpy(&v, HostPtr(base, a), 2);
  return __builtin_bswap16(v);
}
inline uint32_t Load32(const uint8_t* base, uint32_t a) {
  uint32_t v;
  std::memcpy(&v, HostPtr(base, a), 4);
  return __builtin_bswap32(v);
}
inline uint64_t Load64(const uint8_t* base, uint32_t a) {
  uint64_t v;
  std::memcpy(&v, HostPtr(base, a), 8);
  return __builtin_bswap64(v);
}
inline float LoadFloat(const uint8_t* base, uint32_t a) {
  return std::bit_cast<float>(Load32(base, a));
}

// 64-bit content hash (multiply-fold, 32 bytes a step). Not cryptographic.
uint64_t HashBytes(const void* data, size_t size);

// ---------------------------------------------------------------- hooked calls

enum class HookFn : uint32_t {  // addresses in the disc executable
  kBeginVertices = 0x8269A4F8,  // the game writes the vertices after it returns
  kDrawVerticesUP = 0x8269A9A8,
  kDrawVertices = 0x8269A9F0,
  kDrawIndexedVertices = 0x8269ADD8,
  kDrawIndx2Inline = 0x8269B230,  // only called inside the library
  kDrawIndx2Split = 0x826A7318,   // only called inside the library
  kClearF = 0x8269C378,
  kClear = 0x8269C4A0,
  kResolve = 0x82696978,
  kSwap = 0x82695BE0,
  kRunCommandBuffer = 0x826A10A8,
};

// Predicated tiling: BeginTiling clears and EndTiling resolves through nested calls.
enum class TilingCall : uint8_t { kNone, kBegin, kEnd };

struct HookArgs {
  HookFn fn{};
  uint32_t device = 0;
  uint32_t r[8] = {};  // r3..r10 at entry; r[0] == device
  uint32_t sp = 0;
  double f1 = 0;
  uint64_t ret = 0;
  TilingCall tiling = TilingCall::kNone;
};

// ---------------------------------------------------------------- state

constexpr uint32_t kGuestRegisterCount = 0x5000;

// Device layout: byte offsets from the guest device pointer.
namespace dev {
constexpr uint32_t kDirtyMasks = 0;
constexpr uint32_t kPush = 48;
constexpr uint32_t kFetchConstants = 1152;
constexpr uint32_t kVsConstants = 1920;
constexpr uint32_t kPsConstants = 6016;
constexpr uint32_t kBoolLoop = 10112;
constexpr uint32_t kClipPlanes = 10272;
constexpr uint32_t kSurfaceInfo = 10368;  // register 0x2000
constexpr uint32_t kScissorTL = 10436;
constexpr uint32_t kScissorBR = 10440;
constexpr uint32_t kVertexStride = 11824;
constexpr uint32_t kIndexBuffer = 12428;
constexpr uint32_t kColorSurfaces = 12432;
constexpr uint32_t kDepthSurface = 12448;
constexpr uint32_t kPixelShader = 12684;
constexpr uint32_t kVertexShader = 12688;
constexpr uint32_t kTileCount = 12740;
constexpr uint32_t kTileRects = 12744;
constexpr uint32_t kMaxTiles = 15;
}  // namespace dev

struct CallEntry {
  uint64_t dirty[6];
  uint8_t vertex_stride_dwords;
};
CallEntry ReadDirtyMasks(const uint8_t* base, uint32_t device);

// Mask +16 bits that make a draw load shaders, which also writes registers into the shadow.
constexpr uint64_t kShaderLoadBits = 0x1E0000ull;

// A shader as the GPU loads it. `immediate`: a copy patched for the vertex declaration, made in the
// push buffer (big-endian, valid until the next such load reaches a draw).
struct GuestShader {
  uint32_t object = 0;
  uint32_t ucode = 0;  // physical address, big-endian dwords
  uint32_t dwords = 0;
  const uint32_t* immediate = nullptr;
  uint32_t immediate_seq = 0;
  uint64_t binding = 0;
};

struct DrawState {
  const uint32_t* regs = nullptr;
  HookFn fn{};
  uint32_t device = 0;
  uint32_t primitive = 0;
  uint32_t count = 0;
  bool indexed = false;
  uint32_t index_address = 0;
  bool index_32bit = false;
  uint32_t index_endian = 0;
  uint32_t base_vertex = 0;
  uint32_t inline_vertices = 0;
  GuestShader vs, ps;
};

class GuestStateTracker {
 public:
  enum Group : uint32_t { kRegs, kVsFloat, kPsFloat, kFetch, kBoolLoop, kGroups };

  // After a flushing call returned. `r` = r3..r10 at entry, `ret` = r3 after.
  void AfterCall(const uint8_t* base, uint32_t fn_addr, const CallEntry& entry, const uint32_t r[8],
                 uint64_t ret);
  // After the immediate vertex shader load returned; `r` = r3..r10 at its entry.
  void AfterImmediateVs(const uint8_t* base, const uint32_t r[8]);
  // Call after AfterCall for that draw.
  bool ReadDrawState(const uint8_t* base, const HookArgs& args, DrawState* out);
  const uint32_t* regs() const { return regs_; }
  // Grows whenever a register of the group changes.
  uint64_t version(Group g) const { return versions_[g]; }

 private:
  static constexpr Group GroupOf(uint32_t reg) {
    return reg < 0x4000   ? kRegs
           : reg < 0x4400 ? kVsFloat
           : reg < 0x4800 ? kPsFloat
           : reg < 0x4900 ? kFetch
                          : kBoolLoop;
  }
  void Touch(uint32_t reg) { ++versions_[GroupOf(reg)]; }
  void Attach(const uint8_t* base, uint32_t device);
  void Put(uint32_t reg, uint32_t value) {
    if (regs_[reg] == value) return;
    regs_[reg] = value;
    raw_[reg] = __builtin_bswap32(value);
    Touch(reg);
  }
  void Copy(uint32_t reg, const uint8_t* base, uint32_t src, uint32_t count);
  void CopyFlushed(const uint8_t* base, uint32_t device, const uint64_t flushed[6]);
  void Verify(const uint8_t* base, uint32_t device, uint32_t fn_addr);
  void LoadLiterals(const uint8_t* base, uint32_t table, uint32_t data);

  uint32_t device_ = 0;
  GuestShader vs_, ps_;
  uint32_t inline_vertices_ = 0;
  bool inline_fetch_ = false;
  std::vector<uint32_t> vs_imm_pending_, vs_imm_;
  GuestShader vs_imm_pending_ref_;
  bool vs_imm_pending_valid_ = false;
  uint32_t vs_imm_seq_ = 0;
  bool verify_ = false;
  uint64_t versions_[kGroups] = {1, 1, 1, 1, 1};
  uint32_t regs_[kGuestRegisterCount] = {};
  uint32_t raw_[kGuestRegisterCount] = {};
};

GuestStateTracker& Tracker();

}  // namespace pgr4::gfx
