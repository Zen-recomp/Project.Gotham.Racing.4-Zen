// Paces the game on the display: frame N begins once the display has shown frame N - latency.
//
// The game would otherwise wait for vblanks that the runtime raises from a timer of its own. That
// clock drifts against the display's, so frames of 9 and 25 ms alternate although their number per
// second is right. Idea: frame_pacer.h of pgr4-native (MIT), here on CAMetalDrawable's presented
// handler. Plain C++20.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

namespace pgr4::metal {

// The highest rate of the display the game is on. 60 until the display has been asked.
inline std::atomic<uint32_t> display_rate{60};
// It can also show a frame for any time in a range (ProMotion, Adaptive-Sync).
inline std::atomic<bool> display_variable{false};

// What SwapCall::seconds should be for a wanted rate (0 = the display's highest). 0 = the plain path of
// SwapCall::interval, as for 60 on a 60 Hz display.
inline double FrameSeconds(double rate, uint32_t display) {
  if (rate <= 0 || rate > display) rate = display;
  return display <= 61 && rate >= std::min(display, 60u) ? 0 : 1 / rate;
}

// How frames reach the display.
struct Pace {
  double frame = 1.0 / 60;  // seconds a frame should last
  double hold = 0;          // least time the frame before stays on the display, 0 = none
  bool timer = false;       // the game starts its frames by a timer as well
  double late = 1.5 / 60;   // a longer gap on the display counts as late
};

// A rate that divides the display's is held by the display. A hold of 1/90 s on a 120 Hz display would
// last two refreshes and give 60, so such rates come from a timer: frames of one and two refreshes.
inline Pace ChoosePace(uint32_t interval, double seconds, uint32_t display, bool variable = false) {
  if (seconds <= 0) {
    const double frame = std::max(interval, 1u) / 60.0;
    return {frame, interval > 1 ? frame - 0.002 : 0, false, frame * 1.5};
  }
  const double refresh = 1.0 / std::max(display, 1u), refreshes = seconds / refresh;
  if (refreshes < 1.02) return {refresh, 0, false, refresh * 1.5};
  if (std::abs(refreshes - std::round(refreshes)) < 0.02)
    // A variable display could take the margin literally; the timer keeps the rate there.
    return {seconds, seconds - std::min(0.002, refresh / 4), variable, seconds * 1.5};
  return {seconds, 0, true, seconds + refresh * 1.5};
}

class FramePacer {
 public:
  struct Counters {
    uint64_t shown = 0;     // frames that reached the display
    uint64_t late = 0;      // shown clearly after their turn (Pace::late)
    double wait_ms = 0;     // time the game waited in WaitToBegin
  };

  // `latency` 0 only counts, WaitToBegin returns at once.
  explicit FramePacer(uint32_t latency) : latency_(latency) {}

  // Any thread. `seconds` is the time on the display, 0 when the system dropped the frame. It drops all
  // of them while the window is not on the display and still hands out drawables; the timer paces then.
  void Shown(uint64_t frame, double seconds) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (seconds > 0) {
      ++counters_.shown;
      if (last_shown_ > 0 && seconds - last_shown_ > late_) ++counters_.late;
      last_shown_ = seconds;
    }
    Retire(frame, seconds > 0);
  }

  // The frame will not reach the display (covered window). The timer paces the game then.
  void NotShown(uint64_t frame) {
    std::lock_guard<std::mutex> lock(mutex_);
    last_shown_ = 0;
    Retire(frame, false);
  }

  // Game thread, before it starts frame `next`. `interval` = seconds a frame should last.
  void WaitToBegin(uint64_t next, double interval) {
    WaitToBegin(next, Pace{interval, 0, false, interval * 1.5});
  }
  void WaitToBegin(uint64_t next, const Pace& pace) {
    const double interval = pace.frame;
    const auto start = Clock::now();
    std::unique_lock<std::mutex> lock(mutex_);
    late_ = pace.late;
    if (!latency_) return;
    const uint64_t need = next > latency_ ? next - latency_ : 0;
    const bool open = cv_.wait_for(lock, kTimeout, [&] { return stopped_ || retired_ >= need; });
    if (stopped_) return;
    if (pace.timer) {
      // From one due time to the next, so that waking late does not lower the rate.
      const auto step = std::chrono::duration_cast<Clock::duration>(
          std::chrono::duration<double>(interval));
      const auto now = Clock::now();
      due_ += step;
      if (due_ + 2 * step < now || due_ > now + step) due_ = now;  // first frame, or a long stall
      cv_.wait_until(lock, due_, [&] { return stopped_; });
    } else if (!open || !on_display_) {
      const auto due = begun_ + std::chrono::duration_cast<Clock::duration>(
                                    std::chrono::duration<double>(interval));
      cv_.wait_until(lock, due, [&] { return stopped_; });
    }
    begun_ = Clock::now();
    counters_.wait_ms += std::chrono::duration<double, std::milli>(begun_ - start).count();
  }

  // Opens the gate for good.
  void Stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    stopped_ = true;
    cv_.notify_all();
  }

  Counters Read() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return counters_;
  }

 private:
  using Clock = std::chrono::steady_clock;
  static constexpr std::chrono::milliseconds kTimeout{100};

  void Retire(uint64_t frame, bool on_display) {
    if (frame <= retired_) return;
    retired_ = frame;
    on_display_ = on_display;
    cv_.notify_all();
  }

  const uint32_t latency_;
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  uint64_t retired_ = 0;
  double last_shown_ = 0, late_ = 1.5 / 60;
  bool on_display_ = false, stopped_ = false;
  Clock::time_point begun_{}, due_{};
  Counters counters_;
};

}  // namespace pgr4::metal
