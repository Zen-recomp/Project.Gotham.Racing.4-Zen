// ABA-safe emulation of PowerPC load-reserve / store-conditional
// (lwarx/ldarx + stwcx./stdcx.), modelled on Xenia's x64 backend
// (src/xenia/cpu/backend/x64/x64_backend.cc, reserve helpers).
//
// ReXGlue's stock codegen turns stwcx. into a bare compare-and-swap against the
// value lwarx read. That succeeds when another thread changed the word and
// changed it back in between (A-B-A), which real hardware rejects: any
// store-conditional to the reservation granule kills other reservations.
// The game's lock-free job lists rely on that.
//
// Each 128-byte granule has a generation counter. lwarx snapshots it; stwcx.
// claims it (even = free, odd = store in progress), does the CAS, then bumps it
// past the snapshot so every other reservation on that granule fails.
#pragma once

#include <atomic>
#include <cstdint>

namespace rex_resv {

inline constexpr uint32_t kGranuleShift = 7;  // 128-byte reservation granule
// One entry per 128-byte line of the 512 MB physical space: no aliasing between lines, so no
// spurious stwcx. failures that real hardware would not have.
inline constexpr uint32_t kEntries = 1u << 22;

// One table per module image. The launcher and the game DLL each get their
// own; they don't share lock-free structures, so that's fine for now.
inline std::atomic<uint32_t> g_generations[kEntries];

struct ThreadState {
  uint32_t generation = 0;
  uint32_t address = 0;
  bool valid = false;
};
inline thread_local ThreadState t_state;

inline std::atomic<uint32_t>& Granule(uint32_t ea) {
  return g_generations[((ea & 0x1FFFFFFFu) >> kGranuleShift) & (kEntries - 1)];
}

template <typename T>
inline T Load(uint32_t ea, void* host) {
  auto& gen = Granule(ea);
  uint32_t g = gen.load(std::memory_order_acquire);
  while (g & 1) {  // a store-conditional is mid-flight on this granule
    g = gen.load(std::memory_order_acquire);
  }
  t_state.generation = g;
  t_state.address = ea;
  t_state.valid = true;
  return reinterpret_cast<std::atomic<T>*>(host)->load(std::memory_order_acquire);
}

// expected = raw (guest byte order) value the matching Load returned.
template <typename T>
inline bool Store(uint32_t ea, void* host, T expected, T desired) {
  const bool had = t_state.valid;
  t_state.valid = false;  // stwcx. always clears the reservation
  if (!had || t_state.address != ea) {
    return false;
  }
  const uint32_t g = t_state.generation;
  if (g & 1) {
    return false;
  }
  auto& gen = Granule(ea);
  uint32_t claim = g;
  if (!gen.compare_exchange_strong(claim, g + 1, std::memory_order_acquire,
                                   std::memory_order_relaxed)) {
    return false;  // another store-conditional hit this granule since our load
  }
  const bool ok = reinterpret_cast<std::atomic<T>*>(host)->compare_exchange_strong(
      expected, desired, std::memory_order_acq_rel, std::memory_order_acquire);
  gen.store(g + 2, std::memory_order_release);
  return ok;
}

// A plain store to a reserved line kills other threads' reservations on real hardware. Code that
// mixes plain stores with lwarx/stwcx. on the same words (patched sites only) calls this before
// storing so a concurrent store-conditional on that granule fails as it would on a Xenon.
inline void Touch(uint32_t ea) {
  auto& gen = Granule(ea);
  uint32_t g = gen.load(std::memory_order_relaxed);
  for (;;) {
    if (g & 1) {  // a store-conditional holds the granule; wait for it to finish
      g = gen.load(std::memory_order_acquire);
      continue;
    }
    if (gen.compare_exchange_weak(g, g + 2, std::memory_order_acq_rel, std::memory_order_relaxed)) {
      return;
    }
  }
}

}  // namespace rex_resv

// Store wrappers for patched (job-system) functions.
#define REX_STORE_U32_RESV(x, y) (rex_resv::Touch(static_cast<u32>(x)), REX_STORE_U32(x, y))
#define REX_STORE_U64_RESV(x, y) (rex_resv::Touch(static_cast<u32>(x)), REX_STORE_U64(x, y))
