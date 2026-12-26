// pgr4 - the running game on the native renderer: forwards the hooks' calls to an IBackend and tells
// it when the game changes memory the backend has copied.
//
// PGR4_LIVE=0:           off (the stock graphics driver shows the picture).
// PGR4_PACER=0:          the game waits for the runtime's vblank timer instead of the display.
// PGR4_LIVE_LOG=<file>:  one line per second with times and counts.
// PGR4_TIME_CHECK=1:     and one that compares the game's own time with real time.
#pragma once

#include "../../render/frame_api.h"

#include "frame_time.h"
#include "menu_ui.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace rex::kernel {
class GuestAddressSpace;
}

namespace pgr4::gfx {

struct MemoryRange {
  uint32_t address = 0, size = 0;
  bool texture = false;
};

#ifdef PGR4_METAL
class Live {
 public:
  // Call before the title starts. `layer` is a CAMetalLayer, null = off screen.
  bool Start(rex::kernel::GuestAddressSpace& space, void* layer, uint32_t width, uint32_t height,
             const std::string& cache_dir);

  void Draw(const DrawCall& call, const std::vector<MemoryRange>& reads);
  void Clear(const ClearCall& call);
  void Resolve(const ResolveCall& call, uint32_t dest_bytes);
  void Swap(SwapCall call);
  // The interval the game asked for (D3D: 1 = 60 fps, 2 = 30 fps). Returns the one it should use.
  uint32_t PresentInterval(uint32_t guest);
  // Any thread: a shader the game may draw with later. Handed on at the next Swap.
  void Prepare(std::vector<uint32_t> ucode, uint64_t hash, bool pixel);
  // Any thread: used from the next Swap on.
  void SetGraphics(const GraphicsSettings& graphics);
  void Stop(bool title_loaded);

 private:
  struct Known {
    uint64_t key = 0;
    uint32_t generation = 0;
  };
  static std::pair<uint32_t, uint32_t> OnWrite(void* self, uint32_t start, uint32_t length, bool);
  void Drain();
  void Invalidate(uint32_t address, uint32_t size);
  void Ensure(const MemoryRange& range);
  void EnsureGen(const MemoryRange& range, uint32_t generation);
  void Report();

  std::unique_ptr<IBackend> backend_;
  rex::kernel::GuestAddressSpace* space_ = nullptr;
  void* watch_ = nullptr;
  uint8_t* physical_ = nullptr;
  uint32_t page_ = 4096, pages_ = 0;
  std::mutex calls_;

  std::unique_ptr<std::atomic<uint8_t>[]> armed_;
  std::atomic<uint32_t> generation_{1};
  std::mutex written_mutex_;
  std::vector<std::pair<uint32_t, uint32_t>> written_, draining_;  // first page, one past the last
  std::atomic<bool> any_written_{false};

  std::vector<Known> known_;
  struct NewShader {
    std::vector<uint32_t> ucode;
    uint64_t hash;
    bool pixel;
  };
  std::mutex new_shaders_mutex_;
  std::vector<NewShader> new_shaders_;
  std::unordered_map<uint32_t, uint32_t> resolved_;  // address, bytes

  std::mutex graphics_mutex_;
  GraphicsSettings new_graphics_;
  std::atomic<bool> graphics_changed_{false};
  OverlayPump overlays_;

  uint64_t frame_ = 1;
  bool pace_ = false;
  std::atomic<uint32_t> interval_{2};
  std::FILE* log_ = nullptr;
  double draw_ms_ = 0, swap_ms_ = 0, watch_ms_ = 0, worst_ms_ = 0;
  double before_[3] = {};  // draw, watch, swap when the previous frame ended
  BackendStats last_stats_, second_stats_;
  time::GameTime game_;  // at the last line of the log
  uint32_t frames_ = 0, faulted_ = 0, invalidations_ = 0, skipped_ = 0;
  double last_swap_ = 0, second_ = 0, start_ = 0;
};

#else
class Live {
 public:
  void Draw(const DrawCall&, const std::vector<MemoryRange>&) {}
  void Clear(const ClearCall&) {}
  void Resolve(const ResolveCall&, uint32_t) {}
  void Swap(const SwapCall&) {}
  uint32_t PresentInterval(uint32_t guest) { return guest; }
  void Prepare(std::vector<uint32_t>, uint64_t, bool) {}
  void SetGraphics(const GraphicsSettings&) {}
};
#endif

// gfx_hooks.cpp: the files of vertex_layouts.h, the one that comes with the app and the player's own.
void UseVertexLayouts(const std::string& shipped, const std::string& player);

// Null until StartLive succeeded.
Live* LiveRenderer();
#ifdef PGR4_METAL
bool StartLive(rex::kernel::GuestAddressSpace& space, void* layer, uint32_t width, uint32_t height,
               const std::string& cache_dir);
// `title_loaded` false: the runtime has already freed the game's memory.
void StopLive(bool title_loaded);
#endif

}  // namespace pgr4::gfx
