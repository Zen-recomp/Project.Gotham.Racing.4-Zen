// Script pad: a virtual controller driven by a text file, for automated testing
// (no window focus, no keystrokes sent to the desktop).
//
// Select it with --hid.drivers=sdl3,script. The driver watches the file named by
// PGR4_SCRIPT_PAD (default: script_pad.txt in the working folder). Each time the
// file changes it runs the commands in it, one per line:
//   A | B | X | Y | START | BACK | UP | DOWN | LEFT | RIGHT | LB | RB  -> tap (150 ms)
//   hold <button>[+<button>] <ms>  -> hold a button, or press more while the first is already down
//   rt <0-255> <ms> / lt <0-255> <ms>  -> hold a trigger
//   lx <-32768..32767> <ms> / ly ...   -> hold the left stick
//   drive <rt> <lt> <lx> <ms>      -> hold throttle, brake and steering together
//   wait <ms>
#pragma once

#include <array>
#include <cctype>
#include <cstdlib>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

#include <rex/driver_context.h>
#include <rex/driver_module.h>
#include <rex/driver_registration.h>
#include <rex/hid/input_driver.h>
#include <rex/hid/pad.h>
#include <rex/module.h>

namespace pgr4 {

class ScriptPadDriver final : public rex::hid::IInputDriver {
 public:
  static constexpr rex::hid::PadDeviceID kId{0x5C41'0000'0000'0001ull};

  std::string_view GetName() const override { return "script"; }

  rex::Result<void> Initialize(rex::IDriverContext&) override {
    const char* env = std::getenv("PGR4_SCRIPT_PAD");
    path_ = std::filesystem::absolute(env ? env : "script_pad.txt");
    stop_ = false;
    worker_ = std::thread([this] { Run(); });
    return rex::Ok();
  }
  void Shutdown() override {
    stop_ = true;
    if (worker_.joinable()) worker_.join();
  }

  rex::u64 GetDeviceRevision() const override { return 1; }
  void EnumerateDevices(std::vector<rex::hid::PadDevice>& out) override {
    out.clear();
    rex::hid::PadDevice d;
    d.id = kId;
    d.name = "Script Pad";
    d.info.type = rex::hid::PadType::kX360;
    out.push_back(std::move(d));
  }
  rex::Result<rex::hid::PadState> GetDeviceState(rex::hid::PadDeviceID id) override {
    if (!(id == kId)) return std::unexpected(rex::Error(rex::ErrorCategory::kNotFound, "no pad"));
    std::lock_guard lock(mutex_);
    return state_;
  }
  rex::Result<rex::hid::PadCapabilities> GetDeviceCapabilities(rex::hid::PadDeviceID id) override {
    if (!(id == kId)) return std::unexpected(rex::Error(rex::ErrorCategory::kNotFound, "no pad"));
    rex::hid::PadCapabilities caps;
    caps.supported.buttons = 0xF7FF;
    caps.supported.left_trigger = caps.supported.right_trigger = 0xFF;
    caps.supported.thumb_lx = caps.supported.thumb_ly = caps.supported.thumb_rx =
        caps.supported.thumb_ry = 0x7FFF;
    return caps;
  }
  rex::Result<void> SetDeviceVibration(rex::hid::PadDeviceID, const rex::hid::PadVibration&) override {
    return rex::Ok();
  }
  rex::u16 TakeDevicePresses(rex::hid::PadDeviceID id) override {
    if (!(id == kId)) return 0;
    return presses_.exchange(0);
  }

 private:
  static rex::u16 Button(const std::string& n) {
    using namespace rex::hid;
    if (n == "A") return kPadA;
    if (n == "B") return kPadB;
    if (n == "X") return kPadX;
    if (n == "Y") return kPadY;
    if (n == "START") return kPadStart;
    if (n == "BACK") return kPadBack;
    if (n == "UP") return kPadDPadUp;
    if (n == "DOWN") return kPadDPadDown;
    if (n == "LEFT") return kPadDPadLeft;
    if (n == "RIGHT") return kPadDPadRight;
    if (n == "LB") return kPadLeftShoulder;
    if (n == "RB") return kPadRightShoulder;
    return 0;
  }

  void Tap(rex::u16 bits, int ms) {  // and leave them down
    {
      std::lock_guard lock(mutex_);
      state_.buttons = bits;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
  }

  template <typename F>
  void Hold(F set, int ms) {
    {
      std::lock_guard lock(mutex_);
      set(state_);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    std::lock_guard lock(mutex_);
    state_ = {};
  }

  void Exec(std::istream& in) {
    std::string line;
    while (!stop_ && std::getline(in, line)) {
      std::istringstream ls(line);
      std::string cmd;
      ls >> cmd;
      for (auto& c : cmd) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
      if (cmd.empty() || cmd[0] == '#') continue;
      int a = 0, ms = 150;
      if (cmd == "WAIT") {
        ls >> ms;
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
      } else if (cmd == "HOLD") {
        std::string b;
        ls >> b >> ms;
        for (auto& c : b) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        rex::u16 bits = 0;
        std::istringstream names(b);
        for (std::string n; std::getline(names, n, '+');) {
          if (bits) Tap(bits, 150);
          bits |= Button(n);
        }
        presses_ |= bits;
        Hold([bits](rex::hid::PadState& s) { s.buttons = bits; }, ms);
      } else if (cmd == "RT" || cmd == "LT") {
        ls >> a >> ms;
        Hold([&](rex::hid::PadState& s) { (cmd == "RT" ? s.right_trigger : s.left_trigger) = static_cast<rex::u8>(a); }, ms);
      } else if (cmd == "DRIVE") {  // drive <rt 0-255> <lt 0-255> <lx -32768..32767> <ms>
        int rt = 0, lt = 0, lx = 0;
        ls >> rt >> lt >> lx >> ms;
        Hold([&](rex::hid::PadState& s) {
          s.right_trigger = static_cast<rex::u8>(rt);
          s.left_trigger = static_cast<rex::u8>(lt);
          s.thumb_lx = static_cast<rex::i16>(lx);
        }, ms);
      } else if (cmd == "LX" || cmd == "LY") {
        ls >> a >> ms;
        Hold([&](rex::hid::PadState& s) { (cmd == "LX" ? s.thumb_lx : s.thumb_ly) = static_cast<rex::i16>(a); }, ms);
      } else if (const auto bit = Button(cmd)) {
        presses_ |= bit;
        Hold([bit](rex::hid::PadState& s) { s.buttons = bit; }, 150);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
    }
  }

  void Run() {
    std::filesystem::file_time_type seen{};
    std::error_code ec;
    if (std::filesystem::exists(path_, ec)) seen = std::filesystem::last_write_time(path_, ec);
    while (!stop_) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      if (!std::filesystem::exists(path_, ec)) continue;
      const auto t = std::filesystem::last_write_time(path_, ec);
      if (ec || t == seen) continue;
      seen = t;
      std::ifstream in(path_);
      Exec(in);
    }
  }

  std::filesystem::path path_;
  std::thread worker_;
  std::atomic<bool> stop_{false};
  std::mutex mutex_;
  rex::hid::PadState state_{};
  std::atomic<rex::u16> presses_{0};
};

class ScriptPadProvider final : public rex::IModule, public rex::IDriverModule {
 public:
  REX_MODULE_SERVES(::rex::IDriverModule)
  std::string_view GetName() const override { return "pgr4-script-pad"; }
  rex::Result<void> Connect(rex::IInterfaceFactory&) override { return rex::Ok(); }
  void Disconnect() override {}
  rex::Result<void> Init() override { return rex::Ok(); }
  void Shutdown() override {}
  rex::IInterface* QueryInterface(std::string_view name, rex::u32 version) override {
    return rex::FindModuleInterface<rex::IDriverModule>(*this, name, version);
  }
  std::span<const rex::DriverRegistration> GetDrivers() const override { return kDrivers; }

 private:
  static std::unique_ptr<rex::IDriver> Create() { return std::make_unique<ScriptPadDriver>(); }
  static constexpr std::array<rex::DriverRegistration, 1> kDrivers = {
      rex::DriverRegistration{rex::DriverType::kInput, "script", {}, &Create}};
};

}  // namespace pgr4
