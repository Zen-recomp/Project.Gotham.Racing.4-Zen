// A display of 60 Hz on its own thread, a game that is always ready early.
#include "frame_pacer.h"

#include <cstdio>
#include <deque>

using namespace pgr4::metal;
using Clock = std::chrono::steady_clock;
static double Ms(Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); }
#define CHECK(c) do { if (!(c)) { std::printf("FAILED line %d: %s\n", __LINE__, #c); return 1; } } while (0)

int main() {
  {  // The gate keeps `latency` frames in flight and follows the display.
    FramePacer p(3);
    std::mutex m;
    std::deque<uint64_t> queue;
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> shown{0};
    std::thread display([&] {
      double t = 1;
      while (!stop) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        std::lock_guard<std::mutex> lock(m);
        if (queue.empty()) continue;  // this computer was busy, not the game late
        t += 1.0 / 60;
        shown = queue.front();
        p.Shown(queue.front(), t);
        queue.pop_front();
      }
    });
    bool ok = true;
    for (uint64_t f = 1; f <= 100; ++f) {
      p.WaitToBegin(f, 1.0 / 60);
      ok &= f <= shown + 3;
      std::lock_guard<std::mutex> lock(m);
      queue.push_back(f);
    }
    stop = true;
    display.join();
    CHECK(ok);
    CHECK(p.Read().shown >= 97 && p.Read().late == 0);
  }
  {  // A missed refresh counts once.
    FramePacer p(1);
    p.WaitToBegin(1, 1.0 / 60);
    p.Shown(1, 1.0), p.Shown(2, 1.0 + 1 / 60.0), p.Shown(3, 1.0 + 3 / 60.0), p.Shown(4, 1.0 + 4 / 60.0);
    p.Shown(5, 0);
    CHECK(p.Read().shown == 4 && p.Read().late == 1);
  }
  {  // Covered window: the timer paces.
    FramePacer p(3);
    const auto t0 = Clock::now();
    for (uint64_t f = 1; f <= 20; ++f) p.WaitToBegin(f, 0.02), p.NotShown(f);
    CHECK(Ms(Clock::now() - t0) > 370);
  }
  {  // Drawables arrive but nothing is shown: the timer paces, and the display again once it shows frames.
    FramePacer p(3);
    auto t0 = Clock::now();
    for (uint64_t f = 1; f <= 20; ++f) p.WaitToBegin(f, 0.02), p.Shown(f, 0);
    CHECK(Ms(Clock::now() - t0) > 370);
    CHECK(p.Read().shown == 0);
    p.Shown(21, 1.0);
    t0 = Clock::now();
    for (uint64_t f = 22; f <= 41; ++f) p.WaitToBegin(f, 0.02), p.Shown(f, 1.0 + (f - 21) * 0.02);
    CHECK(Ms(Clock::now() - t0) < 200);
  }
  {  // A display that never answers cannot stop the game, and Stop() ends a wait.
    FramePacer p(1);
    const auto t0 = Clock::now();
    p.WaitToBegin(5, 1.0 / 60);
    CHECK(Ms(Clock::now() - t0) < 1000);
    std::thread stopper([&] { p.Stop(); });
    p.WaitToBegin(50, 1.0 / 60);
    stopper.join();
    p.WaitToBegin(500, 1.0 / 60);
  }
  {  // Rates and displays.
    const auto near = [](double a, double b) { return std::abs(a - b) < 1e-9; };
    const auto pace = [](double rate, uint32_t display) {
      return ChoosePace(1, float(FrameSeconds(rate, display)), display);
    };
    for (uint32_t d : {60u, 120u}) {  // 30: as ever
      const Pace p = ChoosePace(2, 0, d);
      CHECK(near(p.frame, 1 / 30.0) && near(p.hold, 2 / 60.0 - 0.002) && !p.timer && near(p.late, 0.05));
    }
    for (double rate : {60.0, 90.0, 120.0, 0.0}) {  // 60 Hz: everything is the old 60
      CHECK(FrameSeconds(rate, 60) == 0);
      const Pace p = pace(rate, 60);
      CHECK(near(p.frame, 1 / 60.0) && p.hold == 0 && !p.timer && near(p.late, 0.025));
    }
    CHECK(FrameSeconds(60, 59) == 0 && FrameSeconds(0, 50) == 0);
    for (double rate : {120.0, 0.0}) {
      const Pace p = pace(rate, 120);
      CHECK(near(p.frame, 1 / 120.0) && p.hold == 0 && !p.timer);
    }
    CHECK(near(pace(0, 240).frame, 1 / 240.0) && pace(0, 240).hold == 0);
    CHECK(pace(60, 120).hold > 1 / 120.0 && pace(60, 120).hold < 2 / 120.0 && !pace(60, 120).timer);
    {
      const Pace fixed = ChoosePace(1, 1 / 60.0, 120), variable = ChoosePace(1, 1 / 60.0, 120, true);
      CHECK(!fixed.timer && variable.timer && variable.hold == fixed.hold && variable.frame == fixed.frame);
      CHECK(!ChoosePace(1, 1 / 120.0, 120, true).timer && !ChoosePace(2, 0, 120, true).timer);
    }
    CHECK(pace(120, 240).hold > 1 / 240.0 && pace(120, 240).hold < 2 / 240.0);
    for (auto [rate, display] : {std::pair{90.0, 120u}, {120.0, 144u}, {60.0, 75u}, {45.0, 60u}, {25.0, 60u}}) {
      const Pace p = pace(rate, display);
      CHECK(p.timer && p.hold == 0 && std::abs(p.frame * rate - 1) < 1e-6);
      CHECK(p.late > (std::ceil(p.frame * display) + 0.2) / display);  // its uneven frames are not late
    }
  }
  {  // The timer keeps its rate although the display is ready, wakes late or stalls.
    FramePacer p(4);
    const Pace pace = ChoosePace(1, 1 / 90.0, 120);
    p.Shown(1, 1.0);
    const auto t0 = Clock::now();
    for (uint64_t f = 2; f <= 91; ++f) {
      p.WaitToBegin(f, pace), p.Shown(f, 1.0 + f / 90.0);
      if (f % 9 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
    const double ms = Ms(Clock::now() - t0);
    std::printf("90 frames at 90: %.1f ms\n", ms);
    CHECK(ms > 960 && ms < 1040);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));  // no burst afterwards
    const auto t1 = Clock::now();
    for (uint64_t f = 92; f <= 101; ++f) p.WaitToBegin(f, pace), p.Shown(f, 2.0 + f / 90.0);
    CHECK(Ms(Clock::now() - t1) > 85);
  }
  std::puts("frame pacer: all passed");
}
