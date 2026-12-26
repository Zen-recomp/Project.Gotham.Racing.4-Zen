// pgr4 - the player's settings file, shared by the game and the launcher.
// Lines key=value and # comments. A missing or bad value means the default. Writing re-reads the file
// and changes only the given keys, so comments, unknown keys and the launcher's values stay.
#pragma once

#include "../../render/frame_api.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pgr4 {

inline constexpr std::string_view kPlayerName = "Zen";

struct Settings {
  gfx::GraphicsSettings graphics;
  uint32_t fps = 60;  // 30, 60, 90, 120, or 0 = the highest rate of the display
  bool fullscreen = true;
  std::string game_root, hd_pack;
  bool menu_opened = false;  // the game's own key: the player has opened the settings menu, so the hint can stop
  std::string player_name{kPlayerName};  // what the game calls the player: at most 15 letters, digits, spaces, - _ .
  bool picture_fill = false;  // picture = fit | fill: stretch the picture over the black bars
};

using SettingValues = std::vector<std::pair<std::string, std::string>>;

// PGR4_SETTINGS, or the player's folder.
std::filesystem::path SettingsPath();

Settings ParseSettings(std::string_view text);
Settings LoadSettings(const std::filesystem::path& path);

// `text` with these keys set. Exposed for the test.
std::string MergeSettings(std::string_view text, const SettingValues& values);
bool SaveSettings(const std::filesystem::path& path, const SettingValues& values);
SettingValues GraphicsValues(const gfx::GraphicsSettings& graphics);

// The HD texture pack that would be used, whether or not it exists.
std::filesystem::path HdPackPath(const Settings& settings, const std::filesystem::path& settings_file);

struct Rate {
  uint32_t interval = 1;  // the present interval to ask for: 2 = the game's own 30 fps, else 1
  double fps = 60;        // the rate to present at, 0 = the highest of the display
};
// PGR4_FPS=<n> (tests, also rates that are no setting), else PGR4_INTERVAL=<n>, else the setting.
Rate ChooseRate(const char* fps_env, const char* interval_env, uint32_t setting);

// Read once; safe to call while static variables are being initialised.
const Rate& StartRate();
uint32_t StartInterval();
inline bool Above60(const Rate& rate) { return rate.fps == 0 || rate.fps > 60; }

}  // namespace pgr4
