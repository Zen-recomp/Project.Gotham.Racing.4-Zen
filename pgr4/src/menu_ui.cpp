#include "menu_ui.h"

#include "../../render/metal/core/screen.h"
#include "generated/default/pgr4_funcs.h"
#include "live.h"
#include "menu.h"
#include "menu_key.h"
#include "overlay_convert.h"
#include "settings.h"

#include <rex/app/app.h>
#include <rex/hid/input_system.h>
#include <rex/ui/style.h>
#include <rex/ui/ui_event.h>
#include <rex/ui/ui_system.h>

#include <imgui.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <optional>
#include <thread>

namespace pgr4 {
namespace {

using Clock = std::chrono::steady_clock;

uint64_t NowMs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count());
}

constexpr char kOverlay[] = "graphics";  // the key is the SDK's setting ui.bind.graphics

std::atomic<rex::ui::IUISystem*> g_ui{nullptr};
std::atomic<int> g_posting{0};       // threads that may be using g_ui
std::atomic<uint64_t> g_drawn_ms{0};  // when the open menu was last drawn, 0 = closed
std::atomic<bool> g_wanted{false};   // something new to draw: do not wait for the next look
std::atomic<bool> g_ready{false};    // the menu exists

// The UI thread must never read a controller from the runtime. GetState and GetPadInfo hold the input
// system's mutex while its SDL driver runs SDL_PumpEvents on the UI thread and waits for that. If the
// game does this while the UI thread wants the same mutex, both wait forever. So the game's own reads
// leave a copy here for the menu.
constexpr uint32_t kUsers = 4;
static_assert(kUsers == rex::hid::IInputSystem::kMaxUsers);
struct PadCopy {
  PadInput in;
  uint64_t read_ms = 0;  // 0 = no controller
  std::optional<rex::hid::PadType> type;
  uint64_t type_ms = 0;
};
std::mutex g_copies_mutex;  // held only to copy, never during a call into the runtime
PadCopy g_copies[kUsers];
std::atomic<uint64_t> g_names_ms{0};  // when a dialog last showed the names of the buttons

// Written before g_ready. The UI thread uses only GetPointer and IsKeyDown, which take no lock.
rex::hid::IInputSystem* g_input = nullptr;

// UI thread only
bool g_was_opened = false;  // the menu, in this run
MenuFonts g_fonts;
OpenedBy g_opened_by = OpenedBy::kF1;  // the SDK's own key binding does not say

// A menu that is no longer drawn (the game stopped presenting) gives the controller back.
bool MenuOpen() {
  const uint64_t drawn = g_drawn_ms.load(std::memory_order_acquire);
  return drawn && NowMs() - drawn < 1000;
}

PadNames NamesOf(rex::hid::PadType type) {
  using enum rex::hid::PadType;
  switch (type) {
    case kPS3: return {"Cross", "Circle", "Select", "Triangle"};
    case kPS4: return {"Cross", "Circle", "Share", "Triangle"};
    case kPS5: return {"Cross", "Circle", "Create", "Triangle"};
    case kXOne: return {"A", "B", "View", "Y"};
    case kSwitchPro:
    case kSwitchJoyCon: return {"B", "A", "Minus", "X"};
    default: return {};
  }
}

PadNames CurrentNames() {
  g_names_ms.store(NowMs(), std::memory_order_relaxed);
  std::lock_guard<std::mutex> lock(g_copies_mutex);
  for (const PadCopy& pad : g_copies)
    if (pad.read_ms && pad.type) return NamesOf(*pad.type);
  return {};
}

// All controllers together. A copy the game no longer renews counts as a controller at rest.
PadInput ReadPads() {
  PadInput all;
  const uint64_t now = NowMs();
  std::lock_guard<std::mutex> lock(g_copies_mutex);
  for (const PadCopy& pad : g_copies) {
    if (!pad.read_ms || now > pad.read_ms + 500) continue;
    all.buttons |= pad.in.buttons;
    if (std::abs(int(pad.in.lx)) > std::abs(int(all.lx))) all.lx = pad.in.lx;
    if (std::abs(int(pad.in.ly)) > std::abs(int(all.ly))) all.ly = pad.in.ly;
  }
  return all;
}

// Game thread, after its own read of the controller; `in` is null when there is none.
void KeepCopy(uint32_t user, const PadInput* in) {
  const uint64_t now = NowMs();
  bool ask = false;
  {
    std::lock_guard<std::mutex> lock(g_copies_mutex);
    PadCopy& pad = g_copies[user];
    if (!in) {
      pad = {};
      return;
    }
    pad.in = *in, pad.read_ms = now;
    // An overlay that shows nothing yet, like the waiting hint, is only drawn once a second.
    ask = now < g_names_ms.load(std::memory_order_relaxed) + 3000 && now >= pad.type_ms + 1000;
    if (ask) pad.type_ms = now;
  }
  if (!ask) return;
  const auto info = g_input->GetPadInfo(user);  // may wait for the UI thread: no lock of ours is held
  std::lock_guard<std::mutex> lock(g_copies_mutex);
  if (info) g_copies[user].type = info->type;
}

// The window's real pixels per unit of ImGui: 2 on a Retina display. The SDK leaves this at 1, and
// letters would be drawn at half their size and enlarged. Used from the next frame on.
void UseRealPixels(ImGuiIO& io) {
  const uint32_t height = g_input->GetPointer().window_height;
  if (!height || io.DisplaySize.y <= 0) return;
  const float scale = std::clamp(float(height) / io.DisplaySize.y, 1.f, 4.f);
  io.DisplayFramebufferScale = {scale, scale};
}

// The same number as the renderer's drawable, which is not known before its first picture.
float ScreenScale() {
  const uint64_t drawable = metal::g_screen.drawable.load(std::memory_order_relaxed);
  if (drawable) return metal::ScreenRenderScale(uint32_t(drawable >> 32), uint32_t(drawable));
  const auto window = g_input->GetPointer();
  return metal::ScreenRenderScale(window.window_width, window.window_height);
}

class MenuDialog final : public rex::ui::DialogBase {
 public:
  explicit MenuDialog(rex::ui::IUISystem& ui) : ui_(ui) {}

  // Not exclusive: that would hide the controller from the menu as well. The hook below keeps it from
  // the game.
  bool WantsExclusiveInput() const override { return false; }

  // The bound key was pressed and the menu is closed. A key that is still held from closing it repeats.
  bool OnToggle() override {
    const uint64_t now = NowMs();
    const bool repeated = now - closed_by_key_ms_ < 700;
    if (repeated) closed_by_key_ms_ = now;
    return repeated;
  }

  void OnShow() override {
    ImGuiIO& io = ui_.GetImGuiIO();
    // Keys pressed in the game are still waiting here. The key that opened the menu stays down until it
    // is released.
    io.ClearEventsQueue();
    io.ClearInputKeys();
    if (g_opened_by != OpenedBy::kPad)
      io.AddKeyEvent(g_opened_by == OpenedBy::kM ? ImGuiKey_M : ImGuiKey_F1, true);
    const Settings saved = LoadSettings(SettingsPath());
    menu_.settings = saved.graphics;
    menu_.fill = saved.picture_fill;
    std::error_code ec;
    menu_.has_hd_pack = std::filesystem::is_regular_file(HdPackPath(saved, SettingsPath()), ec);
    menu_.Open(g_opened_by);
    g_was_opened = true;
    g_drawn_ms.store(NowMs(), std::memory_order_release);
    g_wanted.store(true, std::memory_order_release);
    std::fprintf(stderr, "PGR4 menu: open\n");
    if (!saved.menu_opened) (void)SaveSettings(SettingsPath(), {{"menu_opened", "1"}});
  }

  bool Draw(ImGuiIO& io) override {
    g_drawn_ms.store(NowMs(), std::memory_order_release);
    UseRealPixels(io);
    menu_.screen_scale = ScreenScale();
    ImGui::SetNextFrameWantCaptureKeyboard(true);
    const double now = double(NowMs()) / 1000;
    // While the game shuts down the menu stays as it is, so that the game gets no button and no press counts.
    const auto input = menu_.ReadInput(ReadPads(), now);
    switch (quitting_ ? GraphicsMenu::Result::kNothing : menu_.Update(input)) {
      case GraphicsMenu::Result::kChanged: Apply(); break;
      case GraphicsMenu::Result::kQuit:
        quitting_ = true;
        std::fprintf(stderr, "PGR4 menu: quit\n");
        rex::app::RequestShutdown(0);  // the same way out as closing the window
        break;
      case GraphicsMenu::Result::kClose:
        if (ImGui::IsKeyDown(ImGuiKey_F1)) closed_by_key_ms_ = NowMs();
        ImGui::SetNextFrameWantCaptureKeyboard(false);
        g_drawn_ms.store(0, std::memory_order_release);
        std::fprintf(stderr, "PGR4 menu: closed\n");
        ui_.ShowOverlay(kOverlay, false);  // removes this dialog, which the UI system keeps
        return true;
      default: break;
    }
    menu_.Draw(g_fonts, CurrentNames());
    return true;
  }

 private:
  void Apply() {
    auto values = GraphicsValues(menu_.settings);
    values.push_back({"picture", menu_.fill ? "fill" : "fit"});
    metal::g_screen.fill.store(menu_.fill, std::memory_order_relaxed);
    if (auto* live = gfx::LiveRenderer()) live->SetGraphics(menu_.settings);
    if (!SaveSettings(SettingsPath(), values)) std::fprintf(stderr, "PGR4 menu: could not save the settings\n");
    std::fprintf(stderr, "PGR4 menu:");
    for (const auto& [key, value] : values) std::fprintf(stderr, " %s=%s", key.c_str(), value.c_str());
    std::fprintf(stderr, "\n");
  }

  rex::ui::IUISystem& ui_;
  GraphicsMenu menu_;
  uint64_t closed_by_key_ms_ = 0;
  bool quitting_ = false;
};

class HintDialog final : public rex::ui::DialogBase {
 public:
  bool Draw(ImGuiIO& io) override {
    UseRealPixels(io);
    if (g_was_opened) return false;
    const PadNames names = CurrentNames();  // also while waiting: the first question takes a moment
    const float alpha = clock_.Update(double(NowMs()) / 1000, metal::g_screen.frame_draws.load(std::memory_order_relaxed));
    if (alpha < 0) return false;
    if (alpha > 0) DrawMenuHint(g_fonts, names, alpha);
    if (alpha > 0 && !logged_) logged_ = true, std::fprintf(stderr, "PGR4 menu: hint on screen\n");
    return true;
  }

 private:
  HintClock clock_;
  bool logged_ = false;
};

void OpenMenu(OpenedBy by) {
  if (rex::ui::IUISystem* ui = MenuUi(); ui && !MenuOpen()) {
    g_opened_by = by;
    ui->ShowOverlay(kOverlay, true);
    g_opened_by = OpenedBy::kF1;
  }
}

// The M key. Not a second key binding of the SDK: those ignore Cmd and also act on a key that repeats.
// The SDK calls this before the overlays and the game, and not while an overlay takes the keyboard.
class MenuKeyListener final : public rex::ui::IUIEventListener {
 public:
  void OnUIEvent(const rex::ui::UIEvent&) override {}
  void OnInputEvent(rex::InputEvent& event) override {
    const bool command = g_input->IsKeyDown(rex::VirtualKey::kLWin) || g_input->IsKeyDown(rex::VirtualKey::kRWin);
    const MenuKeyUse use = UseOfKey(event, command, MenuOpen());
    if (use.ours) event.handled = true;
    if (use.open) OpenMenu(OpenedBy::kM);
  }
};
MenuKeyListener g_key_listener;
rex::ScopeGuard g_listening;  // UI thread

// The SDK's own popups, such as "Achievement Unlocked", come in pixels for a small window. This sizes them like
// our menu (see Canvas), so they can be read on a large screen. UI thread, before the overlays are drawn.
void FitPopup(rex::ui::IUISystem& ui) {
  ImGuiIO& io = ui.GetImGuiIO();
  if (io.DisplaySize.x <= 0 || io.DisplaySize.y <= 0) return;  // known after the first frame
  const float unit = std::min(io.DisplaySize.y / 720.f, io.DisplaySize.x / 960.f);
  UseRealPixels(io);
  ImGuiStyle& imgui = ui.GetImGuiStyle();
  imgui.FontSizeBase = std::round(20 * unit);
  rex::ui::Style& style = ui.GetStyle();
  rex::ui::Metrics metrics = style.metrics;
  metrics.icon_size = std::round(56 * unit);
  metrics.toast_width = std::round(470 * unit);
  metrics.toast_height = metrics.toast_stack_height = metrics.icon_size + 2 * metrics.window_padding.y;
  metrics.toast_padding = std::round(20 * unit);
  metrics.toast_rounding = std::round(6 * unit);
  if (!(metrics == style.metrics)) style.metrics = metrics;  // a change makes the SDK set up its style again
}

// One controller as the game sees it.
struct GamePad {
  PadFilter filter;
  PadInput seen;
  uint32_t packet = 1;
};

}  // namespace

void StartMenu(rex::ui::IUISystem& ui, rex::hid::IInputSystem& input, rex::kernel::XLanguage language) {
  if (g_ready.load() || !ui.HasWindow()) return;
  g_input = &input;
  {
    ImGuiContext* before = ImGui::GetCurrentContext();
    ImGui::SetCurrentContext(ui.GetImGuiIO().Ctx);
    using enum rex::kernel::XLanguage;
    g_fonts = LoadMenuFonts(language == kJapanese || language == kKorean || language == kTChinese ||
                            language == kSChinese || language == kSChineseDeprecated);
    // The SDK's popups use the default font, which is tiny and has Latin letters only.
    if (g_fonts.text) ImGui::GetIO().FontDefault = g_fonts.text;
    ImGui::SetCurrentContext(before);
  }
  static constexpr rex::ui::OverlayConfig kConfig[] = {
      {kOverlay, {rex::VirtualKey::kF1},
       [](rex::ui::IUISystem& u) -> std::unique_ptr<rex::ui::IDialog> { return std::make_unique<MenuDialog>(u); }}};
  if (auto added = ui.AddOverlays(kConfig); !added) {
    std::fprintf(stderr, "PGR4 menu: %s\n", added.error().message.c_str());
    return;
  }
  g_ui.store(&ui);
  g_listening = ui.AddEventListener(g_key_listener);
  g_ready.store(true, std::memory_order_release);
  const Settings saved = LoadSettings(SettingsPath());
  metal::g_screen.fill.store(saved.picture_fill, std::memory_order_relaxed);
  if (!saved.menu_opened && !g_was_opened) ui.AddDialog(std::make_unique<HintDialog>());
}

void StopMenu() {
  g_listening.Reset();
  g_ready.store(false);
  g_ui.store(nullptr);
  while (g_posting.load()) std::this_thread::yield();  // PostTask only queues, it never waits for us
}

rex::ui::IUISystem* MenuUi() { return g_ui.load(); }

bool PostToUi(rex::MoveOnlyFunction<void()> fn) {
  g_posting.fetch_add(1);
  rex::ui::IUISystem* ui = g_ui.load();
  if (ui) ui->PostTask(std::move(fn));
  g_posting.fetch_sub(1);
  return ui != nullptr;
}

// ---------------------------------------------------------------- overlays on our renderer

struct OverlayPump::Shared {
  OverlayConverter converter;  // UI thread
  std::shared_ptr<gfx::OverlayFrame> made;
  std::atomic<int> state{0};  // 0 idle, 1 asked for, 2 made
};

OverlayPump::OverlayPump() : shared_(std::make_shared<Shared>()) {}

std::shared_ptr<const gfx::OverlayFrame> OverlayPump::Next() {
  static const bool opt_poll = [] {
    const char* e = std::getenv("PGR4_OPT_POLL");
    return !(e && *e == '0');
  }();
  const uint32_t kLook = opt_poll ? 60u : 15u;  // idle closed poll: 1 Hz (vs 4 Hz); a key or the pad sets g_wanted immediately
  constexpr uint32_t kTrailing = 3;  // after the last picture ImGui still has to let go of the keyboard
  std::shared_ptr<const gfx::OverlayFrame> now;
  const int state = shared_->state.load(std::memory_order_acquire);
  if (state == 2) {
    std::shared_ptr<gfx::OverlayFrame> made = std::move(shared_->made);
    last_.reset();
    if (made && !made->commands.empty()) {
      trailing_ = kTrailing;
      auto again = std::make_shared<gfx::OverlayFrame>(*made);
      again->textures.clear();
      last_ = std::move(again);
    } else if (trailing_) {
      --trailing_;
    }
    if (made && (!made->commands.empty() || !made->textures.empty())) now = std::move(made);
  } else if (last_) {
    now = last_;  // the UI thread is late
  }
  if (state == 1) return now;
  if (!trailing_ && !g_wanted.load(std::memory_order_relaxed) && ++idle_ < kLook) {
    if (state == 2) shared_->state.store(0, std::memory_order_relaxed);
    return now;
  }
  idle_ = 0;
  g_wanted.store(false, std::memory_order_relaxed);
  shared_->state.store(1, std::memory_order_relaxed);
  if (!PostToUi([shared = shared_] {
        if (rex::ui::IUISystem* ui = MenuUi()) {
          FitPopup(*ui);
          ui->DrawOverlays(shared->converter);  // on the UI thread it builds and converts at once
          shared->made = shared->converter.Take();
        }
        shared->state.store(2, std::memory_order_release);
      }))
    shared_->state.store(0, std::memory_order_relaxed);
  return now;
}

}  // namespace pgr4

// The game's only way to a controller: XInputGetState(user, state). While the menu is open the game
// sees one at rest, and never the buttons that open or close the menu (pad_filter.h).
REX_EXTERN(__imp__sub_82673A90);
REX_HOOK_RAW(sub_82673A90) {
  using namespace pgr4;
  const uint32_t user = (ctx.r3.u32 & 0xFF) == 0xFF ? 0 : ctx.r3.u32, address = ctx.r4.u32;
  __imp__sub_82673A90(ctx, base);
  if (!address || user >= kUsers || !g_ready.load(std::memory_order_acquire)) return;
  if (ctx.r3.u32 != 0) return KeepCopy(user, nullptr);
  static std::mutex mutex;
  static GamePad pads[4];
  bool open = false;
  PadInput real;
  {
    std::lock_guard<std::mutex> lock(mutex);
    GamePad& pad = pads[user];
    PadInput in;
    in.buttons = REX_LOAD_U16(address + 4);
    in.left_trigger = REX_LOAD_U8(address + 6), in.right_trigger = REX_LOAD_U8(address + 7);
    in.lx = int16_t(REX_LOAD_U16(address + 8)), in.ly = int16_t(REX_LOAD_U16(address + 10));
    in.rx = int16_t(REX_LOAD_U16(address + 12)), in.ry = int16_t(REX_LOAD_U16(address + 14));
    real = in;
    open = pad.filter.Apply(in, MenuOpen(), NowMs());
    if (!(in == pad.seen)) pad.seen = in, ++pad.packet;
    REX_STORE_U32(address, pad.packet);
    REX_STORE_U16(address + 4, in.buttons);
    REX_STORE_U8(address + 6, in.left_trigger), REX_STORE_U8(address + 7, in.right_trigger);
    REX_STORE_U16(address + 8, uint16_t(in.lx)), REX_STORE_U16(address + 10, uint16_t(in.ly));
    REX_STORE_U16(address + 12, uint16_t(in.rx)), REX_STORE_U16(address + 14, uint16_t(in.ry));
  }
  KeepCopy(user, &real);
  if (open) PostToUi([] { OpenMenu(OpenedBy::kPad); });
}
