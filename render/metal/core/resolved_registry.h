// Portable registry for GPU-resident resolved textures (2D, 2DArray, Cube, and mip chains).
//
// Solves Review Points 1 and 6 in pure C++20 so both MetalResolver/MetalTextureCache and
// the tools share identical keying, subresource addressing, lookup, and
// guest-extent range invalidation:
//   - Keys each resolved texture by its whole-texture identity (base_page, dimension, level-0
//     size, format), creating all cube faces / array slices / mip levels in one texture.
//   - Registers every (level, slice) physical address (including resolve.dest_base) so a sample
//     can find the texture via its base address, cube-face address, or mip-level address.
//   - Tracks exact guest physical extents (base_bytes + mips_bytes from GetGuestExtents) so
//     Invalidate(addr, size) never evicts neighbours due to larger host pixel formats (e.g. RGBA16F).
#pragma once

#include <algorithm>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "rt_tracker.h"
#include "texture_layout.h"

namespace pgr4::metal {

using ResolvedImageId = uint32_t;
inline constexpr ResolvedImageId kInvalidResolvedImage = UINT32_MAX;

struct ResolvedTextureKey {
  uint32_t base_page = 0;
  uint32_t mip_page = 0;
  uint16_t width = 0;       // guest level-0 width
  uint16_t height = 0;      // guest level-0 height
  uint16_t host_width = 0;  // host level-0 width (scaled for screen-size surfaces)
  uint16_t host_height = 0; // host level-0 height
  uint16_t array_size = 1;  // 6 for Cube, stack_depth for 2DArray, 1 for 2D
  uint8_t mip_levels = 1;
  xenos::DataDimension dimension = xenos::DataDimension::k2DOrStacked;
  MetalPixelFormat metal_format = MetalPixelFormat::kInvalid;
  bool is_depth = false;
  bool scaled = false;
  bool rb_swapped = false;
};

struct ResolvedImageEntry {
  ResolvedImageId id = kInvalidResolvedImage;
  ResolvedTextureKey key{};
  TextureKey guest_key{};
  uint32_t base_addr = 0;
  uint32_t base_bytes = 0;
  uint32_t mip_addr = 0;
  uint32_t mips_bytes = 0;
  uint64_t seq = 0;
  bool valid = false;
};

struct ResolvedLookupResult {
  ResolvedImageId id = kInvalidResolvedImage;
  uint32_t base_level = 0;
  uint32_t level_count = 1;
  uint32_t base_slice = 0;
  uint32_t slice_count = 1;
  uint64_t seq = 0;
  bool rb_swapped = false;
  const ResolvedImageEntry* entry = nullptr;
};

class ResolvedImageRegistry {
 public:
  void Reset() {
    entries_.clear();
    addr_map_.clear();
    base_index_.clear();
    seq_ = 0;
  }

  // Registers (or finds/upgrades) the whole-texture entry for a ResolveDestDesc.
  // `recreated_out` is true whenever the backing GPU/CPU texture must be allocated (or grown).
  const ResolvedImageEntry& RegisterResolve(const ResolveDestDesc& dest, bool is_depth,
                                            bool& recreated_out) {
    recreated_out = false;
    TextureKey tk = dest.texture_key;
    const MetalPixelFormat fmt =
        (dest.metal_format != MetalPixelFormat::kInvalid) ? dest.metal_format
                                                          : MetalPixelFormat::kRGBA8Unorm;

    // Synthesize a valid TextureKey if the resolve had no valid dest_fetch.
    if (tk.width == 0 || tk.height == 0) {
      tk = {};
      tk.base_page = (dest.guest_address >> 12) & 0xFFFFFu;
      tk.width = std::max(dest.width, 1u);
      tk.height = std::max(dest.height, 1u);
      tk.depth_or_array_size = std::max(dest.dst_slice + 1u, 1u);
      tk.dimension = xenos::DataDimension::k2DOrStacked;
      tk.format = dest.guest_format;
      tk.mip_max_level = dest.dst_level;
    }

    uint16_t want_slices =
        static_cast<uint16_t>(std::max<uint32_t>(tk.array_size(), dest.dst_slice + 1u));
    if (tk.dimension == xenos::DataDimension::kCube) {
      want_slices = std::max<uint16_t>(want_slices, 6u);
    }
    uint8_t want_mips =
        static_cast<uint8_t>(std::max<uint32_t>(tk.mip_levels(), dest.dst_level + 1u));
    // Clamp mip levels to the maximum legal chain for (width, height).
    uint32_t max_dim = std::max<uint32_t>(tk.width, tk.height);
    uint8_t max_legal_mips = static_cast<uint8_t>(xenos::Log2Floor(max_dim) + 1u);
    want_mips = std::min(want_mips, max_legal_mips);

    const uint32_t base_addr = tk.base_page << 12;
    const uint32_t mip_addr = tk.mip_page << 12;
    const uint16_t want_host_w = static_cast<uint16_t>(
        (dest.scaled && dest.dst_level == 0u && dest.host_width > 0u) ? dest.host_width : tk.width);
    const uint16_t want_host_h = static_cast<uint16_t>(
        (dest.scaled && dest.dst_level == 0u && dest.host_height > 0u) ? dest.host_height
                                                                       : tk.height);
    const bool want_scaled = dest.scaled && dest.dst_level == 0u;

    // Look for an existing valid entry matching this texture's base address.
    ResolvedImageId id = kInvalidResolvedImage;
    auto bit = base_index_.find(base_addr);
    if (bit != base_index_.end() && bit->second < entries_.size() && entries_[bit->second].valid &&
        entries_[bit->second].base_addr == base_addr) {  // slots are reused, so check the owner
      ResolvedImageEntry& ex = entries_[bit->second];
      const bool same_shape =
          ex.key.width == tk.width && ex.key.height == tk.height &&
          ex.key.host_width == want_host_w && ex.key.host_height == want_host_h &&
          ex.key.dimension == tk.dimension && ex.key.metal_format == fmt &&
          ex.key.is_depth == is_depth && ex.key.rb_swapped == dest.rb_swapped;
      if (same_shape && ex.key.array_size >= want_slices && ex.key.mip_levels >= want_mips &&
          (tk.mip_page == 0 || ex.key.mip_page == tk.mip_page)) {
        id = ex.id;
        ex.seq = ++seq_;
        if (dest.guest_address != 0) {
          addr_map_[dest.guest_address] = SubRef{id, dest.dst_level, dest.dst_slice};
        }
        return ex;
      }
      // Existing entry at the same base address needs different format/size or more mips/slices:
      // retire its old address mappings and recreate cleanly (preserving id or allocating new).
      RemoveAddressMappings(ex.id);
      if (same_shape) {
        // Keep the larger slice/mip counts when upgrading (e.g., level 0 resolved before mips 1..7).
        want_slices = std::max(want_slices, ex.key.array_size);
        want_mips = std::max(want_mips, ex.key.mip_levels);
        if (tk.mip_page == 0 && ex.key.mip_page != 0) tk.mip_page = ex.key.mip_page;
      }
      ex.valid = false;
    }

    // Also check if this resolve writes into a mip level whose mip_page matches an existing entry.
    if (dest.dst_level > 0 && mip_addr != 0) {
      auto ait = addr_map_.find(dest.guest_address);
      if (ait != addr_map_.end() && ait->second.id < entries_.size() &&
          entries_[ait->second.id].valid) {
        ResolvedImageEntry& ex = entries_[ait->second.id];
        if (ex.key.width == tk.width && ex.key.height == tk.height &&
            ex.key.host_width == want_host_w && ex.key.host_height == want_host_h &&
            ex.key.dimension == tk.dimension && ex.key.metal_format == fmt &&
            ex.key.rb_swapped == dest.rb_swapped &&
            ex.key.mip_levels >= want_mips && ex.key.array_size >= want_slices) {
          ex.seq = ++seq_;
          return ex;
        }
      }
    }

    tk.mip_max_level = want_mips > 0 ? uint32_t(want_mips - 1u) : 0u;
    if (tk.dimension == xenos::DataDimension::kCube) {
      tk.depth_or_array_size = 6u;
    } else if (want_slices > tk.depth_or_array_size) {
      tk.depth_or_array_size = want_slices;
    }

    GuestTextureLayout layout = GetGuestLayout(tk);
    uint32_t base_bytes = 0, mips_bytes = 0;
    GetGuestExtents(tk, layout, &base_bytes, &mips_bytes);
    if (base_bytes == 0) {
      const GuestFormatInfo* gi = GetGuestFormatInfo(tk.format);
      uint32_t bpp = gi ? std::max<uint32_t>(gi->bits_per_pixel / 8u, 1u) : 4u;
      base_bytes = std::max<uint32_t>(tk.width * tk.height * want_slices * bpp, 4096u);
    }

    ResolvedImageEntry entry{};
    // Reuse a dropped slot: the caller replaces its texture, so nothing piles up over a session.
    uint32_t slot = 0;
    while (slot < entries_.size() && entries_[slot].valid) ++slot;
    entry.id = static_cast<ResolvedImageId>(slot);
    entry.key.base_page = tk.base_page;
    entry.key.mip_page = tk.mip_page;
    entry.key.width = static_cast<uint16_t>(tk.width);
    entry.key.height = static_cast<uint16_t>(tk.height);
    entry.key.host_width = want_host_w;
    entry.key.host_height = want_host_h;
    entry.key.array_size = want_slices;
    entry.key.mip_levels = want_mips;
    entry.key.dimension = tk.dimension;
    entry.key.metal_format = fmt;
    entry.key.is_depth = is_depth;
    entry.key.scaled = want_scaled;
    entry.key.rb_swapped = dest.rb_swapped;
    entry.guest_key = tk;
    entry.base_addr = base_addr;
    entry.base_bytes = base_bytes;
    entry.mip_addr = tk.mip_page << 12;
    entry.mips_bytes = mips_bytes;
    entry.seq = ++seq_;
    entry.valid = true;

    if (slot == entries_.size()) {
      entries_.push_back(entry);
    } else {
      entries_[slot] = entry;
    }
    id = entry.id;
    recreated_out = true;

    if (base_addr != 0) {
      base_index_[base_addr] = id;
    }
    RegisterSubresourceAddresses(entries_[id], layout, dest);
    return entries_[id];
  }

  // A copy that does not replace the whole image follows the red and blue order the image already has.
  // Call before RegisterResolve(); the copy exchanges them itself when swap_rb != dest.rb_swapped.
  void AdoptOrder(ResolveDestDesc& dest, bool is_depth) const {
    const uint32_t base = dest.texture_key.base_page ? dest.texture_key.base_page << 12
                                                     : dest.guest_address & 0xFFFFF000u;
    auto it = base_index_.find(base);
    if (is_depth || it == base_index_.end() || it->second >= entries_.size()) return;
    const ResolvedImageEntry& e = entries_[it->second];
    if (e.valid && e.base_addr == base && !e.key.is_depth && e.key.metal_format == dest.metal_format) {
      dest.rb_swapped = e.key.rb_swapped;
    }
  }

  // Finds a resolved image matching a sampled TextureKey (by base, cube-face, or mip address).
  bool Find(const TextureKey& sample_key, ResolvedLookupResult& out) const {
    out = {};
    if (sample_key.base_page == 0 || sample_key.is_3d()) return false;
    const uint32_t phys = sample_key.base_page << 12;
    auto it = addr_map_.find(phys);
    if (it == addr_map_.end()) return false;
    const SubRef ref = it->second;
    if (ref.id >= entries_.size() || !entries_[ref.id].valid) return false;

    const ResolvedImageEntry& e = entries_[ref.id];
    uint32_t base_level = ref.level;
    uint32_t base_slice = ref.slice;

    // If multiple packed mip levels share one page-aligned address, match the exact mip size.
    uint32_t lw = std::max(1u, uint32_t(e.key.width) >> base_level);
    uint32_t lh = std::max(1u, uint32_t(e.key.height) >> base_level);
    if (lw != sample_key.width || lh != sample_key.height) {
      for (uint32_t l = base_level; l < e.key.mip_levels; ++l) {
        if (std::max(1u, uint32_t(e.key.width) >> l) == sample_key.width &&
            std::max(1u, uint32_t(e.key.height) >> l) == sample_key.height) {
          base_level = l;
          break;
        }
      }
    }

    uint32_t avail_mips =
        (base_level < e.key.mip_levels) ? (uint32_t(e.key.mip_levels) - base_level) : 1u;
    uint32_t level_count = std::min(sample_key.mip_levels(), avail_mips);

    uint32_t slice_count = 1u;
    if (sample_key.dimension == xenos::DataDimension::kCube &&
        e.key.dimension == xenos::DataDimension::kCube && base_slice == 0 &&
        e.key.array_size >= 6u) {
      slice_count = 6u;
    } else if (sample_key.array_size() > 1u &&
               base_slice + sample_key.array_size() <= e.key.array_size) {
      slice_count = sample_key.array_size();
    }

    out.id = e.id;
    out.base_level = base_level;
    out.level_count = level_count;
    out.base_slice = base_slice;
    out.slice_count = slice_count;
    out.seq = e.seq;
    out.rb_swapped = e.key.rb_swapped;
    out.entry = &e;
    return true;
  }

  // Convenience lookup by raw physical address (e.g. SwapCall front buffer).
  bool FindByAddress(uint32_t phys_addr, ResolvedLookupResult& out) const {
    out = {};
    if (phys_addr == 0) return false;
    auto it = addr_map_.find(phys_addr);
    if (it == addr_map_.end()) return false;
    const SubRef ref = it->second;
    if (ref.id >= entries_.size() || !entries_[ref.id].valid) return false;
    const ResolvedImageEntry& e = entries_[ref.id];
    out.id = e.id;
    out.base_level = ref.level;
    out.level_count =
        (ref.level < e.key.mip_levels) ? (uint32_t(e.key.mip_levels) - ref.level) : 1u;
    out.base_slice = ref.slice;
    out.slice_count = (ref.slice == 0) ? e.key.array_size : 1u;
    out.seq = e.seq;
    out.rb_swapped = e.key.rb_swapped;
    out.entry = &e;
    return true;
  }

  // Invalidates any resolved entry whose GUEST physical extent (base or mips) overlaps
  // [address, address + size). Returns the IDs invalidated so callers can release resources.
  std::vector<ResolvedImageId> Invalidate(uint32_t address, uint32_t size) {
    std::vector<ResolvedImageId> dropped;
    if (size == 0) return dropped;
    const uint64_t end = uint64_t(address) + size;
    for (ResolvedImageEntry& e : entries_) {
      if (!e.valid) continue;
      bool hit = false;
      if (e.base_addr != 0 && e.base_bytes > 0) {
        const uint64_t b0 = e.base_addr;
        const uint64_t b1 = b0 + e.base_bytes;
        if (b0 < end && uint64_t(address) < b1) hit = true;
      }
      if (!hit && e.mip_addr != 0 && e.mips_bytes > 0) {
        const uint64_t m0 = e.mip_addr;
        const uint64_t m1 = m0 + e.mips_bytes;
        if (m0 < end && uint64_t(address) < m1) hit = true;
      }
      if (hit) {
        e.valid = false;
        RemoveAddressMappings(e.id);
        auto bit = base_index_.find(e.base_addr);
        if (bit != base_index_.end() && bit->second == e.id) {
          base_index_.erase(bit);
        }
        dropped.push_back(e.id);
      }
    }
    return dropped;
  }

  // A change of render_scale drops nothing. An image keeps its old size until the next resolve to its
  // address replaces it: the game may read it long after (menus copy the screen to an address races leave
  // alone), and guest memory never had it. The game thread's registry and the encoder's change only
  // through RegisterResolve() and Invalidate(), in the same order.

  const ResolvedImageEntry* Get(ResolvedImageId id) const {
    return (id < entries_.size() && entries_[id].valid) ? &entries_[id] : nullptr;
  }

  size_t EntryCount() const { return entries_.size(); }
  size_t ActiveCount() const {
    size_t n = 0;
    for (const auto& e : entries_) {
      if (e.valid) ++n;
    }
    return n;
  }

 private:
  struct SubRef {
    ResolvedImageId id = kInvalidResolvedImage;
    uint32_t level = 0;
    uint32_t slice = 0;
  };

  void RegisterSubresourceAddresses(const ResolvedImageEntry& e, const GuestTextureLayout& layout,
                                    const ResolveDestDesc& dest) {
    // Register every level-0 slice (including all 6 cube faces).
    if (e.base_addr != 0) {
      for (uint32_t s = 0; s < e.key.array_size; ++s) {
        uint32_t addr = e.base_addr + layout.base.array_slice_stride_bytes * s;
        addr_map_[addr] = SubRef{e.id, 0u, s};
      }
    }
    // Register every mip level 1..mip_levels-1 and slice.
    if (e.mip_addr != 0 && e.key.mip_levels > 1u) {
      for (uint32_t l = 1u; l < e.key.mip_levels; ++l) {
        uint32_t stored = std::min(l, layout.packed_level);
        for (uint32_t s = 0; s < e.key.array_size; ++s) {
          uint32_t addr = e.mip_addr + layout.mip_offsets_bytes[stored] +
                          layout.mips[stored].array_slice_stride_bytes * s;
          // Prefer the lowest level when packed levels share a base address.
          auto it = addr_map_.find(addr);
          if (it == addr_map_.end() || it->second.id != e.id) {
            addr_map_[addr] = SubRef{e.id, l, s};
          }
        }
      }
    }
    if (dest.guest_address != 0) {
      addr_map_[dest.guest_address] = SubRef{e.id, dest.dst_level, dest.dst_slice};
    }
  }

  void RemoveAddressMappings(ResolvedImageId id) {
    for (auto it = addr_map_.begin(); it != addr_map_.end();) {
      if (it->second.id == id) {
        it = addr_map_.erase(it);
      } else {
        ++it;
      }
    }
  }

  std::vector<ResolvedImageEntry> entries_;
  std::unordered_map<uint32_t, SubRef> addr_map_;
  std::unordered_map<uint32_t, ResolvedImageId> base_index_;
  uint64_t seq_ = 0;
};

}  // namespace pgr4::metal
