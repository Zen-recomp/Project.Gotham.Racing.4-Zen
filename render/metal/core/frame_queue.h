// Portable 2-packet ping-pong frame handoff queue for single-encode-thread execution.
//
// Invariants:
//   - Exactly one encode thread (when threaded == true) and two reusable FramePacket slots:
//     one owned by the game thread for recording, one owned by the encode thread while encoding.
//   - Submit() hands the recording packet to the encode thread and returns the recycled packet.
//     If the previous frame is still being encoded, Submit() waits for it first so there is
//     never more than one frame of extra delay.
//   - WaitIdle() and RunOnEncodeThread() provide safe synchronization for ReadFrame() and Shutdown().
//   - When threaded == false (offscreen or PGR4_ENCODE_THREAD=0), Submit() and RunOnEncodeThread()
//     execute synchronously on the calling thread with zero extra threads.
//
// Plain C++20 (+ optional macOS QOS_CLASS_USER_INTERACTIVE on __APPLE__).
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#if defined(__APPLE__)
#include <pthread.h>
#endif

#include "rt_tracker.h"

namespace pgr4::metal {

struct InvalidateRange {
  uint32_t address = 0;
  uint32_t size = 0;
};

// Extracts attachment formats for `pass` strictly from a frame packet's SurfaceDesc snapshot
// (never touching RenderTargetTracker from the encode thread).
inline void GetPassAttachmentFormatsFromSnapshot(const std::vector<SurfaceDesc>& surfaces,
                                                 const RenderPassPlan& pass,
                                                 MetalPixelFormat color_fmts[4],
                                                 MetalPixelFormat& depth_fmt) {
  for (uint32_t i = 0; i < 4u; ++i) {
    const SurfaceId sid = pass.color[i].surface;
    color_fmts[i] = (sid != kInvalidSurface && sid < surfaces.size())
                        ? surfaces[sid].key.format
                        : MetalPixelFormat::kInvalid;
  }
  const SurfaceId dsid = pass.depth.surface;
  depth_fmt = (dsid != kInvalidSurface && dsid < surfaces.size()) ? surfaces[dsid].key.format
                                                                  : MetalPixelFormat::kInvalid;
}

template <typename Packet>
class FrameQueue {
 public:
  using EncodeFn = std::function<void(Packet&)>;

  FrameQueue() = default;
  ~FrameQueue() { Shutdown(); }

  FrameQueue(const FrameQueue&) = delete;
  FrameQueue& operator=(const FrameQueue&) = delete;

  bool Init(bool threaded, EncodeFn encode_fn) {
    Shutdown();
    threaded_ = threaded;
    encode_fn_ = std::move(encode_fn);
    rec_idx_ = 0;
    encode_idx_ = 0;
    encode_busy_ = false;
    has_work_ = false;
    stopping_ = false;
    sync_task_ = nullptr;
    sync_done_ = true;
    initialized_ = true;

    if (threaded_) {
      worker_ = std::thread(&FrameQueue::WorkerLoop, this);
    }
    return true;
  }

  bool IsThreaded() const { return threaded_; }

  // Game-thread-only access to the packet currently being recorded.
  Packet& RecordingPacket() { return packets_[rec_idx_]; }
  const Packet& RecordingPacket() const { return packets_[rec_idx_]; }

  // Direct access to both packets (valid ONLY during Init before start or Shutdown after join).
  Packet& PacketAt(size_t i) { return packets_[i & 1u]; }

  // Hands off the current recording packet for encoding and switches RecordingPacket() to the
  // recycled packet slot. Blocks first if the previous frame is still being encoded.
  // Optional `wait_ns_out` receives the time spent waiting for the previous frame (0 if ready).
  void Submit(uint64_t* wait_ns_out = nullptr) {
    if (wait_ns_out) *wait_ns_out = 0;
    if (!initialized_) return;

    if (!threaded_) {
      if (encode_fn_) encode_fn_(packets_[rec_idx_]);
      return;
    }

    std::unique_lock<std::mutex> lk(mutex_);
    if (encode_busy_ || has_work_) {
      const auto t0 = std::chrono::steady_clock::now();
      free_cv_.wait(lk, [&] { return !encode_busy_ && !has_work_; });
      if (wait_ns_out) {
        *wait_ns_out = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - t0)
                .count());
      }
    }
    encode_idx_ = rec_idx_;
    encode_busy_ = true;
    has_work_ = true;
    rec_idx_ = 1u - rec_idx_;
    lk.unlock();
    work_cv_.notify_one();
  }

  // Blocks the calling thread until any in-flight submitted frame finishes encoding.
  void WaitIdle() {
    if (!initialized_ || !threaded_) return;
    std::unique_lock<std::mutex> lk(mutex_);
    free_cv_.wait(lk, [&] { return !encode_busy_ && !has_work_; });
  }

  // Drains any in-flight frame, then executes `fn` on the encode thread (or inline if !threaded_)
  // and waits for `fn` to finish. Used by ReadFrame() and Shutdown() so encode-thread-owned state
  // is never accessed from another thread.
  void RunOnEncodeThread(std::function<void()> fn) {
    if (!fn) return;
    if (!initialized_ || !threaded_) {
      fn();
      return;
    }
    std::unique_lock<std::mutex> lk(mutex_);
    free_cv_.wait(lk, [&] { return !encode_busy_ && !has_work_; });
    sync_task_ = std::move(fn);
    sync_done_ = false;
    work_cv_.notify_one();
    free_cv_.wait(lk, [&] { return sync_done_; });
  }

  // Drains any in-flight frame, optionally runs `on_encode_exit` on the encode thread, then joins.
  void Shutdown(std::function<void()> on_encode_exit = {}) {
    if (!initialized_) return;
    if (on_encode_exit) {
      RunOnEncodeThread(std::move(on_encode_exit));
    } else {
      WaitIdle();
    }
    if (threaded_) {
      {
        std::lock_guard<std::mutex> lk(mutex_);
        stopping_ = true;
      }
      work_cv_.notify_one();
      if (worker_.joinable()) worker_.join();
    }
    encode_fn_ = nullptr;
    initialized_ = false;
  }

 private:
  void WorkerLoop() {
#if defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    for (;;) {
      bool run_frame = false;
      uint32_t idx = 0;
      std::function<void()> task;

      {
        std::unique_lock<std::mutex> lk(mutex_);
        work_cv_.wait(lk, [&] { return stopping_ || has_work_ || sync_task_ != nullptr; });
        if (has_work_) {
          run_frame = true;
          idx = encode_idx_;
          has_work_ = false;
        } else if (sync_task_) {
          task = std::move(sync_task_);
          sync_task_ = nullptr;
        } else if (stopping_) {
          return;
        }
      }

      if (run_frame) {
        if (encode_fn_) encode_fn_(packets_[idx]);
        std::lock_guard<std::mutex> lk(mutex_);
        encode_busy_ = false;
        free_cv_.notify_all();
      } else if (task) {
        task();
        std::lock_guard<std::mutex> lk(mutex_);
        sync_done_ = true;
        free_cv_.notify_all();
      }
    }
  }

  Packet packets_[2]{};
  uint32_t rec_idx_ = 0;
  uint32_t encode_idx_ = 0;
  bool initialized_ = false;
  bool threaded_ = false;
  EncodeFn encode_fn_;

  std::mutex mutex_;
  std::condition_variable work_cv_;
  std::condition_variable free_cv_;
  bool encode_busy_ = false;
  bool has_work_ = false;
  bool stopping_ = false;
  std::function<void()> sync_task_;
  bool sync_done_ = true;
  std::thread worker_;
};

}  // namespace pgr4::metal
