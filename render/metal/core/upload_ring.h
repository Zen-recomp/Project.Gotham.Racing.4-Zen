// Portable ring allocators and coalescing range caches for guest vertex, index, and float
// constant buffers (optimized for low per-draw CPU overhead and zero dropped draws).
//
// Per render/frame_api.h LIFETIME rules: the guest may overwrite vertices, indices, and constants
// as soon as Draw() returns. All three caches copy referenced data into GPU-visible buffers and
// grow automatically via a caller-supplied callback if full (never dropping a draw or returning
// zero constants).
//
// VertexRangeCache:
//   - Maintains strictly disjoint cached guest intervals in a sorted map, fronted by a 1024-slot
//     generation-stamped direct-mapped fast-hit cache (O(1) steady-state hits, zero dangling ptrs).
//   - Reuses any cached interval that CONTAINS a new request (0 memcpy, 0 alloc, exact sub-offset).
//   - Coalesces overlapping/adjacent intervals into one merged range, defer-freeing absorbed
//     slices until their last_used_frame completes on the GPU.
//   - Evicts completed entries and grows the backing buffer when full (preserving [0, old_cap)).
//
// IndexBufferCache:
//   - Flat open-addressed hash table (zero heap node allocations) + deferred-free + auto-growth.
//
// ConstantRingUploader:
//   - Packs `ShaderResult::float_constants` via `float_constant_map` (256-byte aligned).
//   - Flat open-addressed hash table with generation counter (`BeginFrame()` is O(1), zero frees).
//   - Deduplicates per (stage, version, shader_variant) and grows automatically if full.
//
// Plain C++20, no platform headers.
#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <type_traits>
#include <vector>

#include "primitive_conv.h"
#include "xenos_defs.h"

namespace pgr4::metal {

// Callback invoked when a backing ring/cache needs more capacity.
// Must allocate a new buffer of at least `new_capacity` bytes, copy `[0, old_capacity)` into
// `[0, old_capacity)` of the new buffer (keeping all existing offsets valid), retain the old
// buffer until prior in-flight GPU frames finish, and return the new writable pointer (or nullptr).
using BufferGrowFn = std::function<uint8_t*(uint64_t new_capacity)>;

namespace detail {
inline uint8_t* InvokeGrow(const BufferGrowFn& fn, uint64_t new_cap) {
  return fn ? fn(new_cap) : nullptr;
}
inline uint8_t* InvokeGrow(BufferGrowFn& fn, uint64_t new_cap) {
  return fn ? fn(new_cap) : nullptr;
}
inline uint8_t* InvokeGrow(BufferGrowFn&& fn, uint64_t new_cap) {
  return fn ? fn(new_cap) : nullptr;
}
template <typename F>
inline uint8_t* InvokeGrow(F&& fn, uint64_t new_cap) {
  return fn(new_cap);
}
}  // namespace detail

// Linear bump ring with frame-indexed retirement and safe growth.
class LinearRingAllocator {
 public:
  LinearRingAllocator() = default;
  explicit LinearRingAllocator(uint64_t capacity, uint64_t base_offset = 0) {
    Init(capacity, base_offset);
  }

  void Init(uint64_t capacity, uint64_t base_offset = 0) {
    base_offset_ = base_offset;
    capacity_ = capacity;
    head_ = 0;
    tail_ = 0;
    frames_.clear();
  }

  uint64_t Capacity() const { return capacity_; }
  uint64_t BaseOffset() const { return base_offset_; }
  uint64_t HeadOffset() const { return base_offset_ + head_; }
  uint64_t TotalBytes() const { return base_offset_ + capacity_; }
  uint64_t UsedBytes() const {
    return (head_ >= tail_) ? (head_ - tail_) : (capacity_ - tail_ + head_);
  }

  // Allocates `size` bytes aligned to `align` (power of 2). Returns false if ring is full.
  bool Allocate(uint64_t size, uint64_t align, uint64_t& offset_out) {
    if (capacity_ == 0 || size == 0 || size > capacity_) return false;
    align = std::max<uint64_t>(align, 4u);
    uint64_t aligned = (head_ + align - 1u) & ~(align - 1u);

    if (head_ >= tail_) {
      if (aligned + size <= capacity_) {
        offset_out = base_offset_ + aligned;
        head_ = aligned + size;
        return true;
      }
      // Wrap around to 0 (keep head_ < tail_ strictly so head_ == tail_ stays "empty").
      if (size < tail_) {
        offset_out = base_offset_;
        head_ = size;
        return true;
      }
      return false;
    }

    // Wrapped: head_ < tail_.
    if (aligned + size < tail_) {
      offset_out = base_offset_ + aligned;
      head_ = aligned + size;
      return true;
    }
    return false;
  }

  void GrowTo(uint64_t new_total_bytes) {
    if (new_total_bytes <= base_offset_ + capacity_) return;
    const uint64_t old_cap = capacity_;
    capacity_ = new_total_bytes - base_offset_;
    head_ = old_cap;
    tail_ = 0;
    frames_.clear();
  }

  void EndFrame(uint64_t frame_id) { frames_.push_back({frame_id, head_}); }

  void RetireCompleted(uint64_t completed_frame) {
    size_t consumed = 0;
    while (consumed < frames_.size() && frames_[consumed].frame_id <= completed_frame) {
      tail_ = frames_[consumed].end_offset;
      ++consumed;
    }
    if (consumed > 0) {
      frames_.erase(frames_.begin(), frames_.begin() + static_cast<ptrdiff_t>(consumed));
    }
  }

 private:
  struct FrameMark {
    uint64_t frame_id;
    uint64_t end_offset;
  };
  uint64_t base_offset_ = 0;
  uint64_t capacity_ = 0;
  uint64_t head_ = 0;
  uint64_t tail_ = 0;
  std::vector<FrameMark> frames_;
};

// Coalescing free-list sub-allocator with frame-deferred free reclamation and growth.
class DeferredFreeList {
 public:
  void Init(uint64_t capacity, uint64_t base_offset = 0) {
    base_offset_ = base_offset;
    capacity_ = capacity;
    free_blocks_.clear();
    deferred_.clear();
    if (capacity > 0) {
      free_blocks_.push_back({base_offset, capacity});
    }
  }

  uint64_t Capacity() const { return capacity_; }
  uint64_t TotalBytes() const { return base_offset_ + capacity_; }

  bool Allocate(uint64_t size, uint64_t align, uint64_t& offset_out) {
    if (size == 0 || capacity_ == 0) return false;
    align = std::max<uint64_t>(align, 16u);
    const uint64_t req = (size + align - 1u) & ~(align - 1u);
    for (size_t i = 0; i < free_blocks_.size(); ++i) {
      Block& b = free_blocks_[i];
      uint64_t aligned = (b.offset + align - 1u) & ~(align - 1u);
      uint64_t pad = aligned - b.offset;
      if (pad + req <= b.size) {
        offset_out = aligned;
        uint64_t tail_off = aligned + req;
        uint64_t tail_size = (b.offset + b.size) - tail_off;
        if (pad > 0 && tail_size > 0) {
          b.size = pad;
          free_blocks_.insert(free_blocks_.begin() + static_cast<ptrdiff_t>(i + 1),
                              {tail_off, tail_size});
        } else if (pad > 0) {
          b.size = pad;
        } else if (tail_size > 0) {
          b.offset = tail_off;
          b.size = tail_size;
        } else {
          free_blocks_.erase(free_blocks_.begin() + static_cast<ptrdiff_t>(i));
        }
        return true;
      }
    }
    return false;
  }

  void FreeDeferred(uint64_t offset, uint64_t size, uint64_t align, uint64_t last_used_frame) {
    align = std::max<uint64_t>(align, 16u);
    const uint64_t req = (size + align - 1u) & ~(align - 1u);
    deferred_.push_back({offset, req, last_used_frame});
  }

  void RetireCompleted(uint64_t completed_frame) {
    size_t write_idx = 0;
    bool added = false;
    for (size_t i = 0; i < deferred_.size(); ++i) {
      if (deferred_[i].last_used_frame <= completed_frame) {
        free_blocks_.push_back({deferred_[i].offset, deferred_[i].size});
        added = true;
      } else {
        deferred_[write_idx++] = deferred_[i];
      }
    }
    deferred_.resize(write_idx);
    if (added) Coalesce();
  }

  void GrowTo(uint64_t new_total_bytes) {
    const uint64_t old_end = base_offset_ + capacity_;
    if (new_total_bytes <= old_end) return;
    free_blocks_.push_back({old_end, new_total_bytes - old_end});
    capacity_ = new_total_bytes - base_offset_;
    Coalesce();
  }

 private:
  struct Block {
    uint64_t offset;
    uint64_t size;
  };
  struct DeferredBlock {
    uint64_t offset;
    uint64_t size;
    uint64_t last_used_frame;
  };

  void Coalesce() {
    if (free_blocks_.size() <= 1) return;
    std::sort(free_blocks_.begin(), free_blocks_.end(),
              [](const Block& a, const Block& b) { return a.offset < b.offset; });
    size_t out = 0;
    for (size_t i = 1; i < free_blocks_.size(); ++i) {
      if (free_blocks_[out].offset + free_blocks_[out].size == free_blocks_[i].offset) {
        free_blocks_[out].size += free_blocks_[i].size;
      } else {
        free_blocks_[++out] = free_blocks_[i];
      }
    }
    free_blocks_.resize(out + 1);
  }

  uint64_t base_offset_ = 0;
  uint64_t capacity_ = 0;
  std::vector<Block> free_blocks_;
  std::vector<DeferredBlock> deferred_;
};

// Interval-coalescing persistent cache for guest vertex ranges inside one backing buffer
// (bound as kBufferMemory). Fronted by a 1024-slot value-only fast-hit table for O(1) hits.
class VertexRangeCache {
 public:
  void Init(uint64_t total_capacity, uint64_t /*unused_persistent_cap*/ = 0) {
    alloc_.Init(total_capacity, 0);
    intervals_.clear();
    frame_ = 1;
    completed_frame_ = 0;
    bytes_copied_ = 0;
    InvalidateFastHits();
  }

  void BeginFrame(uint64_t frame_id, uint64_t completed_frame) {
    frame_ = frame_id;
    completed_frame_ = completed_frame;
    alloc_.RetireCompleted(completed_frame);
  }

  void EndFrame(uint64_t /*frame_id*/) {}

  uint64_t Capacity() const { return alloc_.Capacity(); }
  uint64_t BytesCopied() const { return bytes_copied_; }
  uint32_t Generation() const { return fast_gen_; }
  void ResetBytesCopied() { bytes_copied_ = 0; }

  void Invalidate(uint32_t addr, uint32_t size) {
    if (size == 0 || intervals_.empty()) return;
    const uint64_t req_start = addr;
    const uint64_t req_end = req_start + size;

    auto it = intervals_.lower_bound(addr);
    if (it != intervals_.begin()) {
      auto prev = std::prev(it);
      if (uint64_t(prev->second.guest_addr) + prev->second.size > req_start) {
        it = prev;
      }
    }
    bool removed = false;
    while (it != intervals_.end() && uint64_t(it->second.guest_addr) < req_end) {
      alloc_.FreeDeferred(it->second.ring_offset, it->second.size, 16u,
                          it->second.last_used_frame);
      it = intervals_.erase(it);
      removed = true;
    }
    if (removed) InvalidateFastHits();
  }

  template <typename GrowFn>
  bool Acquire(const uint8_t* guest_phys, uint64_t guest_size, uint8_t*& ring_base,
               uint32_t guest_addr, uint32_t size, uint64_t& ring_offset_out, bool& cache_hit_out,
               GrowFn&& grow_cb) {
    cache_hit_out = false;
    if (size == 0) {
      ring_offset_out = 0;
      cache_hit_out = true;
      return true;
    }
    if (!guest_phys || !ring_base || uint64_t(guest_addr) + size > guest_size) return false;

    const uint64_t req_start = guest_addr;
    const uint64_t req_end = req_start + size;

    // 0. O(1) fast-hit check (valid only when already stamped for `frame_` and current gen).
    FastHit& fh = fast_[FastSlot(guest_addr)];
    if (fh.gen == fast_gen_ && fh.stamped_frame == frame_ && fh.start <= req_start &&
        req_end <= fh.end) {
      ring_offset_out = fh.ring_offset + (req_start - fh.start);
      cache_hit_out = true;
      return true;
    }

    // 1. Fast containment check against existing disjoint intervals.
    auto it = intervals_.upper_bound(guest_addr);
    if (it != intervals_.begin()) {
      auto prev = std::prev(it);
      const uint64_t e_start = prev->second.guest_addr;
      const uint64_t e_end = e_start + prev->second.size;
      if (e_start <= req_start && req_end <= e_end) {
        prev->second.last_used_frame = frame_;
        ring_offset_out = prev->second.ring_offset + (req_start - e_start);
        fh = {e_start, e_end, prev->second.ring_offset, frame_, fast_gen_};
        cache_hit_out = true;
        return true;
      }
      if (e_end >= req_start) {
        it = prev;
      }
    }

    // 2. Collect all overlapping or adjacent intervals and compute their union.
    uint64_t merged_start = req_start;
    uint64_t merged_end = req_end;
    auto first_ov = it;
    auto scan = it;
    while (scan != intervals_.end() && uint64_t(scan->second.guest_addr) <= merged_end) {
      merged_start = std::min<uint64_t>(merged_start, scan->second.guest_addr);
      merged_end = std::max<uint64_t>(merged_end,
                                      uint64_t(scan->second.guest_addr) + scan->second.size);
      ++scan;
    }
    if (merged_end > guest_size) merged_end = guest_size;
    const uint32_t merged_addr = static_cast<uint32_t>(merged_start);
    const uint32_t merged_size = static_cast<uint32_t>(merged_end - merged_start);

    // 3. Drop absorbed intervals before allocating (eviction erases map entries).
    bool erased = false;
    for (auto del = first_ov; del != scan;) {
      alloc_.FreeDeferred(del->second.ring_offset, del->second.size, 16u,
                          del->second.last_used_frame);
      del = intervals_.erase(del);
      erased = true;
    }
    if (erased) InvalidateFastHits();

    // 4. Allocate space for the merged interval (evicting completed entries or growing).
    uint64_t offset = 0;
    if (!AllocateWithEvictOrGrow(merged_size, ring_base, offset, grow_cb)) {
      return false;
    }

    std::memcpy(ring_base + offset, guest_phys + merged_addr, merged_size);
    bytes_copied_ += merged_size;
    intervals_.emplace(merged_addr, Entry{merged_addr, merged_size, offset, frame_});
    fast_[FastSlot(guest_addr)] = {merged_start, merged_end, offset, frame_, fast_gen_};
    ring_offset_out = offset + (req_start - merged_start);
    return true;
  }

  bool Acquire(const uint8_t* guest_phys, uint64_t guest_size, uint8_t* ring_base,
               uint32_t guest_addr, uint32_t size, uint64_t& ring_offset_out, bool& cache_hit_out) {
    uint8_t* ptr = ring_base;
    return Acquire(guest_phys, guest_size, ptr, guest_addr, size, ring_offset_out, cache_hit_out,
                   BufferGrowFn{});
  }

  template <typename GrowFn>
  bool CopyAndPatchVertexFetches(const uint8_t* guest_phys, uint64_t guest_size,
                                 uint8_t*& ring_base, const uint32_t vertex_fetch_slots[3],
                                 uint32_t patched_fetch[192], uint32_t* copied_ranges,
                                 GrowFn&& grow_cb) {
    uint32_t copied = 0;
    for (uint32_t w = 0; w < 3u; ++w) {
      uint32_t bits = vertex_fetch_slots[w];
      while (bits) {
        uint32_t b = uint32_t(std::countr_zero(bits));
        bits &= bits - 1u;
        uint32_t slot = w * 32u + b;
        const uint32_t w0 = patched_fetch[slot * 2u];
        if ((w0 & 3u) != static_cast<uint32_t>(xenos::FetchConstantType::kVertex)) {
          continue;
        }
        const uint32_t w1 = patched_fetch[slot * 2u + 1u];
        const uint32_t byte_addr = w0 & ~3u;
        const uint32_t byte_size = ((w1 >> 2) & 0xFFFFFFu) << 2;
        if (byte_size == 0) continue;
        uint64_t ring_off = 0;
        bool hit = false;
        if (!Acquire(guest_phys, guest_size, ring_base, byte_addr, byte_size, ring_off, hit,
                     grow_cb)) {
          return false;
        }
        if (!hit) ++copied;
        patched_fetch[slot * 2u] = (static_cast<uint32_t>(ring_off) & ~3u) | (w0 & 3u);
      }
    }
    if (copied_ranges) *copied_ranges = copied;
    return true;
  }

  bool CopyAndPatchVertexFetches(const uint8_t* guest_phys, uint64_t guest_size,
                                 uint8_t* ring_base, const uint32_t vertex_fetch_slots[3],
                                 uint32_t patched_fetch[192], uint32_t* copied_ranges = nullptr) {
    uint8_t* ptr = ring_base;
    return CopyAndPatchVertexFetches(guest_phys, guest_size, ptr, vertex_fetch_slots,
                                     patched_fetch, copied_ranges, BufferGrowFn{});
  }

  size_t CachedCount() const { return intervals_.size(); }
  size_t PersistentCount() const { return intervals_.size(); }

 private:
  struct Entry {
    uint32_t guest_addr = 0;
    uint32_t size = 0;
    uint64_t ring_offset = 0;
    uint64_t last_used_frame = 0;
  };
  struct FastHit {
    uint64_t start = 0;
    uint64_t end = 0;
    uint64_t ring_offset = 0;
    uint64_t stamped_frame = 0;
    uint32_t gen = 0;
  };

  static constexpr size_t kFastSlots = 1024;
  static uint32_t FastSlot(uint32_t addr) {
    return ((addr >> 4) * 2654435761u) >> 22;
  }
  void InvalidateFastHits() {
    ++fast_gen_;
    if (fast_gen_ == 0) {
      fast_gen_ = 1;
      std::memset(fast_, 0, sizeof(fast_));
    }
  }

  template <typename GrowFn>
  bool AllocateWithEvictOrGrow(uint64_t size, uint8_t*& ring_base, uint64_t& offset_out,
                               GrowFn&& grow_cb) {
    if (alloc_.Allocate(size, 16u, offset_out)) return true;

    bool evicted = false;
    for (auto it = intervals_.begin(); it != intervals_.end();) {
      if (it->second.last_used_frame <= completed_frame_) {
        alloc_.FreeDeferred(it->second.ring_offset, it->second.size, 16u,
                            it->second.last_used_frame);
        it = intervals_.erase(it);
        evicted = true;
      } else {
        ++it;
      }
    }
    if (evicted) InvalidateFastHits();
    alloc_.RetireCompleted(completed_frame_);
    if (alloc_.Allocate(size, 16u, offset_out)) return true;

    uint64_t new_cap = std::max(alloc_.TotalBytes() * 2u, alloc_.TotalBytes() + size + 4096u);
    new_cap = (new_cap + 65535u) & ~uint64_t(65535u);
    uint8_t* next_ptr = detail::InvokeGrow(grow_cb, new_cap);
    if (!next_ptr) return false;
    ring_base = next_ptr;
    alloc_.GrowTo(new_cap);
    return alloc_.Allocate(size, 16u, offset_out);
  }

  DeferredFreeList alloc_;
  std::map<uint32_t, Entry> intervals_;
  FastHit fast_[kFastSlots]{};
  uint32_t fast_gen_ = 1;
  uint64_t frame_ = 1;
  uint64_t completed_frame_ = 0;
  uint64_t bytes_copied_ = 0;
};

// Cache for converted / byte-swapped host index buffers using a flat open-addressed hash table.
struct IndexBufferCacheKey {
  uint32_t guest_addr = 0;
  uint32_t count = 0;
  uint8_t prim = 0;
  uint8_t index_format = 0;
  uint8_t index_endian = 0;
  uint8_t flags = 0;  // bit 0: reset_enable, bit 1: provoking_last
  uint32_t reset_index = 0;

  bool operator==(const IndexBufferCacheKey&) const = default;
  uint64_t Hash() const {
    uint64_t a = 0, b = 0;
    std::memcpy(&a, this, 8);
    std::memcpy(&b, reinterpret_cast<const uint8_t*>(this) + 8, 8);
    uint64_t h = (a * 0x9E3779B97F4A7C15ull) ^ (b * 0xBF58476D1CE4E5B9ull);
    h ^= h >> 33;
    h *= 0xFF51AFD7ED558CCDull;
    return h ^ (h >> 33);
  }
};
static_assert(sizeof(IndexBufferCacheKey) == 16);

class IndexBufferCache {
 public:
  struct CachedEntry {
    uint32_t guest_addr = 0;
    uint32_t guest_bytes = 0;
    uint32_t alloc_bytes = 0;
    uint64_t ring_offset = 0;
    uint32_t out_index_count = 0;
    bool out_32bit = false;
    uint64_t last_used_frame = 0;
  };

  void Init(uint64_t total_capacity, uint64_t /*unused*/ = 0) {
    alloc_.Init(total_capacity, 0);
    table_.assign(4096, Slot{});
    page_entries_.clear();
    live_count_ = 0;
    used_slots_ = 0;
    last_valid_ = false;
    frame_ = 1;
    completed_frame_ = 0;
  }

  void BeginFrame(uint64_t frame_id, uint64_t completed_frame) {
    frame_ = frame_id;
    completed_frame_ = completed_frame;
    last_valid_ = false;
    alloc_.RetireCompleted(completed_frame);
  }

  void EndFrame(uint64_t /*frame_id*/) {}

  void Invalidate(uint32_t addr, uint32_t size) {
    if (size == 0 || live_count_ == 0) return;
    // Only the entries on the written pages: the table grows with every index buffer seen.
    const uint64_t end = uint64_t(addr) + size;
    const uint64_t last = std::min<uint64_t>(((end - 1u) >> 12) + 1u, page_entries_.size());
    for (uint64_t p = addr >> 12; p < last; ++p) {
      const std::vector<uint32_t>& on_page = page_entries_[p];
      for (size_t i = 0; i < on_page.size();) {
        Slot& s = table_[on_page[i]];
        const uint64_t e_start = s.entry.guest_addr;
        if (e_start < end && uint64_t(addr) < e_start + s.entry.guest_bytes) {
          Drop(s);  // puts another entry in place i
        } else {
          ++i;
        }
      }
    }
  }

  template <typename GrowFn>
  bool Acquire(const PrimitivePlan& plan, xenos::PrimitiveType prim, uint32_t count,
               pgr4::gfx::IndexFormat index_format, uint32_t guest_addr,
               const uint8_t* guest_phys, uint64_t guest_size, xenos::Endian index_endian,
               bool reset_enable, uint32_t reset_index, bool provoking_last, uint8_t*& ring_base,
               CachedEntry& out, bool& cache_hit, GrowFn&& grow_cb) {
    cache_hit = false;
    IndexBufferCacheKey key{};
    key.guest_addr = (index_format == pgr4::gfx::IndexFormat::kNone) ? 0u : guest_addr;
    key.count = count;
    key.prim = static_cast<uint8_t>(prim);
    key.index_format = static_cast<uint8_t>(index_format);
    key.index_endian = static_cast<uint8_t>(index_endian);
    key.flags = (reset_enable ? 1u : 0u) | (provoking_last ? 2u : 0u);
    key.reset_index = reset_enable ? (reset_index & 0xFFFFFFu) : 0u;

    if (last_valid_ && key == last_key_) {
      out = last_entry_;
      cache_hit = true;
      return true;
    }

    const uint32_t h = static_cast<uint32_t>(key.Hash());
    if (Slot* found = FindSlot(key, h)) {
      found->entry.last_used_frame = frame_;
      out = found->entry;
      last_valid_ = true;
      last_key_ = key;
      last_entry_ = out;
      cache_hit = true;
      return true;
    }

    const bool indexed = index_format != pgr4::gfx::IndexFormat::kNone;
    const uint32_t guest_bytes =
        indexed ? count * (index_format == pgr4::gfx::IndexFormat::k32 ? 4u : 2u) : 0u;
    const uint8_t* src = nullptr;
    if (indexed) {
      if (!guest_phys || uint64_t(guest_addr) + guest_bytes > guest_size) return false;
      src = guest_phys + guest_addr;
    }

    uint32_t out_count = 0;
    if (!ConvertIndexBuffer(plan, prim, count, index_format, src, guest_bytes, index_endian,
                            reset_enable, reset_index, provoking_last, scratch_, out_count)) {
      return false;
    }
    if (scratch_.empty()) {
      out = {};
      return true;
    }

    uint64_t offset = 0;
    if (!AllocateWithEvictOrGrow(scratch_.size(), ring_base, offset, grow_cb)) return false;

    std::memcpy(ring_base + offset, scratch_.data(), scratch_.size());

    CachedEntry e{};
    e.guest_addr = key.guest_addr;
    e.guest_bytes = guest_bytes;
    e.alloc_bytes = static_cast<uint32_t>(scratch_.size());
    e.ring_offset = offset;
    e.out_index_count = out_count;
    e.out_32bit = plan.output_index_32bit;
    e.last_used_frame = frame_;
    InsertSlot(key, h, e);
    last_valid_ = true;
    last_key_ = key;
    last_entry_ = e;
    out = e;
    return true;
  }

  bool Acquire(const PrimitivePlan& plan, xenos::PrimitiveType prim, uint32_t count,
               pgr4::gfx::IndexFormat index_format, uint32_t guest_addr,
               const uint8_t* guest_phys, uint64_t guest_size, xenos::Endian index_endian,
               bool reset_enable, uint32_t reset_index, bool provoking_last, uint8_t* ring_base,
               CachedEntry& out, bool& cache_hit) {
    uint8_t* ptr = ring_base;
    return Acquire(plan, prim, count, index_format, guest_addr, guest_phys, guest_size,
                   index_endian, reset_enable, reset_index, provoking_last, ptr, out, cache_hit,
                   BufferGrowFn{});
  }

  size_t CachedCount() const { return live_count_; }

 private:
  // A 32-bit probe hash keeps each slot on one 64-byte boundary.
  // Hits still require equality of the entire key, including endian/reset.
  struct alignas(64) Slot {
    IndexBufferCacheKey key{};
    uint32_t hash = 0;
    uint8_t state = 0;  // 0 = empty, 1 = live, 2 = tombstone
    CachedEntry entry{};
  };
  static_assert(sizeof(Slot) == 64);

  // Adds a live slot to the lists of the 4 KB guest pages its indices came from, or takes it out.
  void ListPages(const Slot& s, bool add) {
    const CachedEntry& e = s.entry;
    if (e.guest_bytes == 0) return;
    const uint32_t slot = uint32_t(&s - table_.data());
    const size_t last = size_t((uint64_t(e.guest_addr) + e.guest_bytes - 1u) >> 12);
    if (page_entries_.size() <= last) page_entries_.resize(last + 1u);
    for (size_t p = e.guest_addr >> 12; p <= last; ++p) {
      std::vector<uint32_t>& on_page = page_entries_[p];
      if (add) {
        on_page.push_back(slot);
      } else {
        *std::find(on_page.begin(), on_page.end(), slot) = on_page.back();
        on_page.pop_back();
      }
    }
  }

  void Drop(Slot& s) {
    alloc_.FreeDeferred(s.entry.ring_offset, s.entry.alloc_bytes, 16u, s.entry.last_used_frame);
    ListPages(s, false);
    s.state = 2;  // tombstone
    --live_count_;
    last_valid_ = false;
  }

  Slot* FindSlot(const IndexBufferCacheKey& key, uint32_t h) {
    const size_t mask = table_.size() - 1u;
    size_t idx = size_t(h) & mask;
    for (;;) {
      Slot& s = table_[idx];
      if (s.state == 0) return nullptr;
      if (s.state == 1 && s.hash == h && s.key == key) return &s;
      idx = (idx + 1u) & mask;
    }
  }

  void Rehash(size_t new_cap) {
    for (const Slot& s : table_) {
      if (s.state == 1) ListPages(s, false);
    }
    std::vector<Slot> old = std::move(table_);
    table_.assign(new_cap, Slot{});
    used_slots_ = 0;
    const size_t mask = new_cap - 1u;
    for (const Slot& s : old) {
      if (s.state != 1) continue;
      size_t idx = size_t(s.hash) & mask;
      while (table_[idx].state == 1) idx = (idx + 1u) & mask;
      table_[idx] = s;
      ListPages(table_[idx], true);
      ++used_slots_;
    }
  }

  void InsertSlot(const IndexBufferCacheKey& key, uint32_t h, const CachedEntry& e) {
    if ((used_slots_ + 1u) * 10u >= table_.size() * 7u) {
      size_t next_cap = (live_count_ * 2u >= table_.size()) ? (table_.size() * 2u) : table_.size();
      Rehash(next_cap);
    }
    const size_t mask = table_.size() - 1u;
    size_t idx = size_t(h) & mask;
    size_t first_tomb = SIZE_MAX;
    for (;;) {
      Slot& s = table_[idx];
      if (s.state == 0) {
        size_t dst = (first_tomb != SIZE_MAX) ? first_tomb : idx;
        if (first_tomb == SIZE_MAX) ++used_slots_;
        table_[dst] = {key, h, 1, e};
        ListPages(table_[dst], true);
        ++live_count_;
        return;
      }
      if (s.state == 2 && first_tomb == SIZE_MAX) first_tomb = idx;
      if (s.state == 1 && s.hash == h && s.key == key) {
        s.entry = e;
        return;
      }
      idx = (idx + 1u) & mask;
    }
  }

  template <typename GrowFn>
  bool AllocateWithEvictOrGrow(uint64_t size, uint8_t*& ring_base, uint64_t& offset_out,
                               GrowFn&& grow_cb) {
    if (alloc_.Allocate(size, 16u, offset_out)) return true;
    last_valid_ = false;
    for (Slot& s : table_) {
      if (s.state == 1 && s.entry.last_used_frame <= completed_frame_) Drop(s);
    }
    alloc_.RetireCompleted(completed_frame_);
    if (alloc_.Allocate(size, 16u, offset_out)) return true;

    uint64_t new_cap = std::max(alloc_.TotalBytes() * 2u, alloc_.TotalBytes() + size + 4096u);
    new_cap = (new_cap + 65535u) & ~uint64_t(65535u);
    uint8_t* next_ptr = detail::InvokeGrow(grow_cb, new_cap);
    if (!next_ptr) return false;
    ring_base = next_ptr;
    alloc_.GrowTo(new_cap);
    return alloc_.Allocate(size, 16u, offset_out);
  }

  DeferredFreeList alloc_;
  std::vector<Slot> table_;
  std::vector<std::vector<uint32_t>> page_entries_;  // live slots by guest page
  size_t live_count_ = 0;
  size_t used_slots_ = 0;
  bool last_valid_ = false;
  IndexBufferCacheKey last_key_{};
  CachedEntry last_entry_{};
  std::vector<uint8_t> scratch_;
  uint64_t frame_ = 1;
  uint64_t completed_frame_ = 0;
};

// Packed, version-and-shader-deduplicated float constant ring uploader.
// Uses a compact 24-byte-slot flat open-addressed hash table + 1-entry per-stage fast cache.
class ConstantRingUploader {
 public:
  static constexpr uint64_t kZeroBlockBytes = 4096u;
  static constexpr uint64_t kMetalConstAlign = 256u;

  void Init(uint64_t total_capacity) {
    ring_.Init(total_capacity > kZeroBlockBytes ? total_capacity - kZeroBlockBytes : 0u,
               kZeroBlockBytes);
    table_.assign(8192u, Slot{});
    gen_ = 1;
    count_ = 0;
    last_ver_[0] = last_ver_[1] = 0;
    last_var_[0] = last_var_[1] = 0;
    last_off_[0] = last_off_[1] = 0;
    blocks_uploaded_ = 0;
    bytes_uploaded_ = 0;
  }

  void BeginFrame(uint64_t completed_frame) {
    ring_.RetireCompleted(completed_frame);
    ++gen_;
    if (gen_ == 0) {
      gen_ = 1;
      for (Slot& s : table_) s.gen = 0;
    }
    count_ = 0;
    last_ver_[0] = last_ver_[1] = 0;
    blocks_uploaded_ = 0;
    bytes_uploaded_ = 0;
  }

  void EndFrame(uint64_t frame_id) { ring_.EndFrame(frame_id); }

  uint32_t BlocksUploaded() const { return blocks_uploaded_; }
  // Overlap acquiring the next destination cache lines with state decoding.
  // Hints only, never reserve a range or dereference beyond the allocation.
  void Prefetch(uint8_t* base) const {
#if defined(__clang__) || defined(__GNUC__)
    const uint64_t start = ring_.HeadOffset();
    if (base && start + 2048 <= ring_.TotalBytes()) {
      for (unsigned i = 0; i < 2048; i += 128) __builtin_prefetch(base + start + i, 1, 3);
    }
#else
    (void)base;
#endif
  }
  uint64_t BytesUploaded() const { return bytes_uploaded_; }
  uint64_t TotalBytes() const { return ring_.TotalBytes(); }

  template <typename GrowFn = BufferGrowFn>
  bool Upload(bool is_pixel, uint64_t shader_variant_key, const pgr4::gfx::ConstantBlock& blk,
              uint32_t float_constants, const std::vector<uint8_t>& float_constant_map,
              uint8_t*& ring_base, uint64_t& offset_out, GrowFn&& grow_cb = BufferGrowFn{}) {
    if (!blk.data || !ring_base || float_constants == 0) {
      offset_out = 0;
      return true;
    }
    const uint32_t st = is_pixel ? 1u : 0u;
    if (blk.version != 0 && blk.version == last_ver_[st] &&
        shader_variant_key == last_var_[st]) {
      offset_out = last_off_[st];
      return true;
    }

    const uint32_t count = std::min(float_constants, 256u);
    const uint32_t copy_bytes = count * 16u;
    const uint32_t alloc_bytes =
        static_cast<uint32_t>((copy_bytes + kMetalConstAlign - 1u) & ~(kMetalConstAlign - 1u));

    const uint64_t stage_bit = is_pixel ? (1ull << 63) : 0ull;
    const uint64_t ver_tagged = (blk.version & ~(1ull << 63)) | stage_bit;
    size_t insert_slot = SIZE_MAX;

    if (blk.version != 0) {
      if ((count_ + 1u) * 10u >= table_.size() * 7u) {
        GrowTable();
      }
      const size_t mask = table_.size() - 1u;
      uint64_t h = (ver_tagged ^ (shader_variant_key * 0x9E3779B97F4A7C15ull));
      h ^= h >> 33;
      h *= 0xFF51AFD7ED558CCDull;
      size_t idx = size_t(h ^ (h >> 33)) & mask;
      for (;;) {
        Slot& s = table_[idx];
        if (s.gen != gen_) {
          insert_slot = idx;
          break;
        }
        if (s.ver_tagged == ver_tagged && s.shader_variant == shader_variant_key) {
          const uint64_t cached_off = uint64_t(s.offset_div256) << 8;
          last_ver_[st] = blk.version;
          last_var_[st] = shader_variant_key;
          last_off_[st] = cached_off;
          offset_out = cached_off;
          return true;
        }
        idx = (idx + 1u) & mask;
      }
    }

    uint64_t off = 0;
    if (!ring_.Allocate(alloc_bytes, kMetalConstAlign, off)) {
      uint64_t new_cap =
          std::max(ring_.TotalBytes() * 2u, ring_.TotalBytes() + uint64_t(alloc_bytes) + 65536u);
      new_cap = (new_cap + 65535u) & ~uint64_t(65535u);
      uint8_t* next_ptr = detail::InvokeGrow(grow_cb, new_cap);
      if (!next_ptr) return false;
      ring_base = next_ptr;
      ring_.GrowTo(new_cap);
      if (!ring_.Allocate(alloc_bytes, kMetalConstAlign, off)) return false;
    }

    uint8_t* dst = ring_base + off;
    if (float_constant_map.empty()) {
      std::memcpy(dst, blk.data, copy_bytes);
    } else {
      const uint32_t* src = blk.data;
      const uint32_t mapped =
          std::min<uint32_t>(count, static_cast<uint32_t>(float_constant_map.size()));
      const uint8_t* map_ptr = float_constant_map.data();
      uint32_t n = 0;
      for (; n + 4u <= mapped; n += 4u) {
        std::memcpy(dst + size_t(n + 0u) * 16u, src + size_t(map_ptr[n + 0u]) * 4u, 16u);
        std::memcpy(dst + size_t(n + 1u) * 16u, src + size_t(map_ptr[n + 1u]) * 4u, 16u);
        std::memcpy(dst + size_t(n + 2u) * 16u, src + size_t(map_ptr[n + 2u]) * 4u, 16u);
        std::memcpy(dst + size_t(n + 3u) * 16u, src + size_t(map_ptr[n + 3u]) * 4u, 16u);
      }
      for (; n < mapped; ++n) {
        std::memcpy(dst + size_t(n) * 16u, src + size_t(map_ptr[n]) * 4u, 16u);
      }
      for (; n < count; ++n) {
        std::memcpy(dst + size_t(n) * 16u, src + size_t(n) * 4u, 16u);
      }
    }

    ++blocks_uploaded_;
    bytes_uploaded_ += alloc_bytes;
    if (insert_slot != SIZE_MAX) {
      table_[insert_slot] = {ver_tagged, shader_variant_key, static_cast<uint32_t>(off >> 8), gen_};
      ++count_;
      last_ver_[st] = blk.version;
      last_var_[st] = shader_variant_key;
      last_off_[st] = off;
    }
    offset_out = off;
    return true;
  }

 private:
  struct Slot {
    uint64_t ver_tagged = 0;
    uint64_t shader_variant = 0;
    uint32_t offset_div256 = 0;
    uint32_t gen = 0;
  };
  static_assert(sizeof(Slot) == 24);

  void GrowTable() {
    std::vector<Slot> old = std::move(table_);
    table_.assign(old.size() * 2u, Slot{});
    const size_t mask = table_.size() - 1u;
    for (const Slot& s : old) {
      if (s.gen != gen_) continue;
      uint64_t h = (s.ver_tagged ^ (s.shader_variant * 0x9E3779B97F4A7C15ull));
      h ^= h >> 33;
      h *= 0xFF51AFD7ED558CCDull;
      size_t idx = size_t(h ^ (h >> 33)) & mask;
      while (table_[idx].gen == gen_) idx = (idx + 1u) & mask;
      table_[idx] = s;
    }
  }

  LinearRingAllocator ring_;
  std::vector<Slot> table_;
  uint32_t gen_ = 1;
  size_t count_ = 0;
  uint64_t last_ver_[2]{};
  uint64_t last_var_[2]{};
  uint64_t last_off_[2]{};
  uint32_t blocks_uploaded_ = 0;
  uint64_t bytes_uploaded_ = 0;
};

}  // namespace pgr4::metal
