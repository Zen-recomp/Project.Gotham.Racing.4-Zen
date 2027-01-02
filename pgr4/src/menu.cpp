#include "menu.h"

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <iterator>
#include <span>
#include <string_view>

namespace pgr4 {
namespace {

using Graphics = gfx::GraphicsSettings;

enum Row { kResolution, kAntiAliasing, kSharpness, kUpscaling, kScreen, kHdTextures, kReset, kQuit, kRows };

struct RowText {
  const char *name, *help;
};
constexpr RowText kText[kRows] = {
    {"Resolution", "Higher is sharper and needs a faster Mac."},
    {"Anti-aliasing", "Smooths jagged edges."},
    {"Texture sharpness", "Keeps the road clear in the distance."},
    {"Upscaling", "MetalFX gives crisper edges on a large screen."},
    {"Picture", "Stretched fills the screen and changes the shapes a little."},
    {"HD textures", "Uses the high-resolution texture pack."},
    {"Reset to defaults", "Goes back to the game's own picture."},
    {"Quit game", "Closes the game. A race you are in is not saved."},
};
constexpr const char* kNoPackHelp = "The texture pack is not installed.";

struct Choice {
  float value;
  const char* name;
};
constexpr Choice kScales[] = {{1, "720p"}, {1.5f, "1080p"}, {2, "1440p"}, {3, "4K"}};
constexpr Choice kSamples[] = {{0, "Game default"}, {1, "Off"}, {2, "2x"}, {4, "4x"}};
constexpr Choice kAnisotropy[] = {{0, "Game default"}, {2, "2x"}, {4, "4x"}, {8, "8x"}, {16, "16x"}};
constexpr Choice kUpscalers[] = {{0, "Standard"}, {1, "MetalFX"}};
constexpr Choice kScreens[] = {{0, "Original shape"}, {1, "Stretched"}};
constexpr Choice kSwitch[] = {{0, "Off"}, {1, "On"}};

std::span<const Choice> Choices(int row) {
  switch (row) {
    case kResolution: return kScales;
    case kAntiAliasing: return kSamples;
    case kSharpness: return kAnisotropy;
    case kUpscaling: return kUpscalers;
    case kScreen: return kScreens;
    case kHdTextures: return kSwitch;
    default: return {};
  }
}

float Get(const Graphics& g, int row) {
  switch (row) {
    case kResolution: return g.render_scale;
    case kAntiAliasing: return g.msaa;
    case kSharpness: return g.anisotropy;
    case kUpscaling: return g.upscaler == Graphics::Upscaler::kMetalFXSpatial;
    case kHdTextures: return g.hd_textures;
    default: return 0;
  }
}

void Set(Graphics& g, int row, float v) {
  switch (row) {
    case kResolution: g.render_scale = v; break;
    case kAntiAliasing: g.msaa = uint8_t(v); break;
    case kSharpness: g.anisotropy = uint8_t(v); break;
    case kUpscaling:
      g.upscaler = v ? Graphics::Upscaler::kMetalFXSpatial : Graphics::Upscaler::kBilinear;
      break;
    case kHdTextures: g.hd_textures = v != 0; break;
    default: break;
  }
}

// The next choice in that direction, or null at the end. A value from the file may lie between two.
const Choice* Next(std::span<const Choice> choices, float value, int direction) {
  const Choice* best = nullptr;
  for (const Choice& c : choices) {
    if (direction > 0 ? c.value <= value : c.value >= value) continue;
    if (!best || (direction > 0 ? c.value < best->value : c.value > best->value)) best = &c;
  }
  return best;
}

std::string ValueName(int row, float value) {
  for (const Choice& c : Choices(row))
    if (c.value == value) return c.name;
  if (row == kResolution) return std::to_string(std::lround(value * 720)) + "p";
  return std::to_string(std::lround(value)) + "x";
}

// ---------------------------------------------------------------- drawing

constexpr ImU32 kWhite = IM_COL32(255, 255, 255, 255), kRed = IM_COL32(214, 20, 32, 255),
                kBlack = IM_COL32(12, 12, 14, 255), kPanel = IM_COL32(10, 10, 12, 226),
                kGrey = IM_COL32(172, 174, 180, 255), kDim = IM_COL32(112, 114, 120, 255),
                kLine = IM_COL32(255, 255, 255, 38);

struct Canvas {
  ImDrawList* list;
  float unit;  // pixels for 1/720 of the height

  ImVec2 At(float x, float y) const { return {std::round(x * unit), std::round(y * unit)}; }
  void Box(float x, float y, float w, float h, ImU32 color) const {
    list->AddRectFilled(At(x, y), At(x + w, y + h), color);
  }
  float Width(ImFont* font, float size, const char* text) const {
    return font->CalcTextSizeA(std::round(size * unit), 1e9f, 0, text).x / unit;
  }
  // `middle`: the vertical centre of the capital letters, near enough.
  void Text(ImFont* font, float size, float x, float middle, ImU32 color, const char* text) const {
    list->AddText(font, std::round(size * unit), At(x, middle - size * 0.5f), color, text);
  }
  void Arrow(float x, float middle, int direction, ImU32 color) const {
    const float w = 7.f * float(direction), h = 7.f;
    ImVec2 a = At(x, middle - h), b = At(x, middle + h);
    const ImVec2 c = At(x + w, middle);
    if (direction < 0) std::swap(a, b);
    list->AddTriangleFilled(a, c, b, color);
  }
  // A key as it looks on the keyboard, or a round button. Returns the x after it.
  float KeyCap(ImFont* font, float x, float middle, const char* key, bool round) const {
    constexpr float kSize = 30, kHeight = 52, kLip = 5;
    const float w = round ? kHeight : std::max(kHeight, Width(font, kSize, key) + 30);
    const float top = middle - kHeight / 2, corner = (round ? kHeight / 2 : 9.f) * unit;
    list->AddRectFilled(At(x, top + kLip), At(x + w, top + kHeight + kLip), IM_COL32(120, 122, 130, 255), corner);
    list->AddRectFilled(At(x, top), At(x + w, top + kHeight), kWhite, corner);
    Text(font, kSize, x + (w - Width(font, kSize, key)) / 2, middle, kBlack, key);
    return x + w;
  }
  // A key or button in a frame, then what it does. Returns the x after it.
  float Hint(ImFont* font, float x, float middle, const char* key, const char* what) const {
    const float size = 17, w = Width(font, size, key) + 14;
    list->AddRect(At(x, middle - 13), At(x + w, middle + 13), kGrey, 3 * unit, 0, std::max(1.f, unit));
    Text(font, size, x + 7, middle, kWhite, key);
    Text(font, size, x + w + 8, middle, kGrey, what);
    return x + w + 8 + Width(font, size, what) + 22;
  }
};

bool BeginCanvas(const char* name, Canvas& canvas) {
  const ImVec2 size = ImGui::GetIO().DisplaySize;
  ImGui::SetNextWindowPos({0, 0});
  ImGui::SetNextWindowSize(size);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
  const bool visible =
      ImGui::Begin(name, nullptr,
                   ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoBackground |
                       ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove);
  ImGui::PopStyleVar(2);
  canvas = {ImGui::GetWindowDrawList(), std::min(size.y / 720.f, size.x / 960.f)};
  return visible && canvas.unit > 0;
}

ImFont* Or(ImFont* font) { return font ? font : ImGui::GetFont(); }

ImFont* LoadFont(std::initializer_list<const char*> paths) {
  for (const char* path : paths) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) continue;
    ImFontConfig config;
    config.Flags |= ImFontFlags_NoLoadError;
    if (ImFont* font = ImGui::GetIO().Fonts->AddFontFromFileTTF(path, 24.f, &config)) return font;
  }
  return nullptr;
}

}  // namespace

bool IsThisScreen(float value, float screen_scale) {
  constexpr float kRounding = 0.002f;
  if (std::fabs(value - screen_scale) <= kRounding) return true;
  float best = 0;
  for (const Choice& c : kScales)
    if (c.value <= screen_scale + kRounding) best = std::max(best, c.value);
  return best > 0 && value == best;
}

MenuFonts LoadMenuFonts([[maybe_unused]] bool east_asian) {
  MenuFonts fonts;
#ifdef _WIN32
  fonts.text = LoadFont({"C:\\Windows\\Fonts\\bahnschrift.ttf", "C:\\Windows\\Fonts\\arialbd.ttf"});
  fonts.title = fonts.text;
#else
  fonts.text = LoadFont({"/System/Library/Fonts/Supplemental/DIN Alternate Bold.ttf",
                         "/System/Library/Fonts/Supplemental/Arial Bold.ttf",
                         "/Library/Fonts/Arial Bold.ttf"});
  // Those have no Japanese, Korean or Chinese letters. Merging goes into the font added last, so it comes here.
  constexpr const char* kEastAsian = "/System/Library/Fonts/Supplemental/Arial Unicode.ttf";
  std::error_code ec;
  if (east_asian && fonts.text && std::filesystem::exists(kEastAsian, ec)) {
    ImFontConfig config;
    config.MergeMode = true;
    config.Flags |= ImFontFlags_NoLoadError;
    ImGui::GetIO().Fonts->AddFontFromFileTTF(kEastAsian, 24.f, &config);
  }
  fonts.title = LoadFont({"/System/Library/Fonts/Supplemental/DIN Condensed Bold.ttf"});
  if (!fonts.title) fonts.title = fonts.text;
#endif
  return fonts;
}

void GraphicsMenu::Open(OpenedBy by) {
  pad_used_ = by == OpenedBy::kPad;
  held_ = by;
  row_ = 0;
  armed_ = false;
  pad_before_ = 0xFFFF;
  repeat_at_ = 0;
}

GraphicsMenu::Input GraphicsMenu::ReadInput(const PadInput& p, double now) {
  uint16_t buttons = p.buttons;
  constexpr int kStick = 16000;
  if (std::abs(int(p.ly)) >= std::abs(int(p.lx))) {
    if (p.ly > kStick) buttons |= pad::kUp;
    if (p.ly < -kStick) buttons |= pad::kDown;
  } else {
    if (p.lx > kStick) buttons |= pad::kRight;
    if (p.lx < -kStick) buttons |= pad::kLeft;
  }
  uint16_t pressed = buttons & ~pad_before_;
  constexpr uint16_t kVertical = pad::kUp | pad::kDown;
  if (pressed & kVertical) {
    repeat_at_ = now + 0.4;
  } else if ((buttons & kVertical) && repeat_at_ && now >= repeat_at_) {
    pressed |= buttons & kVertical;
    repeat_at_ = now + 0.12;
  }
  pad_before_ = buttons;

  if (pressed) pad_used_ = true;
  const auto key = [&](ImGuiKey k, bool repeat) {
    const bool down = ImGui::IsKeyPressed(k, repeat);
    if (down) pad_used_ = false;
    return down;
  };
  const auto menu_key = [&](ImGuiKey k, OpenedBy by) {
    const bool down = key(k, false);
    if (held_ != by) return down;
    if (!ImGui::IsKeyDown(k)) held_ = OpenedBy::kPad;
    return false;
  };
  Input in;
  in.up = (pressed & pad::kUp) || key(ImGuiKey_UpArrow, true);
  in.down = (pressed & pad::kDown) || key(ImGuiKey_DownArrow, true);
  in.left = (pressed & pad::kLeft) || key(ImGuiKey_LeftArrow, false);
  in.right = (pressed & pad::kRight) || key(ImGuiKey_RightArrow, false);
  in.accept = (pressed & pad::kA) || key(ImGuiKey_Enter, false) || key(ImGuiKey_Space, false);
  in.close = (pressed & pad::kB) || ((buttons & pad::kBack) && (pressed & pad::kY)) ||
             key(ImGuiKey_Escape, false);
  in.close |= menu_key(ImGuiKey_F1, OpenedBy::kF1);
  // Alone only: Cmd+M belongs to macOS.
  in.close |= menu_key(ImGuiKey_M, OpenedBy::kM) && ImGui::GetIO().KeyMods == ImGuiMod_None;
  return in;
}

GraphicsMenu::Result GraphicsMenu::Update(const Input& in) {
  if (in.close) return Result::kClose;
  if (in.up != in.down) row_ = (row_ + (in.down ? 1 : kRows - 1)) % kRows, armed_ = false;
  if (row_ == kQuit) {  // twice, so that one slip of the thumb does not end a race
    if (!in.accept) return Result::kNothing;
    if (armed_) return Result::kQuit;
    armed_ = true;
    return Result::kNothing;
  }
  if (row_ == kReset) {
    if (!in.accept) return Result::kNothing;
    settings = {}, fill = false;
    return Result::kChanged;
  }
  if (row_ == kHdTextures && !has_hd_pack) return Result::kNothing;
  if (in.left == in.right && !in.accept) return Result::kNothing;
  const auto choices = Choices(row_);
  const float value = row_ == kScreen ? float(fill) : Get(settings, row_);
  const Choice* next = Next(choices, value, in.left && !in.right ? -1 : 1);
  if (!next && in.accept) next = &choices.front();  // A goes round, left and right stop at the ends
  if (!next) return Result::kNothing;
  if (row_ == kScreen) fill = next->value != 0;
  else Set(settings, row_, next->value);
  return Result::kChanged;
}

void GraphicsMenu::Draw(const MenuFonts& fonts, const PadNames& names) const {
  Canvas c;
  if (BeginCanvas("##pgr4_menu", c)) {
    ImFont *title = Or(fonts.title), *text = Or(fonts.text);
    // The right half stays free: the player sees what a setting changes.
    constexpr float kLeft = 48, kWidth = 540, kRight = kLeft + kWidth;
    c.list->AddRectFilled({0, 0}, {c.At(kRight + 32, 0).x, ImGui::GetIO().DisplaySize.y}, kPanel);
    c.Box(kLeft, 66, 6, 40, kRed);
    c.Text(title, 44, kLeft + 20, 87, kWhite, "SETTINGS");

    for (int row = 0; row < kRows; ++row) {
      constexpr float kHeight = 48, kSize = 25;
      const float y = 146 + kHeight * float(row) + (row >= kReset ? 18.f : 0.f), middle = y + kHeight / 2;
      const bool selected = row == row_, missing = row == kHdTextures && !has_hd_pack;
      if (row == kReset) c.Box(kLeft, y - 10, kWidth, 1, kLine);
      if (selected) {
        c.Box(kLeft - 12, y + 2, kWidth + 24, kHeight - 4, kWhite);
        c.Box(kLeft - 12, y + 2, 6, kHeight - 4, kRed);
      }
      const ImU32 name_color = selected ? (missing ? kDim : kBlack) : (missing ? kDim : kWhite);
      c.Text(text, kSize, kLeft + 8, middle, name_color,
             row == kQuit && armed_ ? "Press again to quit" : kText[row].name);
      if (row >= kReset) continue;  // these two have no value
      const float value = row == kScreen ? float(fill) : Get(settings, row);
      std::string name = missing ? "Not installed" : ValueName(row, value);
      if (row == kResolution && IsThisScreen(value, screen_scale)) name += " (this screen)";
      constexpr float kValueLeft = kLeft + 250, kValueRight = kRight - 8;
      const float centre = (kValueLeft + kValueRight) / 2;
      c.Text(text, kSize, centre - c.Width(text, kSize, name.c_str()) / 2, middle,
             missing ? kDim : selected ? kRed : kWhite, name.c_str());
      if (selected && !missing) {
        const ImU32 end = IM_COL32(12, 12, 14, 50);
        c.Arrow(kValueLeft + 8, middle, -1, Next(Choices(row), value, -1) ? kRed : end);
        c.Arrow(kValueRight - 8, middle, 1, Next(Choices(row), value, 1) ? kRed : end);
      }
    }

    c.Text(text, 20, kLeft + 8, 580, kGrey,
           row_ == kHdTextures && !has_hd_pack ? kNoPackHelp : kText[row_].help);

    c.Box(kLeft, 622, kWidth, 1, kLine);
    // Only the keys of what the player holds.
    const char* arrows = pad_used_ ? "D-pad" : "Arrows";
    const bool button = row_ >= kReset;  // pressed, not changed
    float x = c.Hint(text, kLeft + 8, 652, arrows, button ? "Select" : "Change");
    if (button) x = c.Hint(text, x, 652, pad_used_ ? names.accept : "Enter", row_ == kQuit ? "Quit" : "Reset");
    c.Hint(text, x, 652, pad_used_ ? names.cancel : "M or Esc", "Close");
  }
  ImGui::End();
}

void DrawMenuHint(const MenuFonts& fonts, const PadNames& names, float alpha) {
  Canvas c;
  if (BeginCanvas("##pgr4_hint", c)) {
    ImFont *title = Or(fonts.title), *text = Or(fonts.text);
    const int first = c.list->VtxBuffer.Size;
    constexpr float kSize = 26, kGap = 12, kPad = 34, kTop = 56, kHeight = 230;
    constexpr float kKeys = kTop + 110, kPads = kTop + 180;
    const char *press = "Press", *keyboard = "on the keyboard", *hold = "or hold", *and_press = "and press",
               *controller = "on the controller";
    const auto word = [&](float x, float y, const char* s) {
      c.Text(text, kSize, x, y, kWhite, s);
      return x + c.Width(text, kSize, s) + kGap;
    };
    const bool round = std::string_view(names.press).size() == 1;
    const auto cap_width = [&](const char* s) { return std::max(52.f, c.Width(text, 30, s) + 30); };
    const float pads = c.Width(text, kSize, hold) + cap_width(names.hold) + c.Width(text, kSize, and_press) +
                       (round ? 52.f : cap_width(names.press)) + c.Width(text, kSize, controller) + 4 * kGap;
    const float width = pads + 2 * kPad, screen = ImGui::GetIO().DisplaySize.x / c.unit;
    const float left = std::max(8.f, (screen - width) / 2), x0 = left + kPad;
    c.Box(left, kTop, width, kHeight, kPanel);
    c.Box(left, kTop, width, 6, kRed);
    c.Text(title, 40, x0, kTop + 44, kWhite, "GRAPHICS SETTINGS");
    float x = word(x0, kKeys, press);
    x = c.KeyCap(text, x, kKeys, "M", false) + kGap;
    word(x, kKeys, keyboard);
    x = word(x0, kPads, hold);
    x = c.KeyCap(text, x, kPads, names.hold, false) + kGap;
    x = word(x, kPads, and_press);
    x = c.KeyCap(text, x, kPads, names.press, round) + kGap;
    word(x, kPads, controller);
    for (int i = first; i < c.list->VtxBuffer.Size; ++i) {
      ImU32& color = c.list->VtxBuffer[i].col;
      color = (color & 0xFFFFFF) | ImU32(float(color >> 24) * alpha) << 24;
    }
  }
  ImGui::End();
}

float HintClock::Update(double now, uint32_t frame_draws) {
  if (first_ < 0) first_ = last_ = now;
  const double step = std::clamp(now - last_, 0.0, 0.1);  // a pause of the game does not use up the time
  last_ = now;
  if (!showing_) {
    if (frame_draws < kSceneDraws) scene_ = -1;
    else if (scene_ < 0) scene_ = now;
    showing_ = (scene_ >= 0 && now - scene_ >= 0.5) || now - first_ >= kGiveUp;
    if (!showing_) return 0;
  } else {
    shown_ += step;
  }
  if (shown_ >= kShow) return -1;
  return float(std::clamp(std::min(shown_, kShow - shown_) / kFade, 0.02, 1.0));  // never 0: that means "not yet"
}

}  // namespace pgr4
