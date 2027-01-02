// pgr4 - puts the settings menu into the running game: the keys M and F1, BACK + Y, the note at
// the start, and the controller, which the game does not see while the menu is open.
#pragma once

#include "../../render/frame_api.h"

#include <rex/kernel/types/content.h>
#include <rex/utility.h>

#include <atomic>
#include <memory>

namespace rex::hid {
class IInputSystem;
}
namespace rex::ui {
class IUISystem;
}

namespace pgr4 {

// UI thread, before the title starts and again when it is restarted. Needs a window. `language` is the game's,
// for the letters of the SDK's popups.
void StartMenu(rex::ui::IUISystem& ui, rex::hid::IInputSystem& input, rex::kernel::XLanguage language);
// UI thread, before the UI system goes away. Afterwards no other thread uses it.
void StopMenu();

// The UI system between the two calls above, else null. UI thread only.
rex::ui::IUISystem* MenuUi();
// Any thread, never waits: runs `fn` on the UI thread. False: there is no UI any more.
bool PostToUi(rex::MoveOnlyFunction<void()> fn);

// The game's side of the overlays (menu, note, the SDK's own dialogs) on a renderer of ours. The game
// thread never waits for the UI thread: it asks for a picture and shows it when it is there, one frame
// later. So quitting, a hidden window or a window being dragged cannot block the game.
class OverlayPump {
 public:
  OverlayPump();
  // Render thread, once per Swap: what to give to IBackend::SetOverlay.
  std::shared_ptr<const gfx::OverlayFrame> Next();

 private:
  struct Shared;  // also held by the work posted to the UI thread
  std::shared_ptr<Shared> shared_;
  std::shared_ptr<const gfx::OverlayFrame> last_;  // the picture on screen, without its textures
  uint32_t idle_ = 0, trailing_ = 0;
};

}  // namespace pgr4
