// Portable game-thread texture residency tracker, resolved-image shadow tracker,
// and persistent multi-thread untile pool (plain C++20, no platform headers).
//
// Guarantees Requirement 3 & 4 by construction:
//   - Game thread tracks which guest textures are resident/dirty and mirrors resolved images
//     in call order during Swap().
//   - Every new or dirty guest texture needed by the frame (and NOT satisfied by an earlier or
//     same-frame GPU resolve) is untiled into pooled staging memory BEFORE Swap() returns.
//   - The encode thread never reads guest physical memory; it only uploads prepared staging data.
//   - Cache budget eviction (512 MB cap) is decided on the game thread and forwarded to the encode
//     thread in the frame packet so residency stays 100% in sync without locks.
#pragma once

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(__APPLE__)
#include <pthread.h>
#endif

#include "../../frame_api.h"
#include "resolved_registry.h"
#include "texture_layout.h"

namespace pgr4::metal {

struct PreparedTextureKey {
  TextureKey key{};
  bool signed_bc = false;

  bool operator==(const PreparedTextureKey& o) const {
    return signed_bc == o.signed_bc && key == o.key;
  }
};

struct PreparedTextureKeyHasher {
  size_t operator()(const PreparedTextureKey& k) const {
    size_t h = TextureKeyHasher{}(k.key);
    return k.signed_bc ? (h ^ 0x9E3779B97F4A7C15ull) : h;
  }
};

struct TextureUploadSpec {
  TextureKey key{};
  bool signed_bc = false;
  GuestTextureLayout layout{};
  uint32_t base_bytes = 0;
  uint32_t mips_bytes = 0;
  std::vector<HostSubresource> subresources;
  uint32_t slab_index = 0;
  uint64_t staging_offset = 0;
  uint64_t staging_bytes = 0;
  uint64_t content_hash = 0;  // filled by TextureUntilePool::Execute() when it has a hash function
};

// Game-thread-only tracker of guest texture residency, dirty bits, budget eviction, and shadow
// resolved-image addresses. Zero locks; all state stays strictly on the game thread.
class TextureResidencyTracker {
 public:
  explicit TextureResidencyTracker(uint64_t budget_bytes = 512ull << 20)
      : budget_bytes_(budget_bytes), fetch_dedup_(2048) {}

  void Reset() {
    entries_.clear();
    page_entries_.clear();
    no_eviction_before_ = 0;
    shadow_resolved_.Reset();
    resident_bytes_ = 0;
    dedup_gen_ = 1;
    for (auto& d : fetch_dedup_) d.gen = 0;
  }

  void SetBudgetBytes(uint64_t budget_bytes) { budget_bytes_ = budget_bytes; }
  uint64_t ResidentBytes() const { return resident_bytes_; }
  size_t EntryCount() const { return entries_.size(); }

  // Called on game thread during Swap() before scanning the frame's ops, applying the frame's
  // queued invalidations in exact call order.
  void Invalidate(uint32_t address, uint32_t size) {
    if (size == 0) return;
    shadow_resolved_.Invalidate(address, size);

    // Only the textures on the written pages: the game writes to a hundred places per frame, and after
    // some minutes thousands of textures are resident.
    const uint64_t end = uint64_t(address) + size;
    const uint64_t last = std::min<uint64_t>(((end - 1u) >> 12) + 1u, page_entries_.size());
    for (uint64_t p = address >> 12; p < last; ++p) {
      for (Resident* r : page_entries_[p]) {
        Entry& e = r->second;
        if (e.dirty) continue;
        const uint64_t b0 = uint64_t(r->first.key.base_page) << 12;
        const uint64_t m0 = uint64_t(r->first.key.mip_page) << 12;
        e.dirty = (b0 && b0 < end && uint64_t(address) < b0 + e.base_bytes) ||
                  (m0 && m0 < end && uint64_t(address) < m0 + e.mips_bytes);
      }
    }
  }

  // Enforces the soft GPU texture budget (same policy as MetalTextureCache::Retire), appending
  // any evicted keys to `evicted_out` so the encode thread frees the exact same MTLTextures.
  void CollectEvictions(uint64_t completed_frame, std::vector<PreparedTextureKey>& evicted_out) {
    if (resident_bytes_ <= budget_bytes_ || completed_frame < no_eviction_before_) return;
    uint64_t oldest = completed_frame;
    for (auto it = entries_.begin(); it != entries_.end() && resident_bytes_ > budget_bytes_;) {
      if (it->second.last_frame + kKeepFrames < completed_frame) {
        resident_bytes_ -= std::min(resident_bytes_, it->second.host_bytes);
        evicted_out.push_back(it->first);
        ListPages(*it, false);
        it = entries_.erase(it);
      } else {
        oldest = std::min(oldest, it->second.last_frame);
        ++it;
      }
    }
    // Still too much: every texture was looked at, and none can go before the oldest is old enough.
    if (resident_bytes_ > budget_bytes_) no_eviction_before_ = oldest + kKeepFrames + 1u;
  }

  // O(1) reset of per-frame raw-fetch deduplication table.
  void BeginFrameScan() {
    ++dedup_gen_;
    if (dedup_gen_ == 0) {
      dedup_gen_ = 1;
      for (auto& d : fetch_dedup_) d.gen = 0;
    }
  }

  // Mirrors MetalResolver::RegisterResolve / RegisterTileResolved in op order during Swap().
  void RegisterShadowResolve(const ResolveDestDesc& dest, bool is_depth) {
    bool recreated = false;
    shadow_resolved_.RegisterResolve(dest, is_depth, recreated);
    // A resolve can replace the image that satisfied an earlier fetch, so fetches seen before it
    // must be checked again.
    BeginFrameScan();
  }

  // The prepared data of `jobs` never reached the encode thread: load them again next time.
  void MarkDirty(const std::vector<TextureUploadSpec>& jobs) {
    for (const TextureUploadSpec& job : jobs) {
      auto it = entries_.find(PreparedTextureKey{job.key, job.signed_bc});
      if (it != entries_.end()) it->second.dirty = true;
    }
  }

  // Checks one sampled fetch constant against shadow_resolved_ and resident guest textures.
  // If the texture will read guest RAM and is new or dirty, appends a TextureUploadSpec to
  // `jobs_out` and marks it clean.
  void CheckFetch(const uint32_t fetch_dwords[6], pgr4::gfx::TextureKind expected_kind,
                  uint64_t frame_id, std::vector<TextureUploadSpec>& jobs_out) {
    if (!fetch_dwords) return;
    if ((fetch_dwords[0] & 3u) != static_cast<uint32_t>(xenos::FetchConstantType::kTexture)) {
      return;
    }

    // Fast per-frame raw 6-dword dedup (skips ~98% of duplicate bindings across draws).
    const uint8_t kind_u8 = static_cast<uint8_t>(expected_kind);
    const uint64_t fh = HashFetch6(fetch_dwords, kind_u8);
    const size_t mask = fetch_dedup_.size() - 1u;
    size_t idx = size_t(fh) & mask;
    for (uint32_t probe = 0; probe < 16u; ++probe) {
      FetchDedupSlot& s = fetch_dedup_[idx];
      if (s.gen != dedup_gen_) {
        s.gen = dedup_gen_;
        s.kind = kind_u8;
        std::memcpy(s.dwords, fetch_dwords, sizeof(s.dwords));
        break;
      }
      if (s.kind == kind_u8 && std::memcmp(s.dwords, fetch_dwords, sizeof(s.dwords)) == 0) {
        return;  // Already checked this exact (fetch, kind) earlier in this frame.
      }
      idx = (idx + 1u) & mask;
    }

    TextureKey key{};
    if (!TextureKeyFromFetch(fetch_dwords, &key)) return;
    const MetalHostFormat* host = GetMetalHostFormat(key.format);
    if (!host) return;

    // Match MetalTextureCache::GetTexture type compatibility guard: mismatched kind uses fallback.
    if (!TextureTypeMatchesExpected(key, expected_kind)) return;

    // 1. If a GPU-resident resolved image satisfies this sample, do NOT untile from guest RAM!
    if (key.base_page != 0 && !key.is_3d()) {
      ResolvedLookupResult res{};
      if (shadow_resolved_.Find(key, res)) {
        return;
      }
    }

    // 2. Determine whether this goes into the separate signed BC4/BC5 cache.
    xenos::TextureFetch tf{};
    std::memcpy(&tf, fetch_dwords, sizeof(tf));
    const bool all_signed = (SwizzleSigns(tf) == 0x55u);
    const bool signed_bc = all_signed && host->snorm != MetalPixelFormat::kInvalid &&
                           MetalFormatNeedsSeparateSignedTexture(host->unorm);

    const PreparedTextureKey pk{key, signed_bc};
    auto it = entries_.find(pk);
    if (it != entries_.end()) {
      it->second.last_frame = frame_id;
      if (!it->second.dirty) return;
      it->second.dirty = false;
      AppendJob(pk, it->second, jobs_out);
      return;
    }

    // Brand-new guest texture: compute layout & footprints once.
    Entry e{};
    e.layout = GetGuestLayout(key);
    GetGuestExtents(key, e.layout, &e.base_bytes, &e.mips_bytes);
    e.host_bytes = GetHostFootprints(key, 256u, 256u, &e.subresources);
    if (e.host_bytes == 0 || e.subresources.empty()) return;
    e.dirty = false;
    e.last_frame = frame_id;

    resident_bytes_ += e.host_bytes;

    auto [ins, _] = entries_.emplace(pk, std::move(e));
    ListPages(*ins, true);
    AppendJob(pk, ins->second, jobs_out);
  }

 private:
  struct Entry {
    GuestTextureLayout layout{};
    uint32_t base_bytes = 0;
    uint32_t mips_bytes = 0;
    uint64_t host_bytes = 0;
    std::vector<HostSubresource> subresources;
    bool dirty = true;
    uint64_t last_frame = 0;
  };
  using Resident = std::pair<const PreparedTextureKey, Entry>;  // stays in place while it is in the map
  static constexpr uint64_t kKeepFrames = 120u;

  // Adds a texture to the lists of the guest pages it covers, or takes it out.
  void ListPages(Resident& r, bool add) {
    const auto list = [&](uint32_t page, uint64_t bytes) {
      if (!page || !bytes) return;
      const size_t last = size_t(page) + size_t((bytes + 4095u) >> 12);
      if (page_entries_.size() < last) page_entries_.resize(last);
      for (size_t p = page; p < last; ++p) {
        std::vector<Resident*>& on_page = page_entries_[p];
        const auto it = std::find(on_page.begin(), on_page.end(), &r);
        if (add && it == on_page.end()) {
          on_page.push_back(&r);
        } else if (!add && it != on_page.end()) {
          *it = on_page.back();
          on_page.pop_back();
        }
      }
    };
    list(r.first.key.base_page, r.second.base_bytes);
    list(r.first.key.mip_page, r.second.mips_bytes);
  }

  struct FetchDedupSlot {
    uint32_t dwords[6]{};
    uint32_t gen = 0;
    uint8_t kind = 0;
  };

  static bool TextureTypeMatchesExpected(const TextureKey& key,
                                         pgr4::gfx::TextureKind expected_kind) {
    // Mirrors MetalTextureCache::ToMTLTextureType + fallback.textureType check.
    const bool is_3d = (key.dimension == xenos::DataDimension::k3D);
    if (is_3d) return expected_kind == pgr4::gfx::TextureKind::k3D;
    if (expected_kind == pgr4::gfx::TextureKind::kCube ||
        key.dimension == xenos::DataDimension::kCube) {
      return expected_kind == pgr4::gfx::TextureKind::kCube;
    }
    if (expected_kind == pgr4::gfx::TextureKind::k2DArray || key.array_size() > 1u) {
      return expected_kind == pgr4::gfx::TextureKind::k2DArray;
    }
    return expected_kind == pgr4::gfx::TextureKind::k2D;
  }

  static uint64_t HashFetch6(const uint32_t d[6], uint8_t kind) {
    uint64_t a = uint64_t(d[0]) | (uint64_t(d[1]) << 32);
    uint64_t b = uint64_t(d[2]) | (uint64_t(d[3]) << 32);
    uint64_t c = uint64_t(d[4]) | (uint64_t(d[5]) << 32);
    uint64_t h = (a * 0x9E3779B97F4A7C15ull) ^ (b * 0xBF58476D1CE4E5B9ull) ^
                 (c * 0x94D049BB133111EBull) ^ uint64_t(kind);
    h ^= h >> 33;
    h *= 0xFF51AFD7ED558CCDull;
    return h ^ (h >> 33);
  }

  static void AppendJob(const PreparedTextureKey& pk, const Entry& e,
                        std::vector<TextureUploadSpec>& out) {
    TextureUploadSpec spec{};
    spec.key = pk.key;
    spec.signed_bc = pk.signed_bc;
    spec.layout = e.layout;
    spec.base_bytes = e.base_bytes;
    spec.mips_bytes = e.mips_bytes;
    spec.subresources = e.subresources;
    spec.staging_bytes = e.host_bytes;
    out.push_back(std::move(spec));
  }

  std::unordered_map<PreparedTextureKey, Entry, PreparedTextureKeyHasher> entries_;
  std::vector<std::vector<Resident*>> page_entries_;  // by guest page
  uint64_t no_eviction_before_ = 0;                  // completed frame
  ResolvedImageRegistry shadow_resolved_;
  uint64_t resident_bytes_ = 0;
  uint64_t budget_bytes_ = 512ull << 20;

  std::vector<FetchDedupSlot> fetch_dedup_;
  uint32_t dedup_gen_ = 1;
};

// Persistent thread pool for parallel texture untiling inside Swap().
// Calling thread participates as worker 0; blocks until ALL jobs complete so guest memory is
// never accessed after Swap() returns.
class TextureUntilePool {
 public:
  TextureUntilePool() = default;
  ~TextureUntilePool() { Shutdown(); }

  TextureUntilePool(const TextureUntilePool&) = delete;
  TextureUntilePool& operator=(const TextureUntilePool&) = delete;

  void Init(uint32_t total_threads = 0) {
    Shutdown();
    if (total_threads == 0) {
      const uint32_t hw = std::thread::hardware_concurrency();
      total_threads = std::clamp(hw / 2u, 1u, 4u);
    }
    total_threads_ = std::max(total_threads, 1u);
    const uint32_t bg_workers = total_threads_ - 1u;
    stopping_ = false;
    epoch_ = 0;
    workers_done_ = 0;
    workers_.reserve(bg_workers);
    for (uint32_t i = 0; i < bg_workers; ++i) {
      workers_.emplace_back(&TextureUntilePool::WorkerLoop, this);
    }
  }

  void Shutdown() {
    if (!workers_.empty()) {
      {
        std::lock_guard<std::mutex> lk(mutex_);
        stopping_ = true;
      }
      start_cv_.notify_all();
      for (auto& t : workers_) {
        if (t.joinable()) t.join();
      }
      workers_.clear();
    }
    total_threads_ = 1;
  }

  uint32_t ThreadCount() const { return total_threads_; }

  // Names each texture's contents while they are read anyway (TextureUploadSpec::content_hash). Between
  // two Execute() calls; null = no hashing.
  using HashFn = uint64_t (*)(const TextureKey& key, const uint8_t* base, size_t base_bytes);
  void SetHash(HashFn hash) { hash_ = hash; }

  // Untiles every job in `jobs` from `memory` into `slab_ptrs[job.slab_index] + job.staging_offset`.
  // Synchronous barrier: returns only when every job and every worker thread has finished.
  void Execute(const pgr4::gfx::GuestMemory& memory, std::vector<TextureUploadSpec>& jobs,
               const std::vector<uint8_t*>& slab_ptrs) {
    if (jobs.empty() || !memory.physical) return;

    // Small single-texture fast path: avoid waking background workers.
    if (jobs.size() == 1u || workers_.empty()) {
      for (TextureUploadSpec& job : jobs) {
        RunOne(memory, job, slab_ptrs, main_scratch_);
      }
      return;
    }

    // Order largest textures first (LPT scheduling) for balanced multi-core tail latency.
    order_.resize(jobs.size());
    for (size_t i = 0; i < jobs.size(); ++i) order_[i] = static_cast<uint32_t>(i);
    if (jobs.size() > 4u) {
      std::sort(order_.begin(), order_.end(), [&](uint32_t a, uint32_t b) {
        return jobs[a].staging_bytes > jobs[b].staging_bytes;
      });
    }

    {
      std::lock_guard<std::mutex> lk(mutex_);
      cur_memory_ = &memory;
      cur_jobs_ = &jobs;
      cur_slabs_ = &slab_ptrs;
      next_job_.store(0u, std::memory_order_relaxed);
      workers_done_ = 0;
      ++epoch_;
    }
    start_cv_.notify_all();

    // Calling thread participates in work-stealing.
    DrainWork(main_scratch_);

    // Wait until all background workers have finished their last job.
    std::unique_lock<std::mutex> lk(mutex_);
    done_cv_.wait(lk, [&] { return workers_done_ == workers_.size(); });
    cur_memory_ = nullptr;
    cur_jobs_ = nullptr;
    cur_slabs_ = nullptr;
  }

 private:
  void RunOne(const pgr4::gfx::GuestMemory& memory, TextureUploadSpec& job,
              const std::vector<uint8_t*>& slab_ptrs, std::vector<uint8_t>& scratch) const {
    if (job.slab_index >= slab_ptrs.size() || !slab_ptrs[job.slab_index]) return;
    GuestTextureMemory mem{};
    if (job.key.base_page && memory.physical) {
      const uint64_t off = uint64_t(job.key.base_page) << 12;
      if (off < memory.size) {
        mem.base = memory.physical + off;
        mem.base_size = std::min<size_t>(job.base_bytes, size_t(memory.size - off));
      }
    }
    if (job.key.mip_page && memory.physical) {
      const uint64_t off = uint64_t(job.key.mip_page) << 12;
      if (off < memory.size) {
        mem.mips = memory.physical + off;
        mem.mips_size = std::min<size_t>(job.mips_bytes, size_t(memory.size - off));
      }
    }
    UntileStats ust{};
    UntileTexture(job.key, job.layout, mem, job.subresources,
                  slab_ptrs[job.slab_index] + job.staging_offset, &scratch, &ust);
    if (hash_ && mem.base) job.content_hash = hash_(job.key, mem.base, mem.base_size);
  }

  void DrainWork(std::vector<uint8_t>& scratch) {
    const auto& memory = *cur_memory_;
    auto& jobs = *cur_jobs_;
    const auto& slabs = *cur_slabs_;
    const size_t total = order_.size();
    for (;;) {
      const size_t idx = next_job_.fetch_add(1u, std::memory_order_relaxed);
      if (idx >= total) break;
      RunOne(memory, jobs[order_[idx]], slabs, scratch);
    }
  }

  void WorkerLoop() {
#if defined(__APPLE__)
    const char* poll_env = std::getenv("PGR4_OPT_POLL");
    const bool opt_poll = !(poll_env && std::strcmp(poll_env, "0") == 0);
    pthread_set_qos_class_self_np(
        opt_poll ? QOS_CLASS_USER_INITIATED : QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    std::vector<uint8_t> scratch;
    uint64_t my_epoch = 0;
    for (;;) {
      {
        std::unique_lock<std::mutex> lk(mutex_);
        start_cv_.wait(lk, [&] { return stopping_ || epoch_ != my_epoch; });
        if (stopping_) return;
        my_epoch = epoch_;
      }
      DrainWork(scratch);
      {
        std::lock_guard<std::mutex> lk(mutex_);
        if (++workers_done_ == workers_.size()) {
          done_cv_.notify_one();
        }
      }
    }
  }

  HashFn hash_ = nullptr;
  uint32_t total_threads_ = 1;
  std::vector<std::thread> workers_;
  std::vector<uint8_t> main_scratch_;
  std::vector<uint32_t> order_;

  std::mutex mutex_;
  std::condition_variable start_cv_;
  std::condition_variable done_cv_;
  bool stopping_ = false;
  uint64_t epoch_ = 0;
  size_t workers_done_ = 0;
  std::atomic<size_t> next_job_{0};

  const pgr4::gfx::GuestMemory* cur_memory_ = nullptr;
  std::vector<TextureUploadSpec>* cur_jobs_ = nullptr;
  const std::vector<uint8_t*>* cur_slabs_ = nullptr;
};

}  // namespace pgr4::metal
