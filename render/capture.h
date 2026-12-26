// A recorded frame of the game: every backend call with the memory it reads, and the picture the
// reference renderer made of it. Portable C++20, no dependencies.
//
//   FrameCapture capture;
//   if (!capture.Load("race.pgr4cap", &error)) ...
//   std::vector<uint8_t> memory(512u << 20);            // BackendConfig::memory.physical
//   capture.Replay(*backend, memory.data());            // one frame, ends with Swap
//   backend->ReadFrame(rgba, w, h);                     // compare with capture.reference()
//
// Capture files hold game data: keep them out of the repository.
//
// Limits: textures are recorded once per frame (the first draw that uses one), and memory a resolve
// wrote earlier in the same frame is the reference renderer's. A backend must use its own resolved
// images for those addresses.
#pragma once

#include "frame_api.h"

#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace pgr4::gfx {

struct CaptureImage {
  uint32_t width = 0, height = 0;
  std::vector<uint8_t> rgba;  // 8 bits a channel, tightly packed
};

struct CapturedCall {
  enum Kind : uint32_t { kDraw = 1, kClear, kResolve, kSwap };
  struct Range {
    uint32_t address, size;
    uint64_t blob;
  };
  Kind kind = kDraw;
  // Pointers inside refer to the capture and stay valid as long as it lives.
  DrawCall draw;
  ClearCall clear;
  ResolveCall resolve;
  SwapCall swap;
  std::vector<Range> ranges;
};

class FrameCapture {
 public:
  bool Load(const std::string& path, std::string* error = nullptr);
  // Before each call, writes the memory it needs into `physical` (512 MB) and reports changes through
  // Invalidate(). `before` (optional) sees each call first; return false to skip it.
  void Replay(IBackend& backend, uint8_t* physical,
              const std::function<bool(size_t, const CapturedCall&)>& before = {}) const;
  const std::vector<CapturedCall>& calls() const { return calls_; }
  const CaptureImage& reference() const { return reference_; }
  const std::vector<uint8_t>* blob(uint64_t hash) const {
    const auto it = blobs_.find(hash);
    return it == blobs_.end() ? nullptr : &it->second;
  }

 private:
  std::unordered_map<uint64_t, std::vector<uint8_t>> blobs_;
  std::vector<CapturedCall> calls_;
  CaptureImage reference_;
};

// File format, all little-endian: "PGR4CAP1", then records {u32 tag, u32 payload bytes, payload}.
//   BLOB: u64 hash, bytes.  REFI: u32 width, u32 height, RGBA8.
//   CALL: u32 kind, u32 argument dwords, u32 ranges, u32 0, u64 blob[7] (regs, vs_float, ps_float,
//         bool_loop, fetch, vs ucode, ps ucode; 0 = none), arguments, ranges {u32 address, u32 size,
//         u64 blob}. Arguments follow the fields of the call structs in order, floats as bits.
inline constexpr char kCaptureMagic[9] = "PGR4CAP1";
inline constexpr uint32_t kTagBlob = 0x424F4C42, kTagCall = 0x4C4C4143, kTagReference = 0x49464552;

}  // namespace pgr4::gfx
