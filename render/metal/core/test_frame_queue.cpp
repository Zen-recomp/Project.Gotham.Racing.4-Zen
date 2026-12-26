// Round 3 stress test for portable FrameQueue, TextureResidencyTracker, TextureUntilePool,
// pooled staging, buffer growth, queued Invalidates, ReadFrame(), and random Shutdown().
//
// Usage:
//   test_frame_queue              (default: 100,000 frames + 50 random shutdown cycles; must PASS)
//   test_frame_queue --break-req3 (intentionally reads guest RAM on encode thread; must FAIL)
//   test_frame_queue --break-req4 (intentionally applies Invalidate immediately to encoder; must FAIL)
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "../../frame_api.h"
#include "frame_queue.h"
#include "pipeline_state.h"
#include "primitive_conv.h"
#include "resolved_registry.h"
#include "rt_tracker.h"
#include "texture_layout.h"
#include "texture_staging.h"
#include "upload_ring.h"
#include "xenos_defs.h"

namespace {

using namespace pgr4::gfx;
using namespace pgr4::metal;
namespace x = pgr4::metal::xenos;

struct Rng {
  uint64_t s = 0xD1B54A32D192ED03ull;
  uint32_t Next() {
    s = s * 6364136223846793005ull + 1442695040888963407ull;
    return static_cast<uint32_t>(s >> 32);
  }
  uint32_t Range(uint32_t n) { return Next() % n; }
};

// 16 guest textures of 16x16 RGBA8 (tiled, 8in32 big-endian), each living in its own 16 KB slot.
inline constexpr uint32_t kNumTexSlots = 16;
inline constexpr uint32_t kTexBasePhys = 0x00100000u;  // 1 MB offset in 8 MB guest RAM
inline constexpr uint32_t kTexSlotStride = 0x4000u;    // 16 KB per texture slot
inline constexpr uint32_t kVbBasePhys = 0x00010000u;
inline constexpr uint32_t kIbBasePhys = 0x00040000u;

void MakeTexFetch(uint32_t slot, uint32_t out_fetch[6]) {
  x::TextureFetch tf{};
  tf.type = static_cast<uint32_t>(x::FetchConstantType::kTexture);
  tf.dimension = static_cast<uint32_t>(x::DataDimension::k2DOrStacked);
  tf.format = static_cast<uint32_t>(x::TextureFormat::k_8_8_8_8);
  tf.tiled = 1;
  tf.endianness = static_cast<uint32_t>(x::Endian::k8in32);
  tf.base_address = (kTexBasePhys + slot * kTexSlotStride) >> 12;
  tf.pitch = 1;  // 32 texels
  tf.size_2d.width = 15;
  tf.size_2d.height = 15;
  tf.swizzle = (0u << 0) | (1u << 3) | (2u << 6) | (3u << 9);
  std::memcpy(out_fetch, &tf, sizeof(tf));
}

// Writes a known 32-bit `tag` into every texel of tiled guest texture slot `slot` (big-endian).
void WriteGuestTexTag(uint8_t* guest_ram, uint32_t slot, uint32_t tag) {
  uint32_t f[6]{};
  MakeTexFetch(slot, f);
  TextureKey key{};
  TextureKeyFromFetch(f, &key);
  GuestTextureLayout layout = GetGuestLayout(key);
  std::vector<HostSubresource> subs;
  uint64_t bytes = GetHostFootprints(key, 256u, 256u, &subs);
  std::vector<uint8_t> host_pixels(bytes, 0);
  for (uint32_t y = 0; y < 16u; ++y) {
    uint8_t* row = host_pixels.data() + subs[0].offset + size_t(y) * subs[0].row_pitch;
    for (uint32_t x = 0; x < 16u; ++x) {
      const uint32_t px = tag ^ ((y << 4) | x);
      std::memcpy(row + size_t(x) * 4u, &px, 4u);
    }
  }
  uint32_t base_bytes = 0, mips_bytes = 0;
  GetGuestExtents(key, layout, &base_bytes, &mips_bytes);
  TileTexture(key, layout, subs, host_pixels.data(),
              guest_ram + kTexBasePhys + slot * kTexSlotStride, base_bytes, nullptr, 0);
}

struct StressDraw {
  uint32_t fetch[6]{};
  uint32_t tex_slot = 0;
  uint32_t expected_tex_tag = 0;
  bool expect_resolved = false;

  uint64_t vb_off = 0;
  uint32_t expected_vb_word = 0;
  uint64_t ib_off = 0;
  uint32_t expected_ib_word = 0;
  uint64_t cb_off = 0;
  uint32_t expected_cb_word = 0;
};

struct StressResolve {
  uint32_t tex_slot = 0;
  ResolveDestDesc dest{};
  uint32_t resolve_tag = 0;
};

struct StressOp {
  bool is_resolve = false;
  uint32_t index = 0;
};

struct StressPacket {
  uint64_t frame_id = 0;
  std::vector<StressDraw> draws;
  std::vector<StressResolve> resolves;
  std::vector<StressOp> ops;
  std::vector<InvalidateRange> invalidations;
  std::vector<PreparedTextureKey> evicted_textures;
  std::vector<TextureUploadSpec> texture_uploads;
  std::vector<std::shared_ptr<std::vector<uint8_t>>> staging_slabs;
  std::shared_ptr<std::vector<uint8_t>> vb, ib, cb;
  uint32_t expected_present_tag = 0;
  uint32_t encoder_delay_iters = 0;

  void Reset() {
    frame_id = 0;
    draws.clear();
    resolves.clear();
    ops.clear();
    invalidations.clear();
    evicted_textures.clear();
    texture_uploads.clear();
    staging_slabs.clear();
    vb.reset();
    ib.reset();
    cb.reset();
    expected_present_tag = 0;
    encoder_delay_iters = 0;
  }
};

struct StressStagingPool {
  struct Slab {
    std::shared_ptr<std::vector<uint8_t>> buf;
    uint64_t cursor = 0;
    uint64_t last_used_frame = 0;
  };
  std::vector<Slab> slabs;

  void Retire(uint64_t completed_frame) {
    for (Slab& s : slabs) {
      if (s.last_used_frame <= completed_frame) s.cursor = 0;
    }
  }

  void Allocate(uint64_t frame_id, uint64_t completed_frame,
                std::vector<TextureUploadSpec>& uploads,
                std::vector<std::shared_ptr<std::vector<uint8_t>>>& out_slabs,
                std::vector<uint8_t*>& out_ptrs) {
    out_slabs.clear();
    out_ptrs.clear();
    if (uploads.empty()) return;
    Retire(completed_frame);
    uint64_t total = 0;
    for (const auto& u : uploads) total += (u.staging_bytes + 255u) & ~uint64_t(255u);
    if (total == 0) return;

    Slab* chosen = nullptr;
    for (Slab& s : slabs) {
      uint64_t al = (s.cursor + 255u) & ~uint64_t(255u);
      if (al + total <= s.buf->size()) {
        chosen = &s;
        break;
      }
    }
    if (!chosen) {
      uint64_t cap = std::max<uint64_t>(256ull << 10, (total + 4095u) & ~uint64_t(4095u));
      slabs.push_back({std::make_shared<std::vector<uint8_t>>(cap), 0, frame_id});
      chosen = &slabs.back();
    }
    out_slabs.push_back(chosen->buf);
    out_ptrs.push_back(chosen->buf->data());
    uint64_t off = (chosen->cursor + 255u) & ~uint64_t(255u);
    for (auto& u : uploads) {
      u.slab_index = 0;
      u.staging_offset = off;
      off += (u.staging_bytes + 255u) & ~uint64_t(255u);
    }
    chosen->cursor = off;
    chosen->last_used_frame = frame_id;
  }
};

struct StressHarness {
  bool break_req3 = false;
  bool break_req4 = false;

  std::vector<uint8_t> guest_ram;
  std::shared_ptr<std::vector<uint8_t>> vb, ib, cb;
  uint8_t *vb_ptr = nullptr, *ib_ptr = nullptr, *cb_ptr = nullptr;

  // Game-thread state
  VertexRangeCache vcache;
  IndexBufferCache icache;
  ConstantRingUploader consts;
  TextureResidencyTracker tex_residency;
  StressStagingPool staging_pool;
  TextureUntilePool untile_pool;
  uint64_t current_frame = 1;
  uint32_t vb_grows = 0, ib_grows = 0, cb_grows = 0;

  // Cross-thread state
  FrameQueue<StressPacket> queue;
  std::atomic<uint64_t> completed_frame{0};
  std::atomic<uint64_t> active_encodes{0};
  std::atomic<uint32_t> failures{0};
  std::mutex fail_mu;
  std::string first_error;

  // Only used when break_req4 == true to avoid UB crash so the logical mismatch assertion fires.
  std::mutex break_req4_mu;

  // Encode-thread state
  ResolvedImageRegistry enc_resolved;
  std::vector<uint32_t> enc_resolved_tags;
  struct EncTex {
    std::vector<uint8_t> bytes;
    HostSubresource sub0{};
  };
  std::unordered_map<PreparedTextureKey, EncTex, PreparedTextureKeyHasher> enc_textures;
  uint64_t last_presented_frame = 0;
  uint32_t last_presented_tag = 0;

  void RecordFailure(const std::string& msg) {
    if (failures.fetch_add(1u, std::memory_order_relaxed) == 0) {
      std::lock_guard<std::mutex> lk(fail_mu);
      first_error = msg;
    }
  }

  static uint8_t* GrowShared(std::shared_ptr<std::vector<uint8_t>>& v, uint8_t*& ptr, uint64_t cap,
                             uint32_t& grow_counter) {
    auto next = std::make_shared<std::vector<uint8_t>>(cap);
    if (v && !v->empty()) {
      std::memcpy(next->data(), v->data(), std::min<size_t>(v->size(), size_t(cap)));
    }
    v = std::move(next);
    ptr = v->data();
    ++grow_counter;
    return ptr;
  }

  void Init(bool b3, bool b4, uint32_t untile_threads = 2) {
    break_req3 = b3;
    break_req4 = b4;
    guest_ram.assign(8u << 20, 0);
    // Start intentionally small to exercise frequent VB, IB, and CB buffer growth while earlier
    // frames are still being encoded with strong references to the pre-growth buffers!
    vb = std::make_shared<std::vector<uint8_t>>(2048u);
    ib = std::make_shared<std::vector<uint8_t>>(1024u);
    cb = std::make_shared<std::vector<uint8_t>>(6144u);  // 4 KB zero block + 2 KB ring
    vb_ptr = vb->data();
    ib_ptr = ib->data();
    cb_ptr = cb->data();
    vcache.Init(vb->size());
    icache.Init(ib->size());
    consts.Init(cb->size());
    tex_residency.Reset();
    untile_pool.Init(untile_threads);
    current_frame = 1;
    completed_frame.store(0);
    vcache.BeginFrame(1, 0);
    icache.BeginFrame(1, 0);
    consts.BeginFrame(0);
    queue.Init(true, [this](StressPacket& pkt) { EncodeFrame(pkt); });
  }

  void Shutdown() {
    queue.Shutdown();
    untile_pool.Shutdown();
  }

  void Invalidate(uint32_t addr, uint32_t size) {
    vcache.Invalidate(addr, size);
    icache.Invalidate(addr, size);
    if (break_req4) {
      // Intentionally violate Requirement 4: invalidate encoder's resolved/texture cache
      // IMMEDIATELY on the game thread while an earlier frame may still be encoding!
      std::lock_guard<std::mutex> lk(break_req4_mu);
      auto dropped = enc_resolved.Invalidate(addr, size);
      for (ResolvedImageId id : dropped) {
        if (id < enc_resolved_tags.size()) enc_resolved_tags[id] = 0;
      }
      // Also push to residency tracker so game thread knows it's invalidated.
      tex_residency.Invalidate(addr, size);
      return;
    }
    queue.RecordingPacket().invalidations.push_back({addr, size});
  }

  bool ReadFrame(uint64_t& out_frame, uint32_t& out_tag) {
    bool ok = false;
    queue.RunOnEncodeThread([&] {
      out_frame = last_presented_frame;
      out_tag = last_presented_tag;
      ok = (last_presented_frame > 0);
    });
    return ok;
  }

  void EncodeFrame(StressPacket& pkt) {
    // Verify Requirement 1: never more than 1 frame encoding concurrently.
    if (active_encodes.fetch_add(1u, std::memory_order_acq_rel) != 0) {
      RecordFailure("More than one encode ran concurrently!");
    }

    // Slow fake encoder delay so game thread runs ahead, writes guest RAM, and triggers Invalidates.
    volatile uint32_t spin = 0;
    for (uint32_t i = 0; i < pkt.encoder_delay_iters; ++i) spin += i;
    (void)spin;

    // 1. Apply queued invalidations (Requirement 4) before encoding this frame.
    if (!break_req4) {
      for (const InvalidateRange& inv : pkt.invalidations) {
        auto dropped = enc_resolved.Invalidate(inv.address, inv.size);
        for (ResolvedImageId id : dropped) {
          if (id < enc_resolved_tags.size()) enc_resolved_tags[id] = 0;
        }
      }
    }
    for (const PreparedTextureKey& pk : pkt.evicted_textures) {
      enc_textures.erase(pk);
    }

    // 2. Consume prepared staging uploads (Requirement 3: never read guest_ram!).
    if (!break_req3) {
      for (const TextureUploadSpec& up : pkt.texture_uploads) {
        const auto& slab = *pkt.staging_slabs[up.slab_index];
        EncTex& dst = enc_textures[{up.key, up.signed_bc}];
        dst.bytes.assign(slab.data() + up.staging_offset,
                         slab.data() + up.staging_offset + up.staging_bytes);
        dst.sub0 = up.subresources[0];
      }
    }

    // 3. Execute ops in guest order and verify EVERY byte matches what was current at Swap().
    for (const StressOp& op : pkt.ops) {
      if (op.is_resolve) {
        const StressResolve& r = pkt.resolves[op.index];
        auto do_resolve = [&] {
          bool rec = false;
          const auto& entry = enc_resolved.RegisterResolve(r.dest, false, rec);
          if (entry.id >= enc_resolved_tags.size()) enc_resolved_tags.resize(entry.id + 1, 0);
          enc_resolved_tags[entry.id] = r.resolve_tag;
        };
        if (break_req4) {
          std::lock_guard<std::mutex> lk(break_req4_mu);
          do_resolve();
        } else {
          do_resolve();
        }
        continue;
      }

      const StressDraw& d = pkt.draws[op.index];
      // Verify VB, IB, CB bytes from packet's strong buffer refs.
      uint32_t got_vb = 0, got_ib = 0, got_cb = 0;
      std::memcpy(&got_vb, pkt.vb->data() + d.vb_off, 4u);
      std::memcpy(&got_ib, pkt.ib->data() + d.ib_off, 4u);
      std::memcpy(&got_cb, pkt.cb->data() + d.cb_off, 4u);
      if (got_vb != d.expected_vb_word) {
        RecordFailure("Frame " + std::to_string(pkt.frame_id) + ": VB mismatch got=0x" +
                      std::to_string(got_vb) + " want=0x" + std::to_string(d.expected_vb_word));
      }
      if (got_ib != d.expected_ib_word) {
        RecordFailure("Frame " + std::to_string(pkt.frame_id) + ": IB mismatch");
      }
      if (got_cb != d.expected_cb_word) {
        RecordFailure("Frame " + std::to_string(pkt.frame_id) + ": CB mismatch");
      }

      // Verify texture bytes (resolved image priority first, then guest texture cache).
      TextureKey key{};
      TextureKeyFromFetch(d.fetch, &key);
      bool hit_resolved = false;
      uint32_t got_tag = 0;

      auto check_res = [&] {
        ResolvedLookupResult lr{};
        if (enc_resolved.Find(key, lr) && lr.id < enc_resolved_tags.size()) {
          hit_resolved = true;
          got_tag = enc_resolved_tags[lr.id];
        }
      };
      if (break_req4) {
        std::lock_guard<std::mutex> lk(break_req4_mu);
        check_res();
      } else {
        check_res();
      }

      if (hit_resolved != d.expect_resolved) {
        RecordFailure("Frame " + std::to_string(pkt.frame_id) + " slot " +
                      std::to_string(d.tex_slot) + ": resolved presence mismatch (got=" +
                      std::to_string(int(hit_resolved)) + " want=" +
                      std::to_string(int(d.expect_resolved)) + ")");
      } else if (hit_resolved) {
        if (got_tag != d.expected_tex_tag) {
          RecordFailure("Frame " + std::to_string(pkt.frame_id) + " slot " +
                        std::to_string(d.tex_slot) + ": resolved tag mismatch (got=" +
                        std::to_string(got_tag) + " want=" + std::to_string(d.expected_tex_tag) +
                        ")");
        }
      } else {
        if (break_req3) {
          // Intentionally violate Requirement 3: untile directly from guest_ram on encode thread!
          GuestTextureLayout lay = GetGuestLayout(key);
          std::vector<HostSubresource> subs;
          uint64_t bytes = GetHostFootprints(key, 256u, 256u, &subs);
          std::vector<uint8_t> tmp(bytes, 0), scratch;
          uint32_t bb = 0, mb = 0;
          GetGuestExtents(key, lay, &bb, &mb);
          GuestTextureMemory gm{guest_ram.data() + (key.base_page << 12), bb, nullptr, 0};
          UntileTexture(key, lay, gm, subs, tmp.data(), &scratch, nullptr);
          std::memcpy(&got_tag, tmp.data() + subs[0].offset, 4u);
        } else {
          auto it = enc_textures.find({key, false});
          if (it == enc_textures.end()) {
            RecordFailure("Frame " + std::to_string(pkt.frame_id) + " slot " +
                          std::to_string(d.tex_slot) + ": missing prepared texture");
          } else {
            std::memcpy(&got_tag, it->second.bytes.data() + it->second.sub0.offset, 4u);
          }
        }
        if (got_tag != d.expected_tex_tag) {
          char buf[160];
          std::snprintf(buf, sizeof(buf),
                        "Frame %llu slot %u: guest texture bytes mismatch (got=0x%08X want=0x%08X)",
                        static_cast<unsigned long long>(pkt.frame_id), d.tex_slot, got_tag,
                        d.expected_tex_tag);
          RecordFailure(buf);
        }
      }
    }

    last_presented_frame = pkt.frame_id;
    last_presented_tag = pkt.expected_present_tag;
    pkt.vb.reset();
    pkt.ib.reset();
    pkt.cb.reset();
    pkt.staging_slabs.clear();
    completed_frame.store(pkt.frame_id, std::memory_order_release);
    active_encodes.fetch_sub(1u, std::memory_order_acq_rel);
  }
};

bool RunStress(uint32_t num_frames, bool break_req3, bool break_req4, uint64_t seed,
               uint32_t untile_threads, std::string& err_out, uint32_t& read_checks,
               uint32_t& total_grows) {
  StressHarness h;
  h.Init(break_req3, break_req4, untile_threads);
  Rng rng{seed};

  // Oracle model of guest texture tags & resolved state at Swap() on the game thread.
  uint32_t guest_tags[kNumTexSlots]{};
  bool slot_is_resolved[kNumTexSlots]{};
  uint32_t resolved_tags[kNumTexSlots]{};
  for (uint32_t s = 0; s < kNumTexSlots; ++s) {
    guest_tags[s] = 0x10000000u + s;
    WriteGuestTexTag(h.guest_ram.data(), s, guest_tags[s]);
  }

  uint32_t fc_buf[256 * 4]{};
  std::vector<uint8_t> fc_map = {0, 1, 2, 3};
  uint64_t const_ver = 1;
  uint32_t post_swap_clobber_slots[4]{};
  uint32_t post_swap_clobber_count = 0;

  for (uint32_t f = 1; f <= num_frames; ++f) {
    if (h.failures.load(std::memory_order_relaxed) != 0) break;

    // Right after previous Swap() returned (while frame f-1 is STILL encoding on the slow encoder!),
    // immediately overwrite guest RAM for textures used by frame f-1 AND issue random Invalidates!
    if (f > 1) {
      for (uint32_t k = 0; k < post_swap_clobber_count; ++k) {
        const uint32_t s = post_swap_clobber_slots[k];
        const uint32_t new_tag = 0xA0000000u ^ (f * 37u + s);
        WriteGuestTexTag(h.guest_ram.data(), s, new_tag);
        guest_tags[s] = new_tag;
        // Invalidate the modified texture so frame f sees the new bytes (while frame f-1 must
        // STILL see the old bytes!).
        h.Invalidate(kTexBasePhys + s * kTexSlotStride, kTexSlotStride);
        slot_is_resolved[s] = false;
      }
    }

    // Random ReadFrame() check while previous frame is mid-encode!
    if (f > 1 && (f % 479u == 0 || (num_frames <= 200 && f % 17u == 0))) {
      uint64_t rf = 0;
      uint32_t rtag = 0;
      if (!h.ReadFrame(rf, rtag) || rf != f - 1 || rtag != (0x77000000u ^ (f - 1))) {
        err_out = "ReadFrame mismatch at frame " + std::to_string(f) + ": got frame=" +
                  std::to_string(rf) + " tag=" + std::to_string(rtag);
        h.Shutdown();
        return false;
      }
      ++read_checks;
    }

    // Random extra invalidations on VB / IB / textures / resolved slots.
    if (rng.Range(3) == 0) {
      const uint32_t s = rng.Range(kNumTexSlots);
      const uint32_t new_tag = 0x50000000u ^ (f * 131u + s);
      WriteGuestTexTag(h.guest_ram.data(), s, new_tag);
      guest_tags[s] = new_tag;
      h.Invalidate(kTexBasePhys + s * kTexSlotStride, kTexSlotStride);
      slot_is_resolved[s] = false;
    }

    StressPacket& pkt = h.queue.RecordingPacket();
    pkt.frame_id = f;
    pkt.expected_present_tag = 0x77000000u ^ f;
    // Random slow-encoder pauses so game thread races ahead and triggers backpressure.
    pkt.encoder_delay_iters = (rng.Range(8) == 0) ? (500u + rng.Range(2500u)) : rng.Range(120u);

    const uint32_t num_draws =
        (f == 50 || f == 500 || f == 5000 || f == 50000) ? 48u : (2u + rng.Range(4u));
    post_swap_clobber_count = 0;

    for (uint32_t di = 0; di < num_draws; ++di) {
      // Occasionally emit a Resolve mid-frame replacing a texture slot (same-frame resolve test!).
      if (di == 1 && rng.Range(3) == 0) {
        const uint32_t rslot = rng.Range(kNumTexSlots);
        uint32_t rf[6]{};
        MakeTexFetch(rslot, rf);
        TextureKey rk{};
        TextureKeyFromFetch(rf, &rk);
        StressResolve sr{};
        sr.tex_slot = rslot;
        sr.dest.texture_key = rk;
        sr.dest.guest_address = rk.base_page << 12;
        sr.dest.guest_format = rk.format;
        sr.dest.metal_format = MetalPixelFormat::kRGBA8Unorm;
        sr.dest.width = 16;
        sr.dest.height = 16;
        sr.resolve_tag = 0xC0000000u ^ (f * 19u + rslot);
        uint32_t ridx = static_cast<uint32_t>(pkt.resolves.size());
        pkt.resolves.push_back(sr);
        pkt.ops.push_back({true, ridx});
        slot_is_resolved[rslot] = true;
        resolved_tags[rslot] = sr.resolve_tag;
      }

      const uint32_t tslot = rng.Range(kNumTexSlots);
      StressDraw sd{};
      MakeTexFetch(tslot, sd.fetch);
      sd.tex_slot = tslot;
      sd.expect_resolved = slot_is_resolved[tslot];
      sd.expected_tex_tag = slot_is_resolved[tslot] ? resolved_tags[tslot] : guest_tags[tslot];

      // Write ephemeral VB, IB, CB data, capture into rings, then IMMEDIATELY clobber guest RAM!
      const uint32_t vb_bytes = (num_draws == 48u && di == 0) ? 16384u : 256u;
      const uint32_t vb_addr = kVbBasePhys + ((f * 7u + di) & 63u) * 256u;
      const uint32_t vb_word = 0x22000000u ^ (f * 17u + di);
      std::memcpy(h.guest_ram.data() + vb_addr, &vb_word, 4u);
      h.vcache.Invalidate(vb_addr, vb_bytes);
      bool vhit = false;
      auto grow_v = [&](uint64_t cap) { return StressHarness::GrowShared(h.vb, h.vb_ptr, cap, h.vb_grows); };
      h.vcache.Acquire(h.guest_ram.data(), h.guest_ram.size(), h.vb_ptr, vb_addr, vb_bytes, sd.vb_off,
                       vhit, grow_v);
      sd.expected_vb_word = vb_word;
      const uint32_t clobber = 0xDEADBEEFu;
      std::memcpy(h.guest_ram.data() + vb_addr, &clobber, 4u);  // clobber immediately after Draw!

      const uint32_t ib_count = (num_draws == 48u && di == 0) ? 1500u : 3u;
      const uint32_t ib_addr = kIbBasePhys + ((f * 5u + di) & 31u) * 64u;
      const uint16_t raw_idx[3] = {
          x::GPUSwap16(uint16_t((f + di) & 0x7FFFu), x::Endian::k8in16),
          x::GPUSwap16(uint16_t((f + di + 1) & 0x7FFFu), x::Endian::k8in16),
          x::GPUSwap16(uint16_t((f + di + 2) & 0x7FFFu), x::Endian::k8in16),
      };
      std::memcpy(h.guest_ram.data() + ib_addr, raw_idx, sizeof(raw_idx));
      h.icache.Invalidate(ib_addr, ib_count * 2u);
      PrimitivePlan pp = PlanPrimitiveDraw(x::PrimitiveType::kTriangleList, ib_count,
                                           IndexFormat::k16, false, 0xFFFF);
      IndexBufferCache::CachedEntry ibe{};
      bool ihit = false;
      auto grow_i = [&](uint64_t cap) { return StressHarness::GrowShared(h.ib, h.ib_ptr, cap, h.ib_grows); };
      h.icache.Acquire(pp, x::PrimitiveType::kTriangleList, ib_count, IndexFormat::k16, ib_addr,
                       h.guest_ram.data(), h.guest_ram.size(), x::Endian::k8in16, false, 0xFFFF,
                       false, h.ib_ptr, ibe, ihit, grow_i);
      sd.ib_off = ibe.ring_offset;
      sd.expected_ib_word = uint32_t((f + di) & 0x7FFFu) | (uint32_t((f + di + 1) & 0x7FFFu) << 16);
      std::memset(h.guest_ram.data() + ib_addr, 0xEE, ib_count * 2u);

      const uint32_t cb_word = 0x33000000u ^ (f * 29u + di);
      fc_buf[0] = cb_word;
      ConstantBlock cblk{fc_buf, ++const_ver};
      auto grow_c = [&](uint64_t cap) { return StressHarness::GrowShared(h.cb, h.cb_ptr, cap, h.cb_grows); };
      h.consts.Upload(false, 0x9999ull, cblk, 4u, fc_map, h.cb_ptr, sd.cb_off, grow_c);
      sd.expected_cb_word = cb_word;
      fc_buf[0] = 0xBAD0BAD0u;

      uint32_t didx = static_cast<uint32_t>(pkt.draws.size());
      pkt.draws.push_back(sd);
      pkt.ops.push_back({false, didx});

      if (post_swap_clobber_count < 4 && rng.Range(2) == 0) {
        post_swap_clobber_slots[post_swap_clobber_count++] = tslot;
      }
    }

    // --- Swap(f) on game thread ---
    const uint64_t done_before = h.completed_frame.load(std::memory_order_acquire);
    if (!break_req4) {
      for (const InvalidateRange& inv : pkt.invalidations) {
        h.tex_residency.Invalidate(inv.address, inv.size);
      }
    }
    pkt.evicted_textures.clear();
    h.tex_residency.CollectEvictions(done_before, pkt.evicted_textures);
    pkt.texture_uploads.clear();
    h.tex_residency.BeginFrameScan();
    for (const StressOp& op : pkt.ops) {
      if (op.is_resolve) {
        h.tex_residency.RegisterShadowResolve(pkt.resolves[op.index].dest, false);
      } else {
        h.tex_residency.CheckFetch(pkt.draws[op.index].fetch, TextureKind::k2D, f,
                                   pkt.texture_uploads);
      }
    }
    if (!break_req3 && !pkt.texture_uploads.empty()) {
      std::vector<uint8_t*> slab_ptrs;
      h.staging_pool.Allocate(f, done_before, pkt.texture_uploads, pkt.staging_slabs, slab_ptrs);
      GuestMemory gm{h.guest_ram.data(), h.guest_ram.size()};
      h.untile_pool.Execute(gm, pkt.texture_uploads, slab_ptrs);
    }

    h.vcache.EndFrame(f);
    h.icache.EndFrame(f);
    h.consts.EndFrame(f);
    pkt.vb = h.vb;
    pkt.ib = h.ib;
    pkt.cb = h.cb;

    h.queue.Submit();

    ++h.current_frame;
    const uint64_t done = h.completed_frame.load(std::memory_order_acquire);
    h.vcache.BeginFrame(h.current_frame, done);
    h.icache.BeginFrame(h.current_frame, done);
    h.consts.BeginFrame(done);
    h.staging_pool.Retire(done);
    h.queue.RecordingPacket().Reset();
  }

  h.Shutdown();
  total_grows += h.vb_grows + h.ib_grows + h.cb_grows;
  if (h.failures.load() != 0) {
    err_out = h.first_error;
    return false;
  }
  return true;
}

// A fetch served by a resolved mip level must be loaded from guest memory when a later resolve of
// the same frame replaces that image, and data that never reached the encoder must be loaded again.
bool TestResidencyRecheck() {
  TextureResidencyTracker tracker;
  tracker.Reset();
  uint32_t fetch[6]{}, base_fetch[6]{};
  MakeTexFetch(1, fetch);
  MakeTexFetch(0, base_fetch);
  TextureKey base{};
  TextureKeyFromFetch(base_fetch, &base);

  ResolveDestDesc mip{};
  mip.texture_key = base;
  mip.texture_key.width = mip.texture_key.height = 32;
  mip.texture_key.mip_max_level = 1;
  mip.texture_key.mip_page = (kTexBasePhys + kTexSlotStride) >> 12;
  mip.guest_address = kTexBasePhys + kTexSlotStride;
  mip.guest_format = base.format;
  mip.metal_format = MetalPixelFormat::kRGBA8Unorm;
  mip.width = mip.height = 16;
  mip.dst_level = 1;
  ResolveDestDesc other = mip;
  other.texture_key = base;
  other.guest_address = kTexBasePhys;
  other.dst_level = 0;

  std::vector<TextureUploadSpec> jobs;
  tracker.BeginFrameScan();
  tracker.RegisterShadowResolve(mip, false);
  tracker.CheckFetch(fetch, TextureKind::k2D, 1, jobs);
  if (!jobs.empty()) return false;
  tracker.RegisterShadowResolve(other, false);
  tracker.CheckFetch(fetch, TextureKind::k2D, 1, jobs);
  if (jobs.size() != 1u) return false;

  std::vector<TextureUploadSpec> again;
  tracker.BeginFrameScan();
  tracker.CheckFetch(fetch, TextureKind::k2D, 2, again);
  if (!again.empty()) return false;
  tracker.MarkDirty(jobs);
  tracker.BeginFrameScan();
  tracker.CheckFetch(fetch, TextureKind::k2D, 3, again);
  return again.size() == 1u;
}

// The encoder's part of a render_scale change, if the registry has one. It must not have one: the game
// thread would not know what is gone, and guest memory never had these images.
template <typename Registry>
void EncoderScaleChange(Registry& registry) {
  if constexpr (requires { registry.InvalidateScaled(); }) registry.InvalidateScaled();
}

// The menu copies the screen to 0x114a0000, races do not. If the scale changes and something
// reads the copy later, both threads must still find it.
bool TestImagesOutliveScaleChange() {
  TextureResidencyTracker game;
  ResolvedImageRegistry encoder;
  uint32_t fetch[6]{};
  MakeTexFetch(0, fetch);
  x::TextureFetch tf{};
  std::memcpy(&tf, fetch, sizeof(tf));
  tf.base_address = 0x114A0;
  tf.pitch = 1280 / 32;
  tf.size_2d.width = 1279, tf.size_2d.height = 719;
  std::memcpy(fetch, &tf, sizeof(tf));

  ResolveDestDesc copy{};
  if (!TextureKeyFromFetch(fetch, &copy.texture_key)) return false;
  copy.guest_address = 0x114A0000;
  copy.guest_format = copy.texture_key.format;
  copy.metal_format = MetalPixelFormat::kRGBA8Unorm;
  copy.width = copy.host_width = 1280, copy.height = copy.host_height = 720;
  copy.scaled = true;  // screen size, also at scale 1

  uint64_t frame = 0;
  std::vector<TextureUploadSpec> jobs;
  const auto resolve = [&] {
    bool recreated = false;
    game.RegisterShadowResolve(copy, false);
    encoder.RegisterResolve(copy, false, recreated);
    return recreated;
  };
  // Host width of the image the encoder binds, 0 = loaded from guest memory, -1 = in neither place.
  const auto sample = [&]() -> int {
    jobs.clear();
    game.BeginFrameScan();
    game.CheckFetch(fetch, TextureKind::k2D, ++frame, jobs);
    ResolvedLookupResult found{};
    if (encoder.Find(copy.texture_key, found)) return jobs.empty() ? found.entry->key.host_width : -1;
    return jobs.empty() ? -1 : 0;
  };

  resolve();
  if (sample() != 1280) return false;
  EncoderScaleChange(encoder);
  for (int i = 0; i < 3; ++i) {
    if (sample() != 1280) return false;
  }
  // The next copy has the new size and replaces the old one.
  copy.host_width = 1920, copy.host_height = 1080;
  if (!resolve() || sample() != 1920 || encoder.ActiveCount() != 1u) return false;
  EncoderScaleChange(encoder);
  if (sample() != 1920) return false;
  // Written by the game: gone on both sides.
  game.Invalidate(0x114A0000 + 65536, 4096);
  encoder.Invalidate(0x114A0000 + 65536, 4096);
  return sample() == 0;
}

// The tracker against a plain model that looks at every texture: random writes, fetches and evictions
// over textures of all sizes that share pages. Then the time of a frame's writes with many textures.
bool TestResidencyWrites() {
  struct Model {
    uint32_t fetch[6]{};
    uint64_t begin = 0, end = 0, last = 0;
    bool resident = false, dirty = false;
  };
  constexpr uint32_t kPages = 8192;
  Rng rng{0x5EED5EED1234ull};
  TextureResidencyTracker tracker;
  tracker.SetBudgetBytes(48ull << 20);
  std::unordered_map<uint32_t, Model> model;  // by first page
  while (model.size() < 900) {
    Model m;
    MakeTexFetch(0, m.fetch);
    x::TextureFetch tf{};
    std::memcpy(&tf, m.fetch, sizeof(tf));
    const uint32_t page = 1 + rng.Range(kPages), size = 16u << rng.Range(6);
    tf.base_address = page;
    tf.pitch = std::max(size / 32u, 1u);
    tf.size_2d.width = tf.size_2d.height = size - 1;
    std::memcpy(m.fetch, &tf, sizeof(tf));
    TextureKey key{};
    if (!TextureKeyFromFetch(m.fetch, &key)) return false;
    uint32_t base = 0, mips = 0;
    GetGuestExtents(key, GetGuestLayout(key), &base, &mips);
    m.begin = uint64_t(page) << 12, m.end = m.begin + base;
    model.emplace(page, m);
  }
  uint32_t loads = 0, evictions = 0;
  std::vector<PreparedTextureKey> evicted;
  std::vector<TextureUploadSpec> jobs;
  for (uint64_t frame = 1; frame <= 6000; ++frame) {
    for (uint32_t i = rng.Range(40); i; --i) {
      const uint32_t at = rng.Range((kPages + 400u) << 12), bytes = 1u + rng.Range(rng.Range(8) ? 4096u : 300000u);
      tracker.Invalidate(at, bytes);
      for (auto& [page, m] : model) m.dirty |= m.begin < uint64_t(at) + bytes && at < m.end;
    }
    evicted.clear();
    const uint64_t done = frame > 3 ? frame - 3 : 0;
    tracker.CollectEvictions(done, evicted);
    for (const PreparedTextureKey& k : evicted) {
      Model& m = model.at(k.key.base_page);
      if (!m.resident || m.last + 120 >= done) return false;
      m.resident = false;
      ++evictions;
    }
    if (tracker.ResidentBytes() > (48ull << 20)) {
      for (const auto& [page, m] : model) if (m.resident && m.last + 120 < done) return false;
    }
    tracker.BeginFrameScan();
    const uint32_t part = uint32_t(frame / 500) % 4;  // other textures from time to time
    for (auto& [page, m] : model) {
      if (page % 4 != part || rng.Range(4)) continue;
      jobs.clear();
      tracker.CheckFetch(m.fetch, TextureKind::k2D, frame, jobs);
      if (jobs.size() != ((!m.resident || m.dirty) ? 1u : 0u)) return false;
      loads += uint32_t(jobs.size());
      m.resident = true, m.dirty = false, m.last = frame;
    }
  }
  if (loads < 1000 || evictions < 100) return false;

  TextureResidencyTracker many;
  many.SetBudgetBytes(~0ull);
  jobs.clear();
  for (uint32_t i = 0; i < 8000; ++i) {
    uint32_t fetch[6]{};
    MakeTexFetch(0, fetch);
    x::TextureFetch tf{};
    std::memcpy(&tf, fetch, sizeof(tf));
    tf.base_address = 1 + i * 4;
    std::memcpy(fetch, &tf, sizeof(tf));
    many.BeginFrameScan();
    many.CheckFetch(fetch, TextureKind::k2D, 1, jobs);
  }
  const auto start = std::chrono::steady_clock::now();
  constexpr uint32_t kFrames = 200, kWrites = 130;
  for (uint32_t i = 0; i < kFrames * kWrites; ++i) many.Invalidate((1 + rng.Range(8000) * 4) << 12, 4096);
  std::printf("texture writes: %u loads and %u evictions as in the model; %u writes with %zu textures: %.3f ms\n",
              loads, evictions, kWrites, many.EntryCount(),
              std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() / kFrames);
  return true;
}

// The index buffer cache against a plain model that looks at every entry: random writes, draws and full
// buffers. Then the time of a write to a page with indices, with few and with many index buffers.
bool TestIndexWrites() {
  struct Model {
    uint32_t address = 0, count = 0;
    uint64_t last = 0;
    bool live = false;
  };
  Rng rng{0x1DEA5EEDull};
  std::vector<uint8_t> guest(8u << 20), ring(256u << 10);
  for (uint8_t& b : guest) b = uint8_t(rng.Next());
  std::vector<Model> model(3000);
  for (Model& m : model) {
    m.address = rng.Range(uint32_t(guest.size()) - 40000u) & ~1u;
    m.count = 3u * (1u + rng.Range(rng.Range(20) ? 200u : 1500u));
  }
  const auto acquire = [&](IndexBufferCache& cache, uint32_t address, uint32_t count,
                           IndexBufferCache::CachedEntry& out, bool& hit) {
    const auto prim = x::PrimitiveType::kTriangleList;
    return cache.Acquire(PlanPrimitiveDraw(prim, count, IndexFormat::k16, false, 0), prim, count,
                         IndexFormat::k16, address, guest.data(), guest.size(), x::Endian::k8in16,
                         false, 0, false, ring.data(), out, hit);
  };
  IndexBufferCache cache;
  cache.Init(ring.size());
  uint32_t dropped = 0, full = 0;
  for (uint64_t frame = 1; frame <= 6000; ++frame) {
    const uint64_t done = frame > 3 ? frame - 3 : 0;
    cache.BeginFrame(frame, done);
    const uint32_t part = uint32_t(frame / 4) * 7u;  // other buffers from time to time
    for (uint32_t i = 0; i < 60; ++i) {
      if (!rng.Range(3)) {
        const uint32_t bytes = 1u + rng.Range(rng.Range(40) ? 64u : 40000u);
        const uint32_t at = rng.Range(uint32_t(guest.size()) - bytes);
        for (uint32_t b = 0; b < bytes; b += 1u + rng.Range(16)) guest[at + b] ^= uint8_t(rng.Next());
        cache.Invalidate(at, bytes);
        for (Model& m : model) {
          if (!m.live || m.address >= at + bytes || at >= m.address + m.count * 2u) continue;
          m.live = false;
          ++dropped;
        }
      }
      Model& m = model[(part + rng.Range(100)) % model.size()];
      IndexBufferCache::CachedEntry e;
      bool hit = false;
      const size_t before = cache.CachedCount();
      if (!acquire(cache, m.address, m.count, e, hit) || hit != m.live) return false;
      if (!hit && cache.CachedCount() != before + 1u) {  // no room: all that the GPU is done with went
        for (Model& o : model) o.live = o.live && o.last > done;
        ++full;
      }
      m.live = true, m.last = frame;
      size_t live = 0;
      for (const Model& o : model) live += o.live;
      if (live != cache.CachedCount() || e.out_index_count != m.count || e.out_32bit) return false;
      for (uint32_t k = 0; k < m.count * 2u; ++k) {
        if (ring[e.ring_offset + k] != guest[(m.address + k) ^ 1u]) return false;
      }
    }
  }
  if (dropped < 1000 || full < 20) return false;

  std::printf("index writes: %u dropped and %u times full as in the model; a write to a page with indices:",
              dropped, full);
  guest.resize(64u << 20), ring.resize(32u << 20);
  for (const uint32_t buffers : {1500u, 18000u}) {
    IndexBufferCache many;
    many.Init(ring.size());
    many.BeginFrame(1, 0);
    IndexBufferCache::CachedEntry e;
    bool hit = false;
    for (uint32_t i = 0; i < buffers; ++i) {
      if (!acquire(many, 4096u + i * 2048u, 600, e, hit)) return false;
    }
    constexpr uint32_t kWrites = 1000;
    const auto start = std::chrono::steady_clock::now();
    for (uint32_t i = 0; i < kWrites; ++i) many.Invalidate(4096u + i * 37u % buffers * 2048u, 1);
    std::printf(" %.2f us with %u buffers", std::chrono::duration<double, std::micro>(
                std::chrono::steady_clock::now() - start).count() / kWrites, buffers);
  }
  std::printf("\n");
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  bool break_req3 = false;
  bool break_req4 = false;
  uint32_t main_frames = 100000;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--break-req3") == 0) break_req3 = true;
    if (std::strcmp(argv[i], "--break-req4") == 0) break_req4 = true;
    if (std::strncmp(argv[i], "--frames=", 9) == 0) {
      main_frames = static_cast<uint32_t>(std::strtoul(argv[i] + 9, nullptr, 10));
    }
  }

  if (!TestResidencyRecheck()) {
    std::fprintf(stderr, "FAILED: texture not loaded again after its resolved image was replaced\n");
    return 1;
  }

  if (!TestImagesOutliveScaleChange()) {
    std::fprintf(stderr, "FAILED: the threads disagree about a resolved image after a scale change\n");
    return 1;
  }

  if (!TestResidencyWrites()) {
    std::fprintf(stderr, "FAILED: writes to texture memory differ from the model\n");
    return 1;
  }

  if (!TestIndexWrites()) {
    std::fprintf(stderr, "FAILED: writes to index memory differ from the model\n");
    return 1;
  }

  const auto t0 = std::chrono::steady_clock::now();
  std::string err;
  uint32_t read_checks = 0;
  uint32_t total_grows = 0;

  if (!RunStress(main_frames, break_req3, break_req4, 0x123456789ABCDEF0ull, 2, err, read_checks,
                 total_grows)) {
    std::fprintf(stderr, "STRESS FAILED (%s%s): %s\n", break_req3 ? "break-req3 " : "",
                 break_req4 ? "break-req4 " : "", err.c_str());
    return 1;
  }

  // Random shutdown torture: 50 short runs calling Shutdown() mid-encode at random frame counts.
  uint32_t shutdown_cycles = 0;
  if (!break_req3 && !break_req4) {
    Rng r{0xCAFEBABE12345678ull};
    for (uint32_t c = 0; c < 50u; ++c) {
      const uint32_t n = 1u + r.Range(120u);
      if (!RunStress(n, false, false, 0x99990000ull + c, (c & 1u) ? 4u : 2u, err, read_checks,
                     total_grows)) {
        std::fprintf(stderr, "SHUTDOWN CYCLE %u (%u frames) FAILED: %s\n", c, n, err.c_str());
        return 1;
      }
      ++shutdown_cycles;
    }
  }

  if (!break_req3 && !break_req4 && total_grows < 20u) {
    std::fprintf(stderr, "STRESS FAILED: expected >= 20 buffer grows, got %u\n", total_grows);
    return 1;
  }

  const double ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  std::printf(
      "STRESS PASSED: %u main frames + %u random shutdown cycles, %u ReadFrame checks, %u buffer "
      "grows (%.1f ms)\n",
      main_frames, shutdown_cycles, read_checks, total_grows, ms);
  return 0;
}
