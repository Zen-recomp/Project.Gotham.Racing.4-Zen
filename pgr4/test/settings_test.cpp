// clang++ -std=c++20 settings_test.cpp ../src/settings.cpp && run it in a scratch folder
#include "../src/pad_filter.h"
#include "../src/settings.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>

#define CHECK(x) \
  if (!(x)) return std::printf("FAILED line %d: %s\n", __LINE__, #x), 1

using namespace pgr4;
using Upscaler = gfx::GraphicsSettings::Upscaler;

static int TestText() {
  Settings s = ParseSettings("");
  CHECK(s.graphics.render_scale == 1 && s.graphics.msaa == 0 && s.graphics.anisotropy == 0);
  CHECK(s.graphics.upscaler == Upscaler::kBilinear && s.graphics.hd_textures);
  CHECK(s.player_name == "Zen" && ParseSettings("player_name= Max_1! P. 23456789\n").player_name == "Max_1 P. 234567");
  CHECK(ParseSettings("player_name=  \n").player_name == "Zen");
  CHECK(s.fps == 60 && s.fullscreen && s.game_root.empty() && s.hd_pack.empty() && !s.menu_opened);

  s = ParseSettings(
      "\xEF\xBB\xBFrender_scale = 1.5 \r\n# msaa=1\r\nmsaa=4\r\nanisotropy=16\nupscaler=metalfx\n"
      "hd_textures=0\nfps=30\nfullscreen=0\ngame_root=/a b/c=d\nhd_pack=/x.pak");
  CHECK(s.graphics.render_scale == 1.5f && s.graphics.msaa == 4 && s.graphics.anisotropy == 16);
  CHECK(s.graphics.upscaler == Upscaler::kMetalFXSpatial && !s.graphics.hd_textures);
  CHECK(s.fps == 30 && !s.fullscreen && s.game_root == "/a b/c=d" && s.hd_pack == "/x.pak");

  // bad values mean the default
  s = ParseSettings("render_scale=9\nmsaa=3\nanisotropy=1\nupscaler=best\nhd_textures=yes\nfps=60x\nfullscreen=\n=5\nmsaa");
  CHECK(s.graphics.render_scale == 1 && s.graphics.msaa == 0 && s.graphics.anisotropy == 0);
  CHECK(s.graphics.upscaler == Upscaler::kBilinear && s.graphics.hd_textures && s.fps == 60 && s.fullscreen);
  CHECK(ParseSettings("render_scale=nan").graphics.render_scale == 1);
  CHECK(ParseSettings("render_scale=1.5abc").graphics.render_scale == 1);
  CHECK(ParseSettings("msaa=2\nmsaa=4").graphics.msaa == 4 && ParseSettings("msaa=2\nmsaa=9").graphics.msaa == 0);

  CHECK(!ParseSettings("").picture_fill && !ParseSettings("picture=fit").picture_fill);
  CHECK(ParseSettings("picture=fill").picture_fill && !ParseSettings("picture=fill\npicture=wide").picture_fill);

  // unknown keys, comments and order stay
  CHECK(MergeSettings("# hi\r\nzzz=1\r\n\r\nmsaa = 2\nfps=30", {{"msaa", "4"}, {"anisotropy", "8"}}) ==
        "# hi\nzzz=1\n\nmsaa=4\nfps=30\nanisotropy=8\n");
  CHECK(MergeSettings("", {{"msaa", "4"}}) == "msaa=4\n");
  return 0;
}

static int TestFile() {
  const std::filesystem::path dir = "settings_test_dir", path = dir / "deeper" / "settings.ini";
  std::filesystem::remove_all(dir);
  CHECK(LoadSettings(path).fps == 60);
  gfx::GraphicsSettings g;
  g.render_scale = 1.25f, g.msaa = 1, g.anisotropy = 2, g.upscaler = Upscaler::kMetalFXSpatial, g.hd_textures = false;
  CHECK(SaveSettings(path, {{"fps", "30"}, {"other", "kept"}}));  // the launcher
  CHECK(SaveSettings(path, GraphicsValues(g)));                   // the game
  const Settings s = LoadSettings(path);
  CHECK(s.fps == 30 && s.graphics.render_scale == 1.25f && s.graphics.msaa == 1 && s.graphics.anisotropy == 2);
  CHECK(s.graphics.upscaler == Upscaler::kMetalFXSpatial && !s.graphics.hd_textures);
  {
    std::ifstream in(path);
    const std::string text(std::istreambuf_iterator<char>(in), {});
    CHECK(text.find("other=kept\n") != text.npos);
  }
  CHECK(std::distance(std::filesystem::directory_iterator(path.parent_path()), {}) == 1);  // no temporary file
  CHECK(!SaveSettings(dir, {{"fps", "30"}}));  // a folder is in the way
  CHECK(HdPackPath({}, path) == path.parent_path() / "textures_hd.pak");
  Settings with_pack;
  with_pack.hd_pack = "/packs/x.pak";
  CHECK(HdPackPath(with_pack, path) == std::filesystem::path("/packs/x.pak"));
#ifdef _WIN32
  _putenv_s("PGR4_SETTINGS", path.string().c_str());
#else
  setenv("PGR4_SETTINGS", path.c_str(), 1);
#endif
  CHECK(SettingsPath() == path && (std::getenv("PGR4_INTERVAL") || StartInterval() == 2));
  std::filesystem::remove_all(dir);
  return 0;
}

static int TestPad() {
  using namespace pad;
  PadFilter f;
  uint64_t t = 1000;
  bool open = false;
  const auto poll = [&](uint16_t buttons, bool menu = false, uint8_t gas = 0) {
    PadInput p;
    p.buttons = buttons, p.right_trigger = gas;
    t += 16;
    open = f.Apply(p, menu, t);
    return p;
  };
  // the combination: the game sees neither button, also after the menu closes
  CHECK(poll(kBack).buttons == 0 && poll(kBack | kY).buttons == 0 && open);
  CHECK(poll(kBack | kY).buttons == 0 && !open);
  CHECK(poll(kBack | kY, true).buttons == 0 && poll(kB, true, 255) == PadInput{});
  const PadInput closed = poll(kB | kA, false, 200);  // closed with B while driving on
  CHECK(closed.buttons == 0 && closed.right_trigger == 200);
  CHECK(poll(kA).buttons == 0 && poll(0).buttons == 0 && poll(kB).buttons == kB && poll(0).buttons == 0);
  // closed with the combination, before the game has seen its Y: it does not open again
  poll(0, true), poll(kBack, true);
  CHECK(poll(kBack | kY).buttons == 0 && !open && poll(kBack | kY).buttons == 0 && !open);
  CHECK(poll(0).buttons == 0 && poll(0).buttons == 0);
  // BACK alone: a short press arrives when it is released
  CHECK(poll(kBack).buttons == 0 && poll(kBack).buttons == 0 && poll(0).buttons == kBack);
  int polls = 1;
  while (poll(0).buttons == kBack) ++polls;
  CHECK(polls >= 5 && polls <= 8);
  // held: arrives after the delay and stays
  poll(kBack);
  t += PadFilter::kBackDelayMs;
  CHECK(poll(kBack).buttons == kBack && poll(kBack).buttons == kBack && poll(0).buttons == 0);
  // Y alone and Y before BACK are the game's
  CHECK(poll(kY).buttons == kY && !open && poll(kY | kBack).buttons == kY && !open);
  // everything else is untouched
  poll(0);
  t += 1000;
  CHECK(poll(0).buttons == 0 && poll(kA | kUp, false, 9).buttons == (kA | kUp));
  return 0;
}

int TestRate() {
  const auto is = [](Rate r, uint32_t interval, double fps) { return r.interval == interval && r.fps == fps; };
  CHECK(is(ChooseRate(nullptr, nullptr, 30), 2, 30) && is(ChooseRate("", "", 60), 1, 60));
  CHECK(is(ChooseRate(nullptr, nullptr, 90), 1, 90) && is(ChooseRate(nullptr, nullptr, 0), 1, 0));
  CHECK(is(ChooseRate(nullptr, "2", 120), 2, 30) && is(ChooseRate(nullptr, "1", 30), 1, 60));
  CHECK(is(ChooseRate("30", "1", 60), 2, 30) && is(ChooseRate("25", nullptr, 30), 1, 25));
  CHECK(is(ChooseRate("45", "2", 30), 1, 45) && is(ChooseRate("0", nullptr, 30), 1, 0));
  CHECK(is(ChooseRate("x", nullptr, 90), 1, 90) && is(ChooseRate("-5", "2", 60), 2, 30));
  CHECK(Above60({1, 0}) && Above60({1, 90}) && !Above60({1, 60}) && !Above60({2, 30}) && !Above60({1, 45}));
  return 0;
}

int main() {
  if (TestRate() || TestText() || TestFile() || TestPad()) return 1;
  std::printf("settings: passed\n");
}
