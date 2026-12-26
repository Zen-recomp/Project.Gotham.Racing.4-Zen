// The scissor rectangle of an overlay command in the target's pixels. Plain C++20.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace pgr4::metal {

struct OverlayScissor {
  uint32_t x = 0, y = 0, width = 0, height = 0;
};

// `clip`: left, top, right, bottom in display units. False: nothing of it is on the target, and Metal
// does not accept an empty or outlying rectangle.
inline bool ClipToScissor(const float clip[4], float display_w, float display_h, uint32_t target_w,
                          uint32_t target_h, OverlayScissor& out) {
  if (!(display_w > 0) || !(display_h > 0)) return false;
  const double sx = double(target_w) / display_w, sy = double(target_h) / display_h;
  const double x0 = std::clamp(std::floor(clip[0] * sx), 0.0, double(target_w));
  const double y0 = std::clamp(std::floor(clip[1] * sy), 0.0, double(target_h));
  const double x1 = std::clamp(std::ceil(clip[2] * sx), 0.0, double(target_w));
  const double y1 = std::clamp(std::ceil(clip[3] * sy), 0.0, double(target_h));
  if (!(x1 > x0) || !(y1 > y0)) return false;
  out = {uint32_t(x0), uint32_t(y0), uint32_t(x1 - x0), uint32_t(y1 - y0)};
  return true;
}

}  // namespace pgr4::metal
