// The settings menu without the game: its logic, the conversion of ImGui's draw data (textures made,
// changed, destroyed, and sent again to a new backend), and pictures of it from a small software
// rasteriser that draws the OverlayFrame the way the Metal backend does.
// Needs ImGui, which the SDK's rexbase exports. Windows: test\menu_test.bat
// usage: menu_test <folder for .ppm pictures> [background .ppm, 1280x720]
#include "../../render/metal/core/overlay_clip.h"
#include "../../render/metal/core/screen.h"
#include "../src/menu.h"
#include "../src/menu_key.h"
#include "../src/overlay_convert.h"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <tuple>
#include <vector>

#define CHECK(x) \
  if (!(x)) return std::printf("FAILED line %d: %s\n", __LINE__, #x), 1

using namespace pgr4;
using Frame = gfx::OverlayFrame;

namespace {

struct Screen {
  uint32_t w, h;
  std::vector<float> rgb;
  std::map<uint64_t, Frame::Texture> textures;

  void Draw(const Frame& f) {
    for (const auto& t : f.textures) {
      if (t.rgba.empty()) textures.erase(t.id);
      else textures[t.id] = t;
    }
    for (const auto& c : f.commands) {
      metal::OverlayScissor s;
      if (!metal::ClipToScissor(c.clip, f.display_width, f.display_height, w, h, s)) continue;
      const Frame::Texture& t = textures.at(c.texture);
      for (uint32_t i = 0; i + 2 < c.index_count; i += 3) {
        const Frame::Vertex* v[3];
        for (int k = 0; k < 3; ++k) v[k] = &f.vertices.at(c.base_vertex + f.indices.at(c.first_index + i + k));
        Triangle(f, t, s, v);
      }
    }
  }
  void Triangle(const Frame& f, const Frame::Texture& t, const metal::OverlayScissor& s, const Frame::Vertex* const v[3]) {
    double x[3], y[3];
    for (int k = 0; k < 3; ++k) x[k] = v[k]->x * w / f.display_width, y[k] = v[k]->y * h / f.display_height;
    const double area = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
    if (area == 0) return;
    const int x0 = std::max<int>(s.x, int(std::floor(std::min({x[0], x[1], x[2]}))));
    const int x1 = std::min<int>(s.x + s.width, int(std::ceil(std::max({x[0], x[1], x[2]}))));
    const int y0 = std::max<int>(s.y, int(std::floor(std::min({y[0], y[1], y[2]}))));
    const int y1 = std::min<int>(s.y + s.height, int(std::ceil(std::max({y[0], y[1], y[2]}))));
    for (int py = y0; py < y1; ++py)
      for (int px = x0; px < x1; ++px) {
        double b[3];
        bool in = true;
        for (int k = 0; k < 3 && in; ++k) {
          const int a = (k + 1) % 3, c = (k + 2) % 3;
          const double ex = x[c] - x[a], ey = y[c] - y[a], sign = area > 0 ? 1 : -1;
          b[k] = (ex * (py + 0.5 - y[a]) - ey * (px + 0.5 - x[a])) / area;
          const bool edge = sign * ey < 0 || (ey == 0 && sign * ex > 0);  // a shared edge is drawn once
          in = b[k] > 0 || (b[k] == 0 && edge);
        }
        if (!in) continue;
        double u = 0, q = 0, col[4] = {};
        for (int k = 0; k < 3; ++k) {
          u += b[k] * v[k]->u, q += b[k] * v[k]->v;
          for (int j = 0; j < 4; ++j) col[j] += b[k] * ((v[k]->rgba >> (8 * j)) & 255) / 255.0;
        }
        const double tx = u * t.width - 0.5, ty = q * t.height - 0.5;
        const int ix = int(std::floor(tx)), iy = int(std::floor(ty));
        const double fx = tx - ix, fy = ty - iy;
        for (int j = 0; j < 4; ++j) {
          const auto at = [&](int cx, int cy) {
            cx = std::clamp(cx, 0, int(t.width) - 1), cy = std::clamp(cy, 0, int(t.height) - 1);
            return t.rgba[(size_t(cy) * t.width + cx) * 4 + j] / 255.0;
          };
          col[j] *= (at(ix, iy) * (1 - fx) + at(ix + 1, iy) * fx) * (1 - fy) +
                    (at(ix, iy + 1) * (1 - fx) + at(ix + 1, iy + 1) * fx) * fy;
        }
        float* out = &rgb[(size_t(py) * w + px) * 3];
        for (int j = 0; j < 3; ++j) out[j] = float(out[j] * (1 - col[3]) + col[j] * col[3]);
      }
  }
  void Save(const std::string& path) const {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%u %u\n255\n", w, h);
    for (float v : rgb) std::fputc(int(std::clamp(v, 0.f, 1.f) * 255 + 0.5f), f);
    std::fclose(f);
    std::printf("wrote %s\n", path.c_str());
  }
};

std::vector<uint8_t> g_background;

Screen MakeScreen(uint32_t w, uint32_t h) {
  Screen s{w, h, std::vector<float>(size_t(w) * h * 3), {}};
  for (uint32_t y = 0; y < h; ++y)
    for (uint32_t x = 0; x < w; ++x)
      for (int j = 0; j < 3; ++j)
        s.rgb[(size_t(y) * w + x) * 3 + j] =
            g_background.empty() ? 0.35f + 0.3f * float(y) / float(h)
                                 : g_background[(size_t(y * 720 / h) * 1280 + x * 1280 / w) * 3 + j] / 255.f;
  return s;
}

OverlayConverter* g_converter;
MenuFonts g_fonts;

template <typename F>
std::shared_ptr<Frame> Build(float w, float h, F draw, float density = 1) {
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = {w, h}, io.DisplayFramebufferScale = {density, density}, io.DeltaTime = 1 / 60.f;
  ImGui::NewFrame();
  draw();
  ImGui::Render();
  g_converter->RenderOverlays(*ImGui::GetDrawData());
  return g_converter->Take();
}

int TestLogic() {
  GraphicsMenu m;
  using R = GraphicsMenu::Result;
  const GraphicsMenu::Input up{.up = true}, down{.down = true}, left{.left = true}, right{.right = true},
      accept{.accept = true}, close{.close = true};
  CHECK(m.Update(left) == R::kNothing && m.settings.render_scale == 1);
  for (float v : {1.5f, 2.f, 3.f}) CHECK(m.Update(right) == R::kChanged && m.settings.render_scale == v);
  CHECK(m.Update(right) == R::kNothing && m.settings.render_scale == 3);
  CHECK(m.Update(accept) == R::kChanged && m.settings.render_scale == 1);
  m.settings.render_scale = 1.25f;  // written by hand in the file
  CHECK(m.Update(left) == R::kChanged && m.settings.render_scale == 1);
  m.settings.render_scale = 1.25f;
  CHECK(m.Update(right) == R::kChanged && m.settings.render_scale == 1.5f);
  m.Update(down);
  for (int v : {1, 2, 4}) CHECK(m.Update(right) == R::kChanged && m.settings.msaa == v);
  m.Update(down);
  for (int v : {2, 4, 8, 16}) CHECK(m.Update(right) == R::kChanged && m.settings.anisotropy == v);
  m.Update(down);
  CHECK(m.Update(right) == R::kChanged && m.settings.upscaler == gfx::GraphicsSettings::Upscaler::kMetalFXSpatial);
  m.Update(down);
  CHECK(!m.fill && m.Update(right) == R::kChanged && m.fill && m.Update(right) == R::kNothing);
  CHECK(m.Update(left) == R::kChanged && !m.fill && m.Update(accept) == R::kChanged && m.fill);
  m.Update(down);
  CHECK(m.Update(accept) == R::kNothing && m.settings.hd_textures);  // not installed
  m.has_hd_pack = true;
  CHECK(m.Update(accept) == R::kChanged && !m.settings.hd_textures);
  m.Update(down);
  CHECK(m.Update(right) == R::kNothing && m.settings.msaa == 4);
  CHECK(m.Update(accept) == R::kChanged && m.settings.msaa == 0 && m.settings.render_scale == 1 && m.settings.hd_textures && !m.fill);
  m.Update(down), m.Update(down);  // past "Quit game"
  CHECK(m.row() == 0 && m.Update(up) == R::kNothing && m.row() == 7);
  CHECK(m.Update(left) == R::kNothing && m.Update(right) == R::kNothing);
  CHECK(m.Update(accept) == R::kNothing);  // armed
  CHECK(m.Update(left) == R::kNothing && m.Update(right) == R::kNothing && m.Update(accept) == R::kQuit);
  CHECK(m.Update(accept) == R::kQuit);
  CHECK(m.Update(up) == R::kNothing && m.row() == 6 && m.Update(down) == R::kNothing && m.row() == 7);
  CHECK(m.Update(accept) == R::kNothing && m.Update(accept) == R::kQuit);  // moving away disarmed it
  m.Open(OpenedBy::kPad);
  CHECK(m.row() == 0 && m.Update(up) == R::kNothing && m.Update(accept) == R::kNothing);
  m.Open(OpenedBy::kPad);
  CHECK(m.Update(up) == R::kNothing && m.Update(accept) == R::kNothing);  // Open() disarmed it
  CHECK(m.Update(accept) == R::kQuit && m.Update(close) == R::kClose);
  return 0;
}

int TestThisScreen() {
  const auto marked = [](uint32_t w, uint32_t h) {  // which of the menu's choices has the mark, 0 = none
    float found = 0;
    for (float v : {1.f, 1.5f, 2.f, 3.f})
      if (IsThisScreen(v, metal::ScreenRenderScale(w, h))) found += v;
    return found;
  };
  CHECK(marked(2880, 1800) == 2 && marked(2560, 1600) == 2 && marked(3024, 1890) == 2);
  CHECK(marked(1920, 1080) == 1.5f && marked(3840, 2160) == 3 && marked(1280, 720) == 1);
  CHECK(marked(1000, 600) == 0 && marked(0, 0) == 0);
  CHECK(IsThisScreen(2.25f, metal::ScreenRenderScale(2880, 1800)) && !IsThisScreen(1.75f, 2.25f));
  return 0;
}

int TestHintClock() {
  constexpr double kFrame = 1 / 60.0;
  double now = 50;
  const auto run = [&](HintClock& c, double seconds, uint32_t draws, double step, double& visible) {
    bool over = false;
    for (double t = 0; t < seconds && !over; t += step) {
      now += step;
      const float a = c.Update(now, draws);
      over = a < 0;
      if (a > 0) visible += step;
    }
    return over;
  };
  {
    HintClock c;
    double visible = 0;
    CHECK(!run(c, 34, 15, 1, visible) && visible == 0);     // films and black screens, looked at once a second
    CHECK(!run(c, 3, 317, 1, visible) && visible > 0);      // the title screen
    now += 5, c.Update(now, 317);                           // the game stands still: not used up
    visible = 0;
    CHECK(run(c, 20, 317, kFrame, visible));
    CHECK(visible > 7.5 && visible < 8.2);
    CHECK(c.Update(now + 1, 317) < 0);                      // it does not come back
  }
  {
    HintClock c;
    double visible = 0;
    CHECK(!run(c, 0.2, 317, kFrame, visible) && !run(c, 5, 15, kFrame, visible) && visible == 0);  // one busy moment
    CHECK(run(c, 80, 0, kFrame, visible) && visible > 7.8);  // no draw calls known
  }
  return 0;
}

// The M key while the game has the keyboard.
int TestMenuKey() {
  using Type = rex::InputEvent::Type;
  using rex::VirtualKey;
  const rex::InputEvent press{.type = Type::kKeyDown, .key = VirtualKey::kM};
  MenuKeyUse use = UseOfKey(press, false, false);
  CHECK(use.ours && use.open);
  use = UseOfKey(press, false, true);
  CHECK(use.ours && !use.open);
  rex::InputEvent e = press;
  e.repeat = true;  // held: the game does not see it, and the menu does not open again
  use = UseOfKey(e, false, false);
  CHECK(use.ours && !use.open);
  use = UseOfKey(press, true, false);  // Cmd+M
  CHECK(!use.ours && !use.open);
  for (auto modifier : {rex::KeyModifiers::kShift, rex::KeyModifiers::kCtrl, rex::KeyModifiers::kAlt}) {
    e = press, e.modifiers = modifier;
    use = UseOfKey(e, false, false);
    CHECK(!use.ours && !use.open);
  }
  e = press, e.type = Type::kKeyUp;
  CHECK(!UseOfKey(e, false, false).ours);
  for (VirtualKey key : {VirtualKey::kTab, VirtualKey::kF1, VirtualKey::kN}) {
    e = press, e.key = key;
    CHECK(!UseOfKey(e, false, false).ours);
  }
  return 0;
}

// The keys that open the menu also close it, once per press.
int TestCloseKeys() {
  ImGuiIO& io = ImGui::GetIO();
  double now = 100;
  GraphicsMenu m;
  const auto closes = [&](int frames) {
    int n = 0;
    for (int i = 0; i < frames; ++i) now += 1 / 60.0, Build(1280, 720, [&] { n += m.ReadInput({}, now).close; });
    return n;
  };
  for (auto [key, other, by] : {std::tuple{ImGuiKey_M, ImGuiKey_F1, OpenedBy::kM},
                                std::tuple{ImGuiKey_F1, ImGuiKey_M, OpenedBy::kF1}}) {
    io.AddKeyEvent(key, true);
    m.Open(by);
    CHECK(closes(60) == 0);  // still down from opening it
    io.AddKeyEvent(other, true);
    CHECK(closes(60) == 1);  // the other one works meanwhile
    io.AddKeyEvent(other, false), io.AddKeyEvent(key, false);
    CHECK(closes(3) == 0);
    io.AddKeyEvent(key, true);
    CHECK(closes(60) == 1);  // held: once
    io.AddKeyEvent(key, false);
    CHECK(closes(3) == 0);
  }
  const bool mac = io.ConfigMacOSXBehaviors;
  for (bool swap : {false, true}) {  // on a Mac ImGui swaps Cmd and Ctrl
    io.ConfigMacOSXBehaviors = swap;
    io.AddKeyEvent(ImGuiMod_Super, true), closes(2);
    io.AddKeyEvent(ImGuiKey_M, true);
    CHECK(closes(3) == 0);
    io.AddKeyEvent(ImGuiKey_M, false), closes(2);
    io.AddKeyEvent(ImGuiMod_Super, false), closes(2);
  }
  io.ConfigMacOSXBehaviors = mac;
  return 0;
}

int TestInput() {
  GraphicsMenu m;
  m.Open(OpenedBy::kPad);
  double now = 10;
  GraphicsMenu::Input in;
  const auto frame = [&](const PadInput& p) {
    now += 1 / 60.0;
    Build(1280, 720, [&] { in = m.ReadInput(p, now); });
  };
  PadInput p;
  p.buttons = pad::kBack | pad::kY | pad::kDown;
  frame(p);
  CHECK(!in.close && !in.down);  // the buttons that opened the menu
  frame({});
  p.buttons = pad::kDown;
  int presses = 0;
  for (int i = 0; i < 60; ++i) frame(p), presses += in.down;
  CHECK(presses >= 5 && presses <= 7);  // one second: once, then 0.4 s, then every 0.12 s
  p.buttons = pad::kRight;
  presses = 0;
  for (int i = 0; i < 60; ++i) frame(p), presses += in.right;
  CHECK(presses == 1);
  frame({});
  p = {}, p.ly = 32767;
  frame(p);
  CHECK(in.up && !in.left && !in.right);
  p = {}, p.buttons = pad::kB;
  frame(p);
  CHECK(in.close);
  frame({});
  p.buttons = pad::kBack, frame(p);
  CHECK(!in.close);
  p.buttons = pad::kBack | pad::kY, frame(p);
  CHECK(in.close);
  frame({});
  ImGui::GetIO().AddKeyEvent(ImGuiKey_RightArrow, true), frame({});
  CHECK(in.right);
  ImGui::GetIO().AddKeyEvent(ImGuiKey_RightArrow, false), frame({});
  ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true), frame({});
  CHECK(in.close);
  ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false), frame({});
  return 0;
}

int TestTextures() {
  Screen screen = MakeScreen(1280, 720);
  const auto text = [](const char* s, float size) {
    ImGui::GetForegroundDrawList()->AddText(ImGui::GetFont(), size, {10, 10}, IM_COL32_WHITE, s);
  };
  // created
  auto f = Build(1280, 720, [&] { text("abc", 20); });
  CHECK(f && f->textures.size() == 1 && f->textures[0].id && !f->commands.empty());
  const uint64_t first = f->textures[0].id;
  CHECK(f->textures[0].rgba.size() == size_t(f->textures[0].width) * f->textures[0].height * 4);
  CHECK(f->commands[0].texture == first && f->display_width == 1280);
  screen.Draw(*f);
  // nothing new, then new glyphs in the same texture
  f = Build(1280, 720, [&] { text("abc", 20); });
  CHECK(f->textures.empty() && !f->commands.empty());
  const auto before = screen.textures.at(first).rgba;
  f = Build(1280, 720, [&] { text("xyz", 20); });
  CHECK(f->textures.size() == 1 && f->textures[0].id == first && f->textures[0].rgba != before);
  screen.Draw(*f);
  // big glyphs need a larger texture: a new one, and the old one is destroyed
  bool made = false, destroyed = false;
  for (int i = 0; i < 12; ++i) {
    f = Build(1280, 720, [&] { text("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789", 60.f + 10.f * float(std::min(i, 6))); });
    for (const auto& t : f->textures) {
      made |= t.id != first && !t.rgba.empty();
      if (t.id == first && t.rgba.empty()) destroyed = true;
    }
    screen.Draw(*f);  // at() throws when a command names a texture the backend does not have
  }
  CHECK(made && destroyed && !screen.textures.contains(first));
  // a texture of our own with colours, then destroyed
  ImTextureData own;
  own.Create(ImTextureFormat_RGBA32, 2, 2);
  std::memset(own.Pixels, 0x40, 16);
  own.SetStatus(ImTextureStatus_WantCreate);
  ImGui::RegisterUserTexture(&own);
  f = Build(1280, 720, [&] { ImGui::GetForegroundDrawList()->AddImage(own.GetTexRef(), {0, 0}, {9, 9}); });
  CHECK(own.Status == ImTextureStatus_OK && f->textures.size() == 1 && f->textures[0].rgba[5] == 0x40);
  CHECK(f->commands[0].texture == own.TexID);
  const uint64_t own_id = own.TexID;
  own.WantDestroyNextFrame = true, own.UnusedFrames = 1;
  own.SetStatus(ImTextureStatus_WantDestroy);
  f = Build(1280, 720, [] {});
  CHECK(own.Status == ImTextureStatus_Destroyed && f->textures.size() == 1);
  CHECK(f->textures[0].id == own_id && f->textures[0].rgba.empty());
  ImGui::UnregisterUserTexture(&own);
  // the title was restarted: a new backend gets the textures ImGui thinks it has
  OverlayConverter second;
  g_converter = &second;
  Screen fresh = MakeScreen(1280, 720);
  f = Build(1280, 720, [&] { text("abc", 20); });
  CHECK(!f->textures.empty() && !f->commands.empty());
  fresh.Draw(*f);
  static OverlayConverter rest;
  g_converter = &rest;
  // clipping
  metal::OverlayScissor s;
  const float inside[4] = {10, 20, 110, 70}, outside[4] = {-50, -50, 5000, 5000}, none[4] = {20, 20, 20, 40},
              away[4] = {2000, 0, 2100, 10};
  CHECK(metal::ClipToScissor(inside, 1280, 720, 2560, 1440, s) && s.x == 20 && s.y == 40 && s.width == 200 && s.height == 100);
  CHECK(metal::ClipToScissor(outside, 1280, 720, 2560, 1440, s) && s.x == 0 && s.width == 2560 && s.height == 1440);
  CHECK(!metal::ClipToScissor(none, 1280, 720, 2560, 1440, s) && !metal::ClipToScissor(away, 1280, 720, 2560, 1440, s));
  CHECK(!metal::ClipToScissor(inside, 0, 720, 2560, 1440, s));
  return 0;
}

int Pictures(const std::string& folder) {
  GraphicsMenu m;
  m.has_hd_pack = true;
  std::map<uint64_t, Frame::Texture> textures;
  const auto shoot = [&](const char* name, uint32_t w, uint32_t h, float density, auto draw) {
    Screen s = MakeScreen(w, h);
    s.textures = textures;
    for (int i = 0; i < 2; ++i) {  // ImGui hides a new window for a frame
      auto f = Build(float(w) / density, float(h) / density, draw, density);
      if (i) s.Draw(*f);
      else {
        for (const auto& t : f->textures) t.rgba.empty() ? void(s.textures.erase(t.id)) : void(s.textures[t.id] = t);
      }
    }
    textures = s.textures;
    s.Save(folder + "/" + name + ".ppm");
  };
  const PadNames xbox, ps{"Cross", "Circle", "Create", "Triangle"};
  const auto draw = [&] { m.Draw(g_fonts, xbox); };
  m.settings.render_scale = 2;
  m.screen_scale = metal::ScreenRenderScale(2880, 1800);  // a MacBook Air
  shoot("menu_1280x720", 1280, 720, 1, draw);
  m.Open(OpenedBy::kPad);
  shoot("menu_2560x1440", 2560, 1440, 1, draw);
  shoot("menu_retina_2560x1440", 2560, 1440, 2, draw);
  shoot("menu_retina_2880x1800", 2880, 1800, 2, draw);
  m.settings.render_scale = 2.25f;
  shoot("menu_file_value_1280x720", 1280, 720, 1, draw);
  m.has_hd_pack = false;
  for (int i = 0; i < 5; ++i) m.Update({.down = true});
  shoot("menu_no_pack_1280x720", 1280, 720, 1, draw);
  m.Update({.down = true});
  shoot("menu_reset_playstation_1280x720", 1280, 720, 1, [&] { m.Draw(g_fonts, ps); });
  m.Update({.down = true});
  shoot("menu_quit_1280x720", 1280, 720, 1, draw);
  m.Update({.accept = true});
  shoot("menu_quit_armed_1280x720", 1280, 720, 1, draw);
  shoot("hint_1280x720", 1280, 720, 1, [&] { DrawMenuHint(g_fonts, xbox, 1); });
  shoot("hint_playstation_1280x720", 1280, 720, 1, [&] { DrawMenuHint(g_fonts, ps, 1); });
  shoot("hint_retina_2880x1800", 2880, 1800, 2, [&] { DrawMenuHint(g_fonts, xbox, 1); });
  shoot("hint_small_960x720", 960, 720, 1, [&] { DrawMenuHint(g_fonts, ps, 0.5f); });
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc > 2) {
    unsigned w = 0, h = 0;
    std::FILE* f = std::fopen(argv[2], "rb");
    if (f && std::fscanf(f, "P6 %u %u 255", &w, &h) == 2 && w == 1280 && h == 720) {
      std::fgetc(f);
      g_background.resize(size_t(w) * h * 3);
      if (std::fread(g_background.data(), 1, g_background.size(), f) != g_background.size()) g_background.clear();
    }
    if (f) std::fclose(f);
  }
  ImGui::CreateContext();
  ImGui::GetIO().IniFilename = nullptr;
  ImGui::GetIO().BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
  ImGui::GetIO().Fonts->AddFontDefault();
  static OverlayConverter converter;
  g_converter = &converter;
  if (TestLogic() || TestTextures() || TestThisScreen() || TestHintClock() || TestMenuKey() || TestCloseKeys() || TestInput()) return 1;
  std::printf("menu and overlay conversion: passed\n");
  g_fonts = LoadMenuFonts();
  return argc > 1 ? Pictures(argv[1]) : 0;
}
