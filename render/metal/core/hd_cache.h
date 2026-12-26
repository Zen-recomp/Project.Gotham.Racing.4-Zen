// Which HD textures are in memory: requests, loading on background threads, the memory budget and the
// upload in small steps. Plain C++20 without a graphics API; the backend supplies the two objects it
// needs as functions, so all of this is tested on any computer.
//
// THREADS: Open/Close while nothing else runs. Everything else belongs to one thread, the encode thread.
// The host's functions run on the loading threads.
#pragma once

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(__APPLE__)
#include <pthread.h>
#endif

#include "hd_pack.h"
#include "pipeline_state.h"

namespace pgr4::metal {

// The game needs 1.6 GB, a Mac with 8 GB leaves about 4 GB to one application before it swaps. One race
// view uses 340 MB of HD textures, a whole track a few times that.
inline constexpr uint64_t kHdBudgetBytes = 1ull << 30;
// 8 MB a frame are 480 MB/s at 60 fps, more than the loading threads deliver, and about 0.3 ms of copying.
inline constexpr uint64_t kHdUploadBytesPerFrame = 8ull << 20;
// Unpacked and waiting for the upload. One larger texture may pass alone.
inline constexpr uint64_t kHdWaitingBytes = 64ull << 20;
inline constexpr uint32_t kHdThreads = 2;
// A texture unused for this long may make room for another; also the pause before a refused one is tried again.
inline constexpr uint64_t kHdIdleFrames = 120;

// The sampler of the game's texture, for a replacement `extra` levels finer: the same picture sizes stay
// allowed, plus the finer ones.
inline void AdjustSamplerForHd(SamplerStateDesc& d, uint32_t extra) {
  if (!extra) return;
  if (d.mip_filter == MetalMipFilter::kNotMipmapped) {
    // Shown smaller than it is, the finer picture needs its levels down to the size of the game's.
    if (d.min_filter != MetalFilter::kLinear) return;
    d.mip_filter = MetalMipFilter::kLinear;
    d.lod_min = 0;
    d.lod_max = static_cast<uint8_t>(std::min(extra, 15u));
    return;
  }
  if (d.lod_min) d.lod_min = static_cast<uint8_t>(std::min(d.lod_min + extra, 15u));
  d.lod_max = static_cast<uint8_t>(std::min(d.lod_max + extra, 15u));
}

// Tells contents that stay from those the CPU keeps replacing (video, animated pictures): the latter are
// never shown in HD, even when the pack knows some of them. Writing the same contents again is no change.
struct HdContents {
  uint64_t hash = 0;     // of the last upload
  uint64_t changed = 0;  // the frame it became that
  uint32_t streak = 0;   // changes in close succession before it

  void Uploaded(uint64_t new_hash, uint64_t frame) {
    if (new_hash == hash) return;
    streak = hash && frame - changed <= 2 ? streak + 1 : 0;
    hash = new_hash, changed = frame;
  }
  bool Settled(uint64_t frame) const { return streak < 2 || frame >= changed + 30; }
};

class HdTextureCache {
 public:
  struct Host {
    // Memory the CPU writes and the GPU copies from. Null = none left.
    std::function<std::shared_ptr<void>(size_t bytes, uint8_t** memory)> staging;
    // A texture for the levels of `image` from `first_level` on.
    std::function<std::shared_ptr<void>(const HdImage& image, uint32_t first_level, bool is_signed)>
        texture;
  };
  struct Options {
    uint64_t budget = kHdBudgetBytes;
    uint64_t waiting = kHdWaitingBytes;
    uint32_t threads = kHdThreads;
  };
  struct Ready {
    void* texture = nullptr;  // what Host::texture returned; null = show the game's own
    uint32_t extra_levels = 0;
  };
  // One copy from a staging buffer: a band of block rows of one depth slice.
  struct Copy {
    void* staging = nullptr;
    void* texture = nullptr;
    uint32_t level = 0, y = 0, z = 0, width = 0, height = 0;
    uint32_t row_bytes = 0;
    uint64_t offset = 0, bytes = 0;
  };
  struct Stats {
    uint32_t ready = 0, loading = 0;
    uint64_t bytes = 0;  // of textures, reserved ones included
    uint64_t loaded = 0, reduced = 0, refused = 0, failed = 0, evicted = 0;
  };

  HdTextureCache() = default;
  ~HdTextureCache() { Close(); }
  HdTextureCache(const HdTextureCache&) = delete;
  HdTextureCache& operator=(const HdTextureCache&) = delete;

  bool Open(const std::string& path, Host host, Options options, std::string* error = nullptr) {
    Close();
    if (!pack_.Open(path, error)) return false;
    host_ = std::move(host);
    options_ = options;
    stop_ = false;
    for (uint32_t i = 0; i < std::max(options.threads, 1u); ++i)
      threads_.emplace_back(&HdTextureCache::Work, this);
    open_ = true;
    return true;
  }

  // Joins the threads and releases everything.
  void Close() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stop_ = true;
      queue_.clear();
    }
    wake_.notify_all();
    for (std::thread& t : threads_) t.join();
    threads_.clear();
    Clear();
    open_ = false;
  }

  bool IsOpen() const { return open_; }
  const HdPack& Pack() const { return pack_; }
  bool Has(uint64_t hash) const { return open_ && hash && pack_.Find(hash); }

  // Start of a frame. Switching off releases all HD textures; switching on loads them again when used.
  void BeginFrame(uint64_t frame, bool enabled) {
    frame_ = frame;
    if (!enabled && enabled_) Clear();
    enabled_ = enabled && open_;
    Collect();  // also when off: what was being loaded at the switch is released here
  }

  // The replacement of a texture that is about to be drawn, or nothing yet; then it is asked for.
  Ready Use(uint64_t hash, bool is_signed, const TextureKey& key) {
    if (!enabled_ || !hash) return {};
    const uint64_t id = Id(hash, is_signed);
    auto it = items_.find(id);
    if (it == items_.end()) {
      const HdPackEntry* entry = pack_.Find(hash);
      if (!entry) return {};
      it = items_.emplace(id, Item{}).first;
      it->second.entry = entry;
      it->second.key = key;
      it->second.is_signed = is_signed;
    }
    Item& item = it->second;
    item.last_used = frame_;
    if (item.state == State::kReady) return {item.texture.get(), item.extra};
    if (item.state == State::kIdle && frame_ >= item.retry) Request(id, item);
    return {};
  }

  // Hands out the copies of this frame, at most about `limit` bytes. A texture can be used from the frame
  // of its last copy on, after these copies.
  template <class F>
  void Upload(uint64_t limit, F&& copy) {
    while (limit && !uploads_.empty()) {
      const uint64_t id = uploads_.front();
      Item& item = items_.find(id)->second;
      while (limit && item.level < item.image.levels.size()) {
        const HdLevel& l = item.image.levels[item.level];
        const bool blocks = item.image.format != MetalPixelFormat::kRGBA8Unorm;
        const uint32_t texels = blocks ? 4 : 1;
        const uint32_t rows = static_cast<uint32_t>(
            std::clamp<uint64_t>(limit / l.row_bytes, 1, l.rows - item.row));
        Copy c;
        c.staging = item.staging.get();
        c.texture = item.texture.get();
        c.level = item.level - item.first_level;
        c.y = item.row * texels;
        c.z = item.slice;
        c.width = l.width;
        c.height = std::min(rows * texels, l.height - c.y);
        c.row_bytes = l.row_bytes;
        c.offset = item.image.data_offset + l.offset +
                   (uint64_t(item.slice) * l.rows + item.row) * l.row_bytes;
        c.bytes = uint64_t(rows) * l.row_bytes;
        copy(static_cast<const Copy&>(c));
        limit -= std::min(limit, c.bytes);
        item.row += rows;
        if (item.row == l.rows) item.row = 0, ++item.slice;
        if (item.slice == l.depth) item.slice = 0, ++item.level;
      }
      if (item.level < item.image.levels.size()) return;
      item.staging.reset();  // the command buffer keeps it until the GPU is done
      item.state = State::kReady;
      ++stats_.loaded;
      uploads_.erase(uploads_.begin());
      Release(item.entry->size);
    }
  }

  bool UploadsWaiting() const { return !uploads_.empty(); }

  Stats GetStats() const {
    Stats s = stats_;
    s.bytes = bytes_;
    for (const auto& [id, item] : items_) {
      s.ready += item.state == State::kReady;
      s.loading += item.state == State::kLoading || item.state == State::kUploading;
    }
    return s;
  }

 private:
  enum class State : uint8_t { kIdle, kLoading, kUploading, kReady, kFailed };
  struct Item {
    const HdPackEntry* entry = nullptr;
    TextureKey key{};
    bool is_signed = false;
    State state = State::kIdle;
    uint32_t first_level = 0;  // 1 = the finest one was left out to save memory
    uint32_t extra = 0;
    uint64_t bytes = 0;        // counted in bytes_
    uint64_t last_used = 0, retry = 0;
    HdImage image;
    std::shared_ptr<void> texture, staging;
    uint32_t level = 0, slice = 0, row = 0;  // the next copy
  };
  struct Job {
    uint64_t id = 0, generation = 0;
    const HdPackEntry* entry = nullptr;
    TextureKey key{};
    bool is_signed = false;
    uint32_t first_level = 0;
  };
  struct Result {
    Job job;
    bool ok = false;
    uint32_t extra = 0;
    HdImage image;
    std::shared_ptr<void> texture, staging;
  };

  static uint64_t Id(uint64_t hash, bool is_signed) {
    return is_signed ? hash ^ 0x9E3779B97F4A7C15ull : hash;
  }

  // About what a pack entry needs on the GPU without its finest level.
  static uint64_t Reduced(const HdPackEntry& e) { return e.size / 4; }

  void Request(uint64_t id, Item& item) {
    item.first_level = 0;
    if (!MakeRoom(item.entry->size)) {
      item.first_level = 1;
      if (!MakeRoom(Reduced(*item.entry))) {
        item.retry = frame_ + kHdIdleFrames;
        ++stats_.refused;
        return;
      }
    }
    item.bytes = item.first_level ? Reduced(*item.entry) : item.entry->size;
    bytes_ += item.bytes;
    item.state = State::kLoading;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      queue_.push_back({id, generation_, item.entry, item.key, item.is_signed, item.first_level});
    }
    wake_.notify_one();
  }

  // Least recently used first out, but nothing that was drawn a moment ago: that would only be loaded again.
  bool MakeRoom(uint64_t bytes) {
    if (bytes_ + bytes <= options_.budget) return true;
    if (bytes > options_.budget) return false;
    if (sweep_frame_ == frame_ && bytes_ - std::min(bytes_, sweep_idle_) + bytes > options_.budget)
      return false;  // looked already in this frame
    std::vector<std::pair<uint64_t, uint64_t>> idle;  // last use, id
    uint64_t sum = 0;
    for (const auto& [id, item] : items_) {
      if (item.state == State::kReady && item.last_used + kHdIdleFrames < frame_)
        idle.push_back({item.last_used, id}), sum += item.bytes;
    }
    sweep_frame_ = frame_, sweep_idle_ = sum;
    if (bytes_ - sum + bytes > options_.budget) return false;
    std::sort(idle.begin(), idle.end());
    for (const auto& [used, id] : idle) {
      if (bytes_ + bytes <= options_.budget) break;
      const auto it = items_.find(id);
      bytes_ -= it->second.bytes;
      sweep_idle_ -= it->second.bytes;
      items_.erase(it);
      ++stats_.evicted;
    }
    return true;
  }

  // Takes what the threads have finished.
  void Collect() {
    if (!any_done_.load(std::memory_order_acquire)) return;
    std::vector<Result> done;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      done.swap(done_);
      any_done_.store(false, std::memory_order_relaxed);
    }
    for (Result& r : done) {
      if (r.job.generation != generation_) {  // from before the last Clear()
        Release(r.job.entry->size);
        continue;
      }
      Item& item = items_.find(r.job.id)->second;
      bytes_ -= item.bytes;
      item.bytes = 0;
      if (!r.ok) {
        // Without its finest level it may simply be unusable; there may be room for all of it later.
        item.state = r.job.first_level ? State::kIdle : State::kFailed;
        item.retry = frame_ + 10 * kHdIdleFrames;
        ++stats_.failed;
        Release(r.job.entry->size);
        continue;
      }
      for (size_t i = r.job.first_level; i < r.image.levels.size(); ++i)
        item.bytes += r.image.levels[i].bytes();
      bytes_ += item.bytes;
      item.image = std::move(r.image);
      item.texture = std::move(r.texture);
      item.staging = std::move(r.staging);
      item.extra = r.extra;
      item.level = r.job.first_level, item.slice = item.row = 0;
      item.state = State::kUploading;
      stats_.reduced += r.job.first_level != 0;
      uploads_.push_back(r.job.id);
    }
  }

  void Release(uint64_t waiting) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      waiting_ -= waiting;
    }
    wake_.notify_all();
  }

  void Clear() {
    uint64_t waiting = 0;
    for (uint64_t id : uploads_) waiting += items_.find(id)->second.entry->size;
    uploads_.clear();
    items_.clear();
    bytes_ = 0;
    std::vector<Result> done;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ++generation_;
      queue_.clear();
      done.swap(done_);
      any_done_.store(false, std::memory_order_relaxed);
      for (const Result& r : done) waiting += r.job.entry->size;
      waiting_ -= waiting;
    }
    wake_.notify_all();
  }

  void Work() {
#if defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif
    std::vector<uint8_t> scratch;
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
      wake_.wait(lock, [&] {
        return stop_ || (!queue_.empty() &&
                         (!waiting_ || waiting_ + queue_.back().entry->size <= options_.waiting));
      });
      if (stop_) return;
      Result r;
      r.job = queue_.back();  // the latest request is the most likely one to be on screen now
      queue_.pop_back();
      waiting_ += r.job.entry->size;
      lock.unlock();
      std::string error;
      r.ok = Load(r, scratch, error);
      if (!r.ok) {
        r.texture.reset(), r.staging.reset();
        if (logged_.fetch_add(1) < 8)
          std::fprintf(stderr, "pgr4-metal: HD texture %016llX %s\n",
                       static_cast<unsigned long long>(r.job.entry->hash), error.c_str());
      }
      if (scratch.capacity() > 16u << 20) std::vector<uint8_t>().swap(scratch);
      lock.lock();
      done_.push_back(std::move(r));
      any_done_.store(true, std::memory_order_release);
    }
  }

  bool Load(Result& r, std::vector<uint8_t>& scratch, std::string& error) const {
    const HdPackEntry& e = *r.job.entry;
    uint8_t* memory = nullptr;
    r.staging = host_.staging(e.size, &memory);
    if (!r.staging || !memory) return error = "found no memory", false;
    if (!pack_.Read(e, memory, scratch, &error)) return false;
    if (!ParseHdDds(memory, e.size, &r.image, &error)) return false;
    const int extra = HdExtraLevels(r.image, r.job.key);
    if (extra < 0) return error = "does not fit the game's texture", false;
    if (r.job.first_level >= r.image.levels.size() || r.job.first_level > uint32_t(extra))
      return error = "has no smaller level that fits the memory budget", false;
    r.extra = uint32_t(extra) - r.job.first_level;
    if (const uint32_t odd = r.image.data_offset % 16) {  // the GPU copies whole blocks
      std::memmove(memory + r.image.data_offset - odd, memory + r.image.data_offset,
                   size_t(r.image.data_bytes));
      r.image.data_offset -= odd;
    }
    if (r.image.swap_red_blue) {
      uint8_t* p = memory + r.image.data_offset;
      for (uint64_t i = 0; i + 4 <= r.image.data_bytes; i += 4) std::swap(p[i], p[i + 2]);
    }
    r.texture = host_.texture(r.image, r.job.first_level, r.job.is_signed);
    if (!r.texture) return error = "could not be created", false;
    return true;
  }

  HdPack pack_;
  Host host_;
  Options options_;
  bool open_ = false, enabled_ = false;

  // Encode thread.
  std::unordered_map<uint64_t, Item> items_;
  std::vector<uint64_t> uploads_;  // items in state kUploading, in order
  uint64_t bytes_ = 0, frame_ = 0;
  uint64_t sweep_frame_ = ~0ull, sweep_idle_ = 0;  // idle bytes found by the last search of a frame
  Stats stats_;

  // Shared, under mutex_.
  std::mutex mutex_;
  std::condition_variable wake_;
  std::vector<Job> queue_;
  std::vector<Result> done_;
  uint64_t waiting_ = 0;     // bytes of staging memory from the start of a load to the end of its upload
  uint64_t generation_ = 0;  // written by the encode thread only
  bool stop_ = true;
  std::atomic<bool> any_done_{false};
  std::atomic<uint32_t> logged_{0};
  std::vector<std::thread> threads_;
};

}  // namespace pgr4::metal
