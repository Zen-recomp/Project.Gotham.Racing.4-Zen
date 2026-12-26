// pgr4 - what the game sees of one controller: nothing while the settings menu is open, and neither
// button of the combination that opens it (hold BACK, press Y).
//
// The game acts on BACK by itself, so BACK is held back for a moment: with Y it opens the menu and the
// game never sees it. Released before that it reaches the game as a short press; held longer it is
// passed on. Buttons that are down when the menu closes stay hidden until they are released.
#pragma once

#include <cstdint>

namespace pgr4 {

struct PadInput {
  uint16_t buttons = 0;
  uint8_t left_trigger = 0, right_trigger = 0;
  int16_t lx = 0, ly = 0, rx = 0, ry = 0;
  bool operator==(const PadInput&) const = default;
};

namespace pad {
inline constexpr uint16_t kUp = 1, kDown = 2, kLeft = 4, kRight = 8, kBack = 0x20, kA = 0x1000,
                          kB = 0x2000, kY = 0x8000;
}

class PadFilter {
 public:
  static constexpr uint32_t kBackDelayMs = 400, kBackTapMs = 100;

  // Changes `state` to what the game should see. Returns true when the menu should open.
  bool Apply(PadInput& state, bool menu_open, uint64_t now_ms) {
    const uint16_t raw = state.buttons;
    uint16_t pressed = raw & ~before_;
    before_ = raw;
    if (menu_open) {
      hidden_ = raw, back_waits_ = false, tap_until_ = 0;
      was_open_ = true;
      state = {};
      return false;
    }
    if (was_open_) {  // what is down now closed it, the same combination included
      hidden_ = raw, pressed = 0;
      was_open_ = false;
    }
    hidden_ &= raw;
    bool open = false;
    if ((raw & pad::kBack) && (pressed & pad::kY)) {
      open = true;
      hidden_ |= pad::kBack | pad::kY;
      back_waits_ = false, tap_until_ = 0;
    } else if (pressed & pad::kBack) {
      back_waits_ = true, back_since_ = now_ms;
    }
    uint16_t seen = raw & ~hidden_;
    if (back_waits_) {
      if (!(raw & pad::kBack)) {
        back_waits_ = false, tap_until_ = now_ms + kBackTapMs;
      } else if (now_ms - back_since_ >= kBackDelayMs) {
        back_waits_ = false;
      } else {
        seen &= ~pad::kBack;
      }
    }
    if (now_ms < tap_until_) seen |= pad::kBack;
    state.buttons = seen;
    return open;
  }

 private:
  uint16_t before_ = 0, hidden_ = 0;
  bool back_waits_ = false, was_open_ = false;
  uint64_t back_since_ = 0, tap_until_ = 0;
};

}  // namespace pgr4
