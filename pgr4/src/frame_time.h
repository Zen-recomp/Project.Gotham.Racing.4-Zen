#pragma once
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <string_view>

namespace pgr4::time {
constexpr double kConsole = 1.0 / 30.0;

constexpr bool IsEnabled(std::string_view list, std::string_view name) {
  while (!list.empty()) {
    auto end = list.find(',');
    auto token = list.substr(0, end);
    if (token == "all" || token == name) return false;
    if (end == list.npos) break;
    list.remove_prefix(end + 1);
  }
  return true;
}

struct Step {
  double seconds = kConsole;
  uint32_t ticks = 1;
  double Scale() const { return seconds * 30.0; }
  double Linear(double value) const {
    return Scale() == 1.0 ? value : value * Scale();
  }
  double Smooth(double gain) const {
    if (Scale() == 1.0 || gain == 0 || gain >= 1) return gain;
    return -std::expm1(std::log1p(-gain) * Scale());
  }
  double Inverse(double value) const {
    return Scale() == 1.0 ? value : value / Scale();
  }
  double Zoom(double input) const {
    constexpr double rate = 0.1f;
    return Scale() == 1.0 ? input : Smooth(input * rate) / rate;
  }
  uint32_t Countdown(uint32_t remaining) const {
    return remaining - std::min(remaining, ticks);
  }
};

// Positive clamped doubles have two leading zero bits. Keep the entire
// mantissa and publish the duration and tick count as one atomic snapshot.
constexpr uint64_t Pack(Step step) {
  return (std::bit_cast<uint64_t>(step.seconds) << 2) | step.ticks;
}
constexpr Step Unpack(uint64_t bits) {
  return {std::bit_cast<double>(bits >> 2), uint32_t(bits & 3u)};
}

// An eight-bit countdown emits on the tick *after* reaching zero.
// The guest tests the old count and subtracts one before inserting it.
struct CrowdDelay {
  uint32_t operand;
  bool waiting;
};
constexpr CrowdDelay Delay(uint32_t old, uint32_t ticks) {
  return {old + 1 - ticks, old >= ticks};
}
// On expiry the decremented count is -1, -2 or -3. Carry any extra
// ticks through the reset. The guest rotates this operand two bits
// farther left than the original count when replacing the field.
constexpr uint32_t ReloadOperand(uint32_t reset, uint32_t decremented) {
  return std::rotr(std::rotl(reset, 2) + 1 + decremented, 2);
}

struct Clock {
  double fraction = 0;
  double shortest = 1.0 / 120.0;  // of a frame; lower for rates above 60
  Step Advance(double elapsed) {
    const double dt = std::clamp(elapsed, shortest, 0.1);
    fraction += 30 * dt;
    auto ticks = static_cast<uint32_t>(fraction + 1e-10);
    fraction -= ticks;
    return {dt, ticks};
  }
};

// Measured once at swap, even when effects are bypassed at interval 2.
Step Current();

// For PGR4_TIME_CHECK=1: sums of the game's own frame times and of the 60 Hz race steps it ran.
struct GameTime {
  double seconds = 0;
  uint64_t steps = 0, updates = 0;
};
extern const bool checkGame;
GameTime ReadGame();

// The race code copies a pad's "pressed in this frame" bits once per rendered frame and reads them in
// 60 Hz steps. Above 60 fps a frame may have no step; the next copy must then keep a press.
struct Presses {
  uint32_t counter = 0;
  double since = -1;  // when the counter last moved
  // `steps`: the game's step counter. True: nothing has read the last copy yet. While the race stands
  // still nothing is kept, so a press in the pause menu cannot shift a gear later.
  bool Keep(uint32_t steps, double now) {
    if (steps != counter || since < 0) {
      counter = steps, since = now;
      return false;
    }
    return now - since < 0.05;
  }
};
}  // namespace pgr4::time
