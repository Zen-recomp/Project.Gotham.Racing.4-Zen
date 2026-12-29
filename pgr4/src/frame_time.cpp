#if defined(_WIN32) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "frame_time.h"
#include "settings.h"
#include "generated/default/pgr4_funcs.h"

#include <rex/memory/mapped_ptr.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstdio>

namespace pgr4::time {
namespace {
using Timer = std::chrono::steady_clock;
Timer::time_point last{};
static_assert(std::atomic<uint64_t>::is_always_lock_free);
std::atomic<uint64_t> current{Pack({})};
std::atomic<bool> nativeRate{true};

// Read the process options during startup, never from the frame hooks.
const bool pacedNative = pgr4::StartInterval() == 2;
Clock frameClock{0, Above60(pgr4::StartRate()) ? 1.0 / 1000 : 1.0 / 120};
const char* disabled = std::getenv("PGR4_TIME_OFF");
struct Fix {
  const char* name;
#ifdef PGR4_TIME_TRACE
  mutable std::atomic<unsigned> calls{};
  mutable std::atomic<float> in{}, out{};
#endif
  bool enabled;
  explicit Fix(const char* key)
      : name(key), enabled(IsEnabled(disabled ? disabled : "", key)) {}
};
const struct {
  Fix keys{"keys"}, spinner{"spinner"};
  Fix look{"look"}, head{"head"}, chase{"chase"}, shake{"shake"};
  Fix zoom{"zoom"}, photo{"photo"};
  Fix exhaust{"exhaust"}, blur{"blur"};
  Fix musicIn{"musicin"}, musicOut{"musicout"}, stop{"stop"};
  Fix crowd{"crowd"}, sound{"sound"}, ragdoll{"ragdoll"}, acceleration{"acceleration"};
  Fix walk{"walk"};
} fixes;

const bool keepPresses =
    Above60(pgr4::StartRate()) && IsEnabled(disabled ? disabled : "", "presses");
// Only the thread that runs the race's steps uses these.
Presses presses;
bool keep = false;

std::atomic<double> gameSeconds{0};  // each written by one thread
std::atomic<uint64_t> gameSteps{0}, gameUpdates{0};

float LoadFloat(const u8* p) {
  return std::bit_cast<float>(u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | p[3]);
}

Step Effect(const Fix& fix) {
  if (!fix.enabled || nativeRate.load(std::memory_order_relaxed)) return {};
  return Current();
}

#ifdef PGR4_TIME_TRACE
#include "../test/frame_time_trace.h"
#else
void Record(const Fix&, double, double) {}
void Log(double) {}
#endif

template <double (Step::*formula)(double) const>
void Adjust(const Fix& fix, PPCRegister& reg) {
  Step frame = Effect(fix);
  double original = reg.f64;
  if (frame.Scale() != 1) reg.f64 = float((frame.*formula)(original));
  Record(fix, original, reg.f64);
}
}  // namespace

const bool checkGame = [] {
  const char* e = std::getenv("PGR4_TIME_CHECK");
  return e && *e == '1';
}();

GameTime ReadGame() {
  return {gameSeconds.load(std::memory_order_relaxed), gameSteps.load(std::memory_order_relaxed),
          gameUpdates.load(std::memory_order_relaxed)};
}

Step Current() {
  return Unpack(current.load(std::memory_order_relaxed));
}
}  // namespace pgr4::time

using namespace pgr4::time;

void Pgr4TimeInterval(PPCRegister& r10) {
  // Metal's display pacer substitutes IMMEDIATE after saving the requested
  // interval. That one comes from the player's settings.
  bool native = r10.u32 == 0x80000000u ? pacedNative : r10.u32 == 2;
  nativeRate.store(native, std::memory_order_relaxed);
}

void Pgr4FrameTick() {
  auto now = Timer::now();
  double elapsed = last == Timer::time_point{} ? kConsole :
      std::chrono::duration<double>(now - last).count();
  last = now;
  current.store(Pack(frameClock.Advance(elapsed)), std::memory_order_relaxed);
  Log(elapsed);
}

void Pgr4TimeKeys(PPCRegister& f13) { Adjust<&Step::Linear>(fixes.keys, f13); }
void Pgr4TimeStick(PPCRegister& f10) { Adjust<&Step::Linear>(fixes.spinner, f10); }
void Pgr4TimeLeft(PPCRegister& f12) { Adjust<&Step::Linear>(fixes.spinner, f12); }

void Pgr4TimeRight(PPCRegister& f12, PPCRegister& r30) {
  // Shared tail for single presses and held D-pad right. Leave discrete
  // presses alone, just as the separate single-press left path does.
  if (!rex::ppc::GetBoundThread().base[r30.u32 + 6093])
    Adjust<&Step::Linear>(fixes.spinner, f12);
}

void Pgr4TimeLook(PPCRegister& f0) { Adjust<&Step::Linear>(fixes.look, f0); }
void Pgr4TimeHead(PPCRegister& f13) { Adjust<&Step::Smooth>(fixes.head, f13); }
void Pgr4TimeChase(PPCRegister& f13) { Adjust<&Step::Smooth>(fixes.chase, f13); }
void Pgr4TimeZoom(PPCRegister& f28) { Adjust<&Step::Zoom>(fixes.zoom, f28); }
void Pgr4TimePhoto(PPCRegister& f12) { Adjust<&Step::Zoom>(fixes.photo, f12); }

void Pgr4TimeShake(PPCRegister& f13, PPCRegister& f12) {
  Step frame = Effect(fixes.shake);
  double gain = f13.f64;
  if (frame.Scale() != 1) {
    f13.f64 = float(frame.Smooth(gain));
    f12.f64 = float(1 - f13.f64);
  }
  Record(fixes.shake, gain, f13.f64);
}

void Pgr4TimeExhaust(PPCRegister& f0) { Adjust<&Step::Linear>(fixes.exhaust, f0); }
void Pgr4TimeBlur(PPCRegister& f0) { Adjust<&Step::Inverse>(fixes.blur, f0); }
// The solver divides by this frequency times the substep count.
void Pgr4TimeRagdoll(PPCRegister& f0) { Adjust<&Step::Inverse>(fixes.ragdoll, f0); }

void Pgr4TimeAcceleration(PPCRegister& f1) { Adjust<&Step::Smooth>(fixes.acceleration, f1); }

void Pgr4TimeMusicOut(PPCRegister& f0) { Adjust<&Step::Linear>(fixes.musicOut, f0); }
void Pgr4TimeMusicIn(PPCRegister& f0) { Adjust<&Step::Linear>(fixes.musicIn, f0); }
void Pgr4TimeMusicRise(PPCRegister& f0) { Adjust<&Step::Linear>(fixes.musicIn, f0); }
void Pgr4TimeStop(PPCRegister& f0) { Adjust<&Step::Linear>(fixes.stop, f0); }

void Pgr4TimeCrowd(PPCRegister& r10, PPCRegister& r8) {
  auto ticks = Effect(fixes.crowd).ticks;
  uint32_t old = r10.u32 & 255;
  if (ticks != 1) {
    auto delay = Delay(old, ticks);
    r10.u64 = delay.operand;
    r8.u64 = delay.waiting;
  }
  Record(fixes.crowd, old, ticks);
}

void Pgr4TimeReload(PPCRegister& r9, PPCRegister& r10) {
  if (Effect(fixes.crowd).ticks > 1)
    r9.u64 = ReloadOperand(r9.u32, r10.u32);
}

// The number of pieces a step in the garage is checked in, rounded down. At 60 fps and more a step is shorter than one
// piece: it is then checked as a whole instead of being dropped.
void Pgr4TimeWalk(PPCRegister& r11) {
  if (fixes.walk.enabled && !nativeRate.load(std::memory_order_relaxed) && r11.s32 == 0) r11.u64 = 1;
}

void Pgr4TimeSound(PPCRegister& r11) {
  // The audio startup countdown has already subtracted one here.
  Step frame = Effect(fixes.sound);
  uint32_t original = r11.u32;
  if (frame.ticks != 1) r11.u64 = frame.Countdown(original + 1);
  Record(fixes.sound, original, r11.u32);
}

// One pass over the cars and bikes per rendered frame, before the frame's 60 Hz steps.
REX_EXTERN(__imp__sub_822E3238);
REX_HOOK_RAW(sub_822E3238) {
  if (keepPresses) {
    const u8* p = base + 0x829E7614;  // the step counter
    keep = presses.Keep(u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | p[3],
                        std::chrono::duration<double>(Timer::now().time_since_epoch()).count());
  }
  __imp__sub_822E3238(ctx, base);
}

// A car's controls from the pad. +16 and +17: gear up and down pressed.
REX_EXTERN(__imp__sub_822BC190);
REX_HOOK_RAW(sub_822BC190) {
  u8* p = base + ctx.r3.u32 + rex::memory::detail::PhysicalHostOffset(ctx.r3.u32);
  const u8 up = p[16], down = p[17];
  __imp__sub_822BC190(ctx, base);
  if (keep) p[16] |= up, p[17] |= down;
}

// The same for a bike, inside the bike itself. +20: its kind, 0 = a player's; +3228: controls on.
REX_EXTERN(__imp__sub_822D9890);
REX_HOOK_RAW(sub_822D9890) {
  u8* p = base + ctx.r3.u32 + rex::memory::detail::PhysicalHostOffset(ctx.r3.u32);
  const u8 up = p[3230], down = p[3231];
  __imp__sub_822D9890(ctx, base);
  if (keep && p[3228] && !(p[20] | p[21] | p[22] | p[23])) p[3230] |= up, p[3231] |= down;
}

// The game's clock, once per frame. +16: the time this frame takes.
REX_EXTERN(__imp__sub_822A2B08);
REX_HOOK_RAW(sub_822A2B08) {
  const u32 timer = ctx.r3.u32;
  __imp__sub_822A2B08(ctx, base);
  if (!checkGame || timer != 0x82A4F0DC) return;
  gameSeconds.store(gameSeconds.load(std::memory_order_relaxed) + LoadFloat(base + timer + 16),
                    std::memory_order_relaxed);
  gameUpdates.fetch_add(1, std::memory_order_relaxed);
}

// One 60 Hz step of the race.
REX_EXTERN(__imp__sub_824D0938);
REX_HOOK_RAW(sub_824D0938) {
  __imp__sub_824D0938(ctx, base);
  if (checkGame) gameSteps.fetch_add(1, std::memory_order_relaxed);
}
