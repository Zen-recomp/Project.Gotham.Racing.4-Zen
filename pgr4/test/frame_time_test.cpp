#include "../src/frame_time.h"

#include <array>
#include <cassert>
#include <cstdio>

using namespace pgr4::time;

namespace {
bool Same(double a, double b) {
  return std::bit_cast<uint64_t>(a) == std::bit_cast<uint64_t>(b);
}
void Near(double a, double b) {
  assert(std::abs(a - b) < 1e-10 * std::max(1., std::abs(b)));
}

void Identity() {
  static_assert(IsEnabled("", "look"));
  static_assert(IsEnabled("head,lookout,blur", "look"));
  static_assert(!IsEnabled("look,blur,keys", "look"));
  static_assert(!IsEnabled("look,blur,keys", "blur"));
  static_assert(!IsEnabled("look,blur,keys", "keys"));
  static_assert(!IsEnabled("all", "blur"));
  Clock clock;
  for (int i = 0; i < 1000; ++i) {
    Step frame = Unpack(Pack(clock.Advance(kConsole)));
    assert(frame.ticks == 1);
    for (double v : {0., -0., 0.06, 0.1, 0.2, 0.65, 0.7, 0.75, 1., -0.5, 30.}) {
      assert(Same(v, frame.Linear(v)));
      assert(Same(v, frame.Smooth(v)));
      assert(Same(v, frame.Zoom(v)));
      assert(Same(v, frame.Inverse(v)));
    }
  }
}

template <size_t N>
void Sequence(const char* label, const std::array<double, N>& deltas,
              double shortest = 1. / 120) {
  Clock clock{0, shortest};
  double elapsed = 0, ramp = 0, exposed = 0, integrated = 0;
  constexpr std::array gains{0., 0.1, 0.65, 0.7, 0.75, 1.};
  std::array<double, gains.size()> residual;
  residual.fill(1);
  double in = 1, out = 1;
  uint32_t ticks = 0, deadline = 5;
  for (int repeat = 0; repeat < 10; ++repeat) {
    for (double dt : deltas) {
      auto frame = Unpack(Pack(clock.Advance(dt)));
      assert(frame.seconds == dt);
      elapsed += dt;
      ticks += frame.ticks;
      assert(ticks == uint32_t(elapsed * 30 + 1e-9));
      deadline = frame.Countdown(deadline);
      assert(deadline == (ticks < 5 ? 5 - ticks : 0));
      ramp += frame.Linear(0.2);
      for (size_t i = 0; i < gains.size(); ++i)
        residual[i] *= 1 - frame.Smooth(gains[i]);
      in *= 1 - 0.1f * frame.Zoom(0.5);
      out *= 1 - 0.1f * frame.Zoom(-0.5);
      integrated += 1.0 / frame.Inverse(30);
      exposed += frame.Inverse(dt) * dt;
      Near(frame.Inverse(dt), kConsole);
    }
  }
  Near(ramp, 6 * elapsed);
  for (size_t i = 0; i < gains.size(); ++i)
    Near(residual[i], std::pow(1 - gains[i], elapsed * 30));
  Near(in, std::pow(1 - 0.1f * 0.5, elapsed * 30));
  Near(out, std::pow(1 + 0.1f * 0.5, elapsed * 30));
  Near(integrated, elapsed);
  Near(exposed, elapsed * kConsole);
  std::printf("%s OK\n", label);
}

void Counters() {
  // Compare the two register edits with the original countdown run
  // zero to three times, including crossing zero on a long frame.
  for (unsigned old = 0; old < 256; ++old) {
    for (unsigned ticks = 0; ticks <= 3; ++ticks) {
      unsigned expected = old;
      bool fired = false;
      for (unsigned i = 0; i < ticks; ++i) {
        if (!expected) {
          expected = 60;
          fired = true;
        } else {
          --expected;
        }
      }
      auto delay = Delay(old, ticks);
      unsigned value = delay.operand - 1;
      if (!delay.waiting) value = std::rotl(ReloadOperand(15, value), 2);
      assert((value & 255) == expected);
      assert(fired == !delay.waiting);
    }
  }
}

void GuestPrecision() {
  for (int rate : {30, 60, 90, 120, 240}) {
    Clock clock{0, 1. / 1000};
    float angle = 0, music = 1, stop = 1, repeat = 0;
    unsigned angleFrames = 0, musicFrames = 0, stopFrames = 0, repeatFrames = 0;
    for (int i = 1; i <= rate * 2; ++i) {
      auto frame = clock.Advance(1. / rate);
      angle += float(frame.Linear(2.0f));
      music -= float(frame.Linear(0.06f));
      stop -= float(frame.Linear(0.1f));
      repeat += float(frame.Linear(1.f / 60));
      if (!angleFrames && angle >= 90) angleFrames = i;
      if (!musicFrames && music <= 0) musicFrames = i;
      if (!stopFrames && stop <= 0) stopFrames = i;
      if (!repeatFrames && repeat >= 0.5f) repeatFrames = i;
    }
    auto within = [=](unsigned frames, int consoleFrames) {
      return std::abs(double(frames) * 30 / (rate * consoleFrames) - 1) <= 0.05;
    };
    assert(within(angleFrames, 45));
    assert(within(musicFrames, 17));
    assert(within(stopFrames, 10));
    assert(within(repeatFrames, 30));
  }
}

// The race: a pass over the controls per frame, then the 60 Hz steps that are due. Every press must
// reach exactly one group of steps, whatever the frame rate.
void PressesReachSteps() {
  for (double fps : {61., 90., 120., 240., 500.}) {
    Presses presses;
    uint32_t steps = 0;
    unsigned sent = 0, seen = 0, lost = 0;
    bool flag = false;
    for (int i = 0; i < 10000; ++i) {
      const double now = i / fps;
      const bool pressed = i % 53 == 0, keep = presses.Keep(steps, now), old = flag;
      sent += pressed;
      flag = pressed || (keep && old);
      const uint32_t due = uint32_t(now * 60);
      if (due > steps) seen += flag;
      else lost += pressed;
      steps = due;
    }
    assert(sent - seen <= 1);  // the last press may still wait
    assert(fps < 90 || lost > 20);  // that many are lost without Keep
  }
  // Two cars and two steps a frame at 30: never kept.
  Presses presses;
  for (uint32_t i = 0; i < 100; ++i) assert(!presses.Keep(i * 2, i / 30.));
  // Paused race.
  assert(presses.Keep(198, 99 / 30. + 0.01) && !presses.Keep(198, 99 / 30. + 0.06));
}
}  // namespace

int main() {
  PressesReachSteps();
  Identity();
  Counters();
  GuestPrecision();
  Clock clock;
  auto low = clock.Advance(-1);
  auto high = clock.Advance(1);
  assert(low.seconds == 1. / 120 && low.ticks == 0);
  assert(high.seconds == 0.1 && high.ticks == 3);
  Sequence("30", std::array{kConsole});
  Sequence("60", std::array{1. / 60});
  Sequence("90", std::array{1. / 90});
  Sequence("120", std::array{1. / 120}, 1. / 1000);
  Sequence("240", std::array{1. / 240}, 1. / 1000);
  Sequence("120 uneven", std::array{0.005, 0.011, 0.009, 0.0083}, 1. / 1000);
  Sequence("mixed", std::array{1. / 90, 0.1, 1. / 120, 0.014, 1. / 60, kConsole, 0.045});
  std::puts("identity, clamp and 1024 countdown cases OK");
}
