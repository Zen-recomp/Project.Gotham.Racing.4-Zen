// pgr4 - the plain key that opens the settings menu: M. On a Mac's own keyboard F1 needs fn, and Tab
// is BACK in the SDK's key bindings (hid.keybind_back). M is in none of them.
#pragma once

#include <rex/input_keys.h>

namespace pgr4 {

struct MenuKeyUse {
  bool ours = false;  // the game must not see it
  bool open = false;
};

// `command`: a Cmd key is down. The SDK leaves it out of the event's modifiers, and Cmd+M is macOS's
// own "Minimize".
inline MenuKeyUse UseOfKey(const rex::InputEvent& e, bool command, bool menu_open) {
  if (e.type != rex::InputEvent::Type::kKeyDown || e.key != rex::VirtualKey::kM || command ||
      e.modifiers != rex::KeyModifiers::kNone)
    return {};
  return {.ours = true, .open = !e.repeat && !menu_open};
}

}  // namespace pgr4
