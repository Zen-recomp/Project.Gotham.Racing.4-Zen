// pgr4 - the graphics settings menu: its state, its keys and its look. Knows ImGui and nothing of the
// runtime; menu_ui.cpp puts it into the game.
#pragma once

#include "../../render/frame_api.h"
#include "pad_filter.h"

#include <cstdint>
#include <string>

struct ImFont;

namespace pgr4 {

struct MenuFonts {
  ImFont *title = nullptr, *text = nullptr;  // null: ImGui's own
};
// Adds the menu's fonts to the current ImGui context, from the system's folders. Outside a frame.
// `east_asian`: the text font also gets Japanese, Korean and Chinese letters (macOS only).
MenuFonts LoadMenuFonts(bool east_asian = false);

// What the buttons are called on the player's controller.
struct PadNames {
  const char *accept = "A", *cancel = "B";
  const char *hold = "Back", *press = "Y";  // together they open the menu
};

// What opened the menu.
enum class OpenedBy { kPad, kF1, kM };

// True for the highest choice this screen can show in full, or a value from the file that fits it exactly. A Mac
// often draws a little larger than its panel: 2880x1800 for the 2560x1600 of a MacBook Air. That is 1440p too.
// `value` and `screen_scale` are render scales.
bool IsThisScreen(float value, float screen_scale);

class GraphicsMenu {
 public:
  struct Input {
    bool up = false, down = false, left = false, right = false, accept = false, close = false;
  };
  enum class Result { kNothing, kChanged, kClose, kQuit };

  gfx::GraphicsSettings settings;
  bool has_hd_pack = false;
  bool fill = false;       // the picture is stretched over the black bars
  float screen_scale = 0;  // the render scale that fills this screen's pixels (core/screen.h), 0 = not known

  // Buttons that are down now, and the key that opened the menu, count only after they were released.
  void Open(OpenedBy by);
  // Keys of this ImGui frame and the controller, with repeat for up and down.
  Input ReadInput(const PadInput& pad, double now_seconds);
  Result Update(const Input& input);
  void Draw(const MenuFonts& fonts, const PadNames& names) const;

  int row() const { return row_; }

 private:
  int row_ = 0;
  bool armed_ = false;     // "Quit game" was pressed once: the next press quits
  bool pad_used_ = false;  // the key names shown are those of the last used device
  OpenedBy held_ = OpenedBy::kPad;  // a key: it opened the menu and is still down
  uint16_t pad_before_ = 0;
  double repeat_at_ = 0;
};

// The note that tells how to open the menu, at every start until the player has opened it once.
void DrawMenuHint(const MenuFonts& fonts, const PadNames& names, float alpha);

// When the note is on screen. The game starts with about half a minute of films (15 draw calls a frame) and
// black loading screens, so it waits for the title screen (over 300), then stays kShow seconds.
class HintClock {
 public:
  static constexpr double kShow = 8, kFade = 0.3;
  static constexpr double kGiveUp = 60;  // no draw calls known (another renderer): show it by then
  static constexpr uint32_t kSceneDraws = 100;
  // Once per ImGui frame. 0 = not yet, below 0 = over.
  float Update(double now_seconds, uint32_t frame_draws);

 private:
  double first_ = -1, scene_ = -1, last_ = 0, shown_ = 0;
  bool showing_ = false;
};

}  // namespace pgr4
