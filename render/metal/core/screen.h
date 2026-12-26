// The picture on the player's screen: where it goes, what the log says about it, and the few numbers the
// settings menu and the renderer tell each other. Plain C++20, no platform headers.
#pragma once

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

#include "graphics_settings.h"

namespace pgr4::metal {

// Lock-free, one renderer per process.
struct ScreenLink {
  std::atomic<bool> fill{false};         // menu -> renderer: stretch the picture over the black bars
  std::atomic<uint64_t> drawable{0};     // renderer -> menu: width << 32 | height in real pixels, 0 = not known
  std::atomic<uint32_t> frame_draws{0};  // renderer -> menu: draw calls of the last frame
};
inline ScreenLink g_screen;

struct PicturePlacement {
  uint32_t width = 0, height = 0;                       // in pixels of the drawable
  float scale[2] = {1, 1}, offset[2] = {0, 0};          // the same as parts of the drawable
};

// Whole picture in its own shape with black bars, or stretched over everything.
inline PicturePlacement PlacePicture(uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h, bool fill) {
  PicturePlacement p;
  if (fill) {
    p.width = dst_w, p.height = dst_h;
    return p;
  }
  ComputeLetterboxSize(src_w, src_h, dst_w, dst_h, p.width, p.height);
  const float dst_aspect = float(dst_w) / std::max(float(dst_h), 1.0f);
  const float src_aspect = float(src_w) / std::max(float(src_h), 1.0f);
  if (dst_aspect >= src_aspect) {
    p.scale[0] = src_aspect / dst_aspect;
  } else {
    p.scale[1] = dst_aspect / src_aspect;
  }
  p.offset[0] = 0.5f * (1.0f - p.scale[0]);
  p.offset[1] = 0.5f * (1.0f - p.scale[1]);
  return p;
}

// The render scale at which the game's 16:9 picture has exactly the pixels it covers on this screen.
inline float ScreenRenderScale(uint32_t drawable_w, uint32_t drawable_h) {
  if (!drawable_w || !drawable_h) return 0;
  uint32_t w = 0, h = 0;
  ComputeLetterboxSize(1280, 720, drawable_w, drawable_h, w, h);
  return float(h) / 720.0f;
}

// The game shifts some full-screen pictures by half of its own pixel, as Direct3D 9 needs it. Above 720p that
// is more than half a rendered pixel, so nothing covers the first ones at the left and top. How many to
// replace by their neighbour; one more after a sharpening upscaler, which spreads them.
inline float UncoveredEdge(uint32_t picture_w, uint32_t game_w, bool upscaled) {
  if (!game_w || picture_w <= game_w) return 0;
  const float scale = float(picture_w) / float(game_w);
  return std::ceil(scale) + (upscaled ? std::ceil(scale) : 0.0f);
}

struct ScreenShape {
  double points_w = 0, points_h = 0, scale = 1;  // the window's layer
  uint32_t drawable_w = 0, drawable_h = 0;
  uint32_t picture_w = 0, picture_h = 0;         // the part of the drawable the game's picture covers
  uint32_t rendered_w = 0, rendered_h = 0;       // what the game's picture was rendered at
  bool operator==(const ScreenShape&) const = default;

  // The drawable has all the real pixels of the window. One pixel of rounding is allowed.
  bool FullPixels() const {
    return std::fabs(points_w * scale - drawable_w) <= 1 && std::fabs(points_h * scale - drawable_h) <= 1;
  }
  std::string Line() const {
    char text[256];
    std::snprintf(text, sizeof text,
                  "pgr4-metal: screen %.0fx%.0f scale %g drawable %ux%u picture %ux%u rendered %ux%u%s",
                  points_w, points_h, scale, drawable_w, drawable_h, picture_w, picture_h, rendered_w,
                  rendered_h, FullPixels() ? "" : " (the drawable does not fit the window)");
    return text;
  }
};

// Says when to write the line: at the first frame, then for changes, looking twice a second at 60 fps, so
// dragging a window edge does not flood the log.
class ScreenLog {
 public:
  static constexpr uint32_t kEvery = 30;
  bool Due() { return frame_++ % kEvery == 0; }
  bool Changed(const ScreenShape& now) {
    if (logged_ && now == last_) return false;
    last_ = now, logged_ = true;
    return true;
  }

 private:
  ScreenShape last_;
  bool logged_ = false;
  uint32_t frame_ = 0;
};

}  // namespace pgr4::metal
