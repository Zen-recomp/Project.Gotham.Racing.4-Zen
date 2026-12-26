#include "settings.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <locale>
#include <optional>
#include <sstream>

namespace pgr4 {
namespace {

namespace fs = std::filesystem;

std::string_view Trim(std::string_view s) {
  constexpr std::string_view kSpace = " \t\r\n";
  const size_t a = s.find_first_not_of(kSpace);
  return a == s.npos ? std::string_view() : s.substr(a, s.find_last_not_of(kSpace) - a + 1);
}

// Every line of `text` without its end; no empty line after the last line feed.
std::vector<std::string_view> Lines(std::string_view text) {
  std::vector<std::string_view> lines;
  while (!text.empty()) {
    const size_t end = text.find('\n');
    lines.push_back(text.substr(0, end));
    text = end == text.npos ? std::string_view() : text.substr(end + 1);
  }
  return lines;
}

// Empty key: a comment, an empty line or something else that is no setting.
std::pair<std::string_view, std::string_view> Split(std::string_view line) {
  line = Trim(line);
  const size_t equal = line.find('=');
  if (line.empty() || line[0] == '#' || equal == line.npos) return {};
  return {Trim(line.substr(0, equal)), Trim(line.substr(equal + 1))};
}

std::string_view SkipMark(std::string_view text) {  // the mark some editors put before UTF-8
  return text.starts_with("\xEF\xBB\xBF") ? text.substr(3) : text;
}

// The whole text must be a number. Independent of the system's language.
std::optional<double> Number(std::string_view text) {
  std::istringstream in{std::string(text)};
  in.imbue(std::locale::classic());
  double value = 0;
  char rest;
  if (!(in >> value) || in >> rest) return std::nullopt;
  return value;
}

template <typename T>
void ReadChoice(std::string_view text, std::initializer_list<int> allowed, T& out) {
  const auto value = Number(text);
  for (int a : allowed)
    if (value && *value == a) out = static_cast<T>(a);
}

fs::path Utf8Path(std::string_view text) {
  return fs::path(std::u8string(text.begin(), text.end()));
}

std::optional<std::string> ReadFile(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return std::nullopt;
  return std::string(std::istreambuf_iterator<char>(in), {});
}

}  // namespace

fs::path SettingsPath() {
  if (const char* e = std::getenv("PGR4_SETTINGS"); e && *e) return Utf8Path(e);
#ifdef _WIN32
  const char* home = std::getenv("LOCALAPPDATA");
  return (home ? fs::path(home) : fs::path(".")) / "pgr4" / "settings.ini";
#else
  const char* home = std::getenv("HOME");
  return fs::path(home ? home : ".") / "Library" / "Application Support" / "pgr4" / "settings.ini";
#endif
}

Settings ParseSettings(std::string_view text) {
  // The last line of a key counts, also when its value is bad.
  const auto last = [lines = Lines(SkipMark(text))](std::string_view key) {
    std::string_view value;
    for (std::string_view line : lines)
      if (const auto [k, v] = Split(line); k == key) value = v;
    return value;
  };
  Settings s;
  if (const auto v = Number(last("render_scale")); v && *v >= 0.5 && *v <= 3)
    s.graphics.render_scale = float(*v);
  ReadChoice(last("msaa"), {0, 1, 2, 4}, s.graphics.msaa);
  ReadChoice(last("anisotropy"), {0, 2, 4, 8, 16}, s.graphics.anisotropy);
  if (last("upscaler") == "metalfx")
    s.graphics.upscaler = gfx::GraphicsSettings::Upscaler::kMetalFXSpatial;
  ReadChoice(last("hd_textures"), {0, 1}, s.graphics.hd_textures);
  ReadChoice(last("fps"), {0, 30, 60, 90, 120}, s.fps);
  ReadChoice(last("fullscreen"), {0, 1}, s.fullscreen);
  s.game_root = last("game_root");
  s.hd_pack = last("hd_pack");
  ReadChoice(last("menu_opened"), {0, 1}, s.menu_opened);
  s.picture_fill = last("picture") == "fill";
  std::string name;
  for (char c : last("player_name")) {
    const bool good = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ' ||
                      c == '-' || c == '_' || c == '.';
    if (good && name.size() < 15 && !(name.empty() && c == ' ')) name += c;
  }
  while (name.ends_with(' ')) name.pop_back();
  if (!name.empty()) s.player_name = name;
  return s;
}

Settings LoadSettings(const fs::path& path) {
  const auto text = ReadFile(path);
  return text ? ParseSettings(*text) : Settings{};
}

std::string MergeSettings(std::string_view text, const SettingValues& values) {
  std::vector<std::string> lines;
  for (std::string_view line : Lines(SkipMark(text))) {
    if (line.ends_with('\r')) line.remove_suffix(1);
    lines.emplace_back(line);
  }
  for (const auto& [key, value] : values) {
    std::string* found = nullptr;
    for (std::string& line : lines)
      if (Split(line).first == key) found = &line;
    if (!found) found = &lines.emplace_back();
    *found = key + "=" + value;
  }
  std::string out;
  for (const std::string& line : lines) out += line + "\n";
  return out;
}

bool SaveSettings(const fs::path& path, const SettingValues& values) {
  std::error_code ec;
  const auto old = ReadFile(path);
  if (!old && fs::exists(path, ec)) return false;  // there but unreadable: do not replace it
  if (path.has_parent_path()) fs::create_directories(path.parent_path(), ec);
  fs::path next = path;
  next += ".game.tmp";
  {
    std::ofstream out(next, std::ios::binary | std::ios::trunc);
    out << MergeSettings(old ? *old : std::string(), values);
    out.close();
    if (!out) {
      fs::remove(next, ec);
      return false;
    }
  }
  fs::rename(next, path, ec);
  if (!ec) return true;
  std::error_code ignored;
  fs::remove(next, ignored);
  return false;
}

SettingValues GraphicsValues(const gfx::GraphicsSettings& g) {
  std::ostringstream scale;
  scale.imbue(std::locale::classic());
  scale << g.render_scale;
  return {{"render_scale", scale.str()},
          {"msaa", std::to_string(g.msaa)},
          {"anisotropy", std::to_string(g.anisotropy)},
          {"upscaler", g.upscaler == gfx::GraphicsSettings::Upscaler::kMetalFXSpatial ? "metalfx"
                                                                                      : "bilinear"},
          {"hd_textures", g.hd_textures ? "1" : "0"}};
}

fs::path HdPackPath(const Settings& settings, const fs::path& settings_file) {
  return settings.hd_pack.empty() ? settings_file.parent_path() / "textures_hd.pak"
                                  : Utf8Path(settings.hd_pack);
}

Rate ChooseRate(const char* fps_env, const char* interval_env, uint32_t setting) {
  if (const auto v = Number(fps_env ? fps_env : ""); v && (*v == 0 || (*v >= 10 && *v <= 1000)))
    return {*v == 30 ? 2u : 1u, *v};
  if (interval_env && *interval_env) {
    const uint32_t interval = uint32_t(std::atoi(interval_env));
    return {interval, interval == 2 ? 30.0 : 60.0};
  }
  return {setting == 30 ? 2u : 1u, double(setting)};
}

const Rate& StartRate() {
  static const Rate rate = ChooseRate(std::getenv("PGR4_FPS"), std::getenv("PGR4_INTERVAL"),
                                      LoadSettings(SettingsPath()).fps);
  return rate;
}

uint32_t StartInterval() { return StartRate().interval; }

}  // namespace pgr4
