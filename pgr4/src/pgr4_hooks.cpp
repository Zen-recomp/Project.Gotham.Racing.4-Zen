// pgr4 - game hooks: frame statistics, frame dumps and the present interval.
//
// PGR4_SHOT_DIR=<dir>: when <dir>/want exists, the next frame is written to <dir>/<text in want>.ppm.
// PGR4_STATS=<file>:   one line per second: seconds, frames, worst frame in ms.
// PGR4_FPS=<n>:        frames per second, also ones that are no setting (0 = the highest of the display).
//                      Rates other than 30 and 60 need the display pacer (not PGR4_PACER=0).
// PGR4_INTERVAL=<n>:   present interval (1 = 60 fps, 2 = the game's own 30 fps). Without both `fps` in
//                      the settings file decides.

#include "generated/default/pgr4_funcs.h"
#include "live.h"
#include "settings.h"

#include <atomic>
#include <rex/memory/mapped_ptr.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

u32 Load32(const u8* p) { return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3]; }

// Offset in bytes of a texel in a tiled 2D 32-bit-per-pixel surface.
u32 TiledOffset32(u32 x, u32 y, u32 pitch) {
  const u32 log_bpp = 2;
  const u32 aligned = (pitch + 31) & ~31u;
  const u32 macro = ((x >> 5) + (y >> 5) * (aligned >> 5)) << (log_bpp + 7);
  const u32 micro = ((x & 7) + ((y & 6) << 2)) << log_bpp;
  const u32 off = macro + ((micro & ~15u) << 1) + (micro & 15) + ((y & 8) << (3 + log_bpp)) +
                  ((y & 1) << 4);
  return ((off & ~511u) << 3) + ((off & 448) << 2) + (off & 63) + ((y & 16) << 7) +
         (((((y & 8) >> 2) + (x >> 3)) & 3) << 6);
}

}  // namespace

// Reads a 32-bit tiled or linear frame buffer. `fetch`: its texture fetch constant.
bool Pgr4ReadFrameBuffer(const u8* base, const u32 fetch[6], std::vector<u8>& rgba, u32& width,
                         u32& height) {
  const u32 pitch = ((fetch[0] >> 22) & 0x1FF) << 5, tiled = fetch[0] >> 31;
  const u32 format = fetch[1] & 0x3F, endian = (fetch[1] >> 6) & 3, addr = fetch[1] & 0xFFFFF000u;
  width = (fetch[2] & 0x1FFF) + 1, height = ((fetch[2] >> 13) & 0x1FFF) + 1;
  if (width > 4096 || height > 4096) return false;
  // The 0xE0000000 view of physical memory starts one 4 KB page in.
  const u32 physical = (addr & 0x1FFFFFFFu) + (addr >= 0xE0000000u ? 0x1000u : 0u);
  const u8* src = base + (0xA0000000u | physical);
  rgba.resize(size_t(width) * height * 4);
  for (u32 y = 0; y < height; ++y) {
    for (u32 x = 0; x < width; ++x) {
      const u32 off = tiled ? TiledOffset32(x, y, pitch) : (y * pitch + x) * 4;
      u32 v = Load32(src + off);
      if (endian == 0) v = __builtin_bswap32(v);
      u8* o = &rgba[(size_t(y) * width + x) * 4];
      if (format == 7 || format == 54) {  // 2_10_10_10
        o[0] = u8((v >> 22) & 0xFF), o[1] = u8((v >> 12) & 0xFF), o[2] = u8((v >> 2) & 0xFF);
      } else {
        o[0] = u8(v >> 16), o[1] = u8(v >> 8), o[2] = u8(v);
      }
      o[3] = 255;
    }
  }
  return true;
}

namespace {

void DumpFrame(const u8* base, u32 fetch_ea, const std::string& path) {
  u32 fetch[6], w, h;
  for (int i = 0; i < 6; ++i) fetch[i] = Load32(base + fetch_ea + 4 * i);
  std::vector<u8> rgba;
  if (!Pgr4ReadFrameBuffer(base, fetch, rgba, w, h)) return;
  if (std::FILE* out = std::fopen(path.c_str(), "wb")) {
    std::fprintf(out, "P6\n%u %u\n255\n", w, h);
    for (size_t i = 0; i < rgba.size(); i += 4) std::fwrite(&rgba[i], 1, 3, out);
    std::fclose(out);
    std::fprintf(stderr, "PGR4 dump %s: %ux%u\n", path.c_str(), w, h);
  }
}

}  // namespace

void Pgr4OnSwap(PPCRegister& r4) {
  static const char* shot_dir = std::getenv("PGR4_SHOT_DIR");
  static std::FILE* stats =
      std::getenv("PGR4_STATS") ? std::fopen(std::getenv("PGR4_STATS"), "w") : nullptr;
  static const auto start = Clock::now();
  static auto last = start, second = start;
  static u32 frames = 0;
  static u64 total = 0;
  static double worst = 0;
  const auto now = Clock::now();
  worst = std::max(worst, std::chrono::duration<double, std::milli>(now - last).count());
  last = now;
  ++frames, ++total;
  if (now - second >= std::chrono::seconds(1)) {
    if (stats) {
      std::fprintf(stats, "%.1f %u %.1f\n", std::chrono::duration<double>(now - start).count(),
                   frames, worst);
      std::fflush(stats);
    }
    second = now, frames = 0, worst = 0;
  }
  if (shot_dir && !pgr4::gfx::LiveRenderer() && total % 10 == 0) {
    const std::filesystem::path want = std::filesystem::path(shot_dir) / "want";
    std::error_code ec;
    if (std::filesystem::exists(want, ec)) {
      std::string name;
      { std::ifstream(want) >> name; }
      std::filesystem::remove(want, ec);
      if (!name.empty()) {
        DumpFrame(rex::ppc::GetBoundThread().base, r4.u32,
                  (std::filesystem::path(shot_dir) / (name + ".ppm")).string());
      }
    }
  }
}

void Pgr4PresentInterval(PPCRegister& r10) {
  r10.u64 = pgr4::StartInterval();
  if (auto* live = pgr4::gfx::LiveRenderer()) r10.u64 = live->PresentInterval(r10.u32);
}

// The slot can only ever hold the address the C library keeps at 0x82BE4018. Anything else is reported
// and replaced: the call that follows would end the game.
void Pgr4ThreadDataGetter(PPCRegister& r3, PPCRegister& r13) {
  const u8* base = rex::ppc::GetBoundThread().base;
  const u32 right = Load32(base + 0x82BE4018);
  if (r3.u32 == right) [[likely]] return;
  const u32 slot = Load32(base + 0x82A4CC8C), tls = Load32(base + r13.u32);
  std::fprintf(stderr, "PGR4 thread data: got %08X, expected %08X, slot %u, r13 %08X tls %08X\n",
               r3.u32, right, slot, r13.u32, tls);
  r3.u64 = right;
}

// The game's threads keep a pointer to themselves in a slot made on first use, by a check that is not
// safe between threads: it is marked as made before it is. A second thread starting in that moment
// uses slot 0, which is the C library's. So one thread at a time.
REX_EXTERN(__imp__sub_8286BEF8);
REX_HOOK_RAW(sub_8286BEF8) {
  static std::mutex mutex;
  std::lock_guard<std::mutex> lock(mutex);
  __imp__sub_8286BEF8(ctx, base);
}

namespace {

bool NativeMemEnabled() {
  static const bool on = [] {
    const char* e = std::getenv("PGR4_NATIVE_MEM");
    return !(e && *e == '0');
  }();
  return on;
}

// True when [addr, addr + len) stays inside one contiguous host mapping (no 32-bit wrap
// and no crossing of the 0xE0000000 physical alias boundary where macOS adds +0x1000).
inline bool ContiguousGuestRange(u32 addr, u32 len) noexcept {
  if (len == 0) return true;
  const u64 end = u64(addr) + u64(len);
  if (end > 0x100000000ull) return false;
  if (addr < 0xE0000000u && end > 0xE0000000ull) return false;
  return true;
}

}  // namespace

// XDK CRT memcpy (1,200 static call sites in disc executable).
// Uses std::memmove on host memory when both ranges are contiguous; falls back to the
// recompiled implementation if disabled (PGR4_NATIVE_MEM=0) or straddling 0xE0000000.
REX_EXTERN(__imp__sub_828A3790);
REX_HOOK_RAW(sub_828A3790) {
  const u32 dst = ctx.r3.u32, src = ctx.r4.u32, len = ctx.r5.u32;
  if (!NativeMemEnabled() || !ContiguousGuestRange(dst, len) || !ContiguousGuestRange(src, len)) {
    __imp__sub_828A3790(ctx, base);
    return;
  }
  if (len != 0) {
    u8* d = base + dst + rex::memory::detail::PhysicalHostOffset(dst);
    const u8* s = base + src + rex::memory::detail::PhysicalHostOffset(src);
    std::memmove(d, s, len);
  }
}

// XDK CRT memset (506 static call sites in disc executable).
REX_EXTERN(__imp__sub_828A4690);
REX_HOOK_RAW(sub_828A4690) {
  const u32 dst = ctx.r3.u32, len = ctx.r5.u32;
  if (!NativeMemEnabled() || !ContiguousGuestRange(dst, len)) {
    __imp__sub_828A4690(ctx, base);
    return;
  }
  if (len != 0) {
    u8* d = base + dst + rex::memory::detail::PhysicalHostOffset(dst);
    std::memset(d, int(ctx.r4.u32 & 0xFFu), len);
  }
}

namespace {

float LoadF(const u8* p) {
  const u32 v = Load32(p);
  float f;
  std::memcpy(&f, &v, 4);
  return f;
}

void StoreF(u8* p, float f) {
  u32 v;
  std::memcpy(&v, &f, 4);
  p[0] = u8(v >> 24), p[1] = u8(v >> 16), p[2] = u8(v >> 8), p[3] = u8(v);
}

}  // namespace

// Moves one loose body part of a car, once per frame. +224: it swings between two points, +96 and +208.
// Some cars have no second point in their data (the Lotus Esprit): it is then the car's origin, and the
// values made from both points follow. +148: length, +128: direction, +112: the axis across it.
REX_EXTERN(__imp__sub_8241BDA8);
REX_HOOK_RAW(sub_8241BDA8) {
  u8* p = base + ctx.r3.u32 + rex::memory::detail::PhysicalHostOffset(ctx.r3.u32);
  const auto close = [&](u32 offset) { return std::fabs(LoadF(p + offset)) < 20.0f; };  // metres, false for NaN
  if (p[224] && !(close(208) && close(212) && close(216))) {
    const float x = -LoadF(p + 96), y = -LoadF(p + 100), z = -LoadF(p + 104);
    const float length = std::sqrt(x * x + y * y + z * z), across = std::sqrt(x * x + z * z);
    if (length > 0.01f && across > 0.01f) {
      const float values[][2] = {{208, 0}, {212, 0}, {216, 0}, {220, 0}, {148, length},
                                 {128, x / length}, {132, y / length}, {136, z / length}, {140, 0},
                                 {112, -z / across}, {116, 0}, {120, x / across}, {124, 0}};
      for (const auto& v : values) StoreF(p + u32(v[0]), v[1]);
      static bool told = false;
      if (!told) std::fprintf(stderr, "PGR4: a car part without a second point, length %g\n", length);
      told = true;
    }
  }
  __imp__sub_8241BDA8(ctx, base);
}

// The highest ground around a point: r3 = the map of 16 m squares (+0: squares, +16: its corner), r4 = the
// point, f1 = radius. A point far outside every map has no ground, there is no need to visit its squares.
REX_EXTERN(__imp__sub_822A53E0);
REX_HOOK_RAW(sub_822A53E0) {
  const auto at = [&](u32 guest) { return base + guest + rex::memory::detail::PhysicalHostOffset(guest); };
  const u8* map = at(ctx.r3.u32);
  if (const u32 squares = Load32(map)) {
    const u8* point = at(ctx.r4.u32 & ~15u);
    const float scale = LoadF(at(squares) + 24), radius = float(ctx.f1.f64);
    const auto inside = [&](u32 i) {
      return (std::fabs(LoadF(point + i) - LoadF(map + 16 + i)) + std::fabs(radius)) * std::fabs(scale) < 1e6f;
    };
    if (!inside(0) || !inside(8)) {
      ctx.f1.f64 = LoadF(base + 0x82000FB0);  // what it returns without ground
      return;
    }
  }
  __imp__sub_822A53E0(ctx, base);
}

// The sound engine's command queue: the message before its counter, the counter before its message.
void Pgr4SoundQueueWrite() { std::atomic_thread_fence(std::memory_order_release); }
void Pgr4SoundQueueRead() { std::atomic_thread_fence(std::memory_order_acquire); }

// A car's textures before the mark that they are loaded, the mark before its textures.
void Pgr4CarLoaded() { std::atomic_thread_fence(std::memory_order_release); }
void Pgr4CarRead() { std::atomic_thread_fence(std::memory_order_acquire); }
