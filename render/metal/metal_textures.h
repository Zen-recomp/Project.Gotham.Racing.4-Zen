// Metal texture and sampler cache with resolved-image priority (2D/Array/Cube/Mips),
// native signed BC4/BC5 handling, and prepared-staging uploads (macOS 14+).
//
// THREADS: owned strictly by the encode thread after Init() (until Shutdown()).
// Never reads guest physical memory: all untiling happens on the game thread (+ untile pool)
// inside Swap() before Swap() returns, and arrives here as pre-untiled staging MTLBuffers.
#pragma once

#import <Metal/Metal.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <unordered_map>
#include <vector>

#include "../frame_api.h"
#include "core/hd_cache.h"
#include "core/pipeline_state.h"
#include "core/texture_layout.h"
#include "core/texture_staging.h"

namespace pgr4::metal {

struct ResolvedTextureMatch {
  id<MTLTexture> texture = nil;
  uint32_t base_level = 0;
  uint32_t level_count = 1;
  uint32_t base_slice = 0;
  uint32_t slice_count = 1;
  uint64_t seq = 0;
  bool rb_swapped = false;
};

using ResolvedLookupFn =
    std::function<bool(const TextureKey& sample_key, ResolvedTextureMatch& out)>;

class MetalTextureCache {
 public:
  // Init runs before the encode thread starts.
  bool Init(id<MTLDevice> device);
  void SetResolvedLookup(ResolvedLookupFn fn) { resolved_lookup_ = std::move(fn); }

  // Encode thread: applies budget evictions decided by the game thread's TextureResidencyTracker.
  void ApplyEvictions(const std::vector<PreparedTextureKey>& evicted);

  // Encode thread: creates/updates GPU textures from pre-untiled pooled staging MTLBuffers in
  // one single batched MTLBlitCommandEncoder before encoding the frame's render passes.
  void ApplyPreparedUploads(const std::vector<TextureUploadSpec>& uploads,
                            const std::vector<id<MTLBuffer>>& staging_slabs,
                            id<MTLCommandBuffer> cb, uint64_t frame_id);

  // Encode thread: returns a swizzled MTLTexture ready for shader sampling (checking resolved
  // images first, then resident GPU textures). Never reads guest memory.
  // `hd_levels`: null = never an HD replacement; otherwise receives how many levels finer than the
  // game's texture the returned one is, for GetSampler().
  id<MTLTexture> GetTexture(const uint32_t fetch_dwords[6], pgr4::gfx::TextureKind expected_kind,
                            uint64_t frame_id, uint32_t* hd_levels = nullptr);

  // Encode thread: returns a cached MTLSamplerState for fetch + shader instruction overrides.
  // `anisotropy_setting`: 0 = game default, 1..16 = override for linear mipmapped 2D samplers.
  id<MTLSamplerState> GetSampler(const uint32_t fetch_dwords[6], uint8_t mag_override,
                                 uint8_t min_override, uint8_t mip_override,
                                 uint8_t aniso_override, uint8_t anisotropy_setting = 0,
                                 uint32_t hd_levels = 0);

  // Opens the player's HD texture pack. Before the encode thread starts. False = there is none.
  bool OpenHdPack(const std::string& path);
  // Joins the HD loading threads and frees the HD textures. After the encode thread has ended.
  void CloseHdPack() { hd_.Close(); }
  // Encode thread, once a frame before the render passes: switches HD textures on or off and copies
  // the next part of the loaded ones. Does nothing without a pack.
  void UpdateHd(id<MTLCommandBuffer> cb, uint64_t frame_id, bool enabled);

  // Encode thread: release cached views / samplers after settings changes (no leak).
  void ClearResolvedViews() { resolved_views_.clear(); }
  void ClearSamplers() { samplers_.clear(); }

  // Encode thread (immutable after Init): fallback 1x1 black texture of `kind`.
  id<MTLTexture> FallbackTexture(pgr4::gfx::TextureKind kind) const;

  // Any thread: total texture uploads completed since Init().
  uint32_t TexturesLoaded() const { return textures_loaded_.load(std::memory_order_relaxed); }

 private:
  struct CachedTexture {
    TextureKey key{};
    uint64_t gpu_bytes = 0;
    id<MTLTexture> texture = nil;
    std::unordered_map<uint64_t, id<MTLTexture>> swizzle_views;
    uint64_t last_frame = 0;
    HdContents contents;
    bool in_hd_pack = false;
  };
  struct HdTexture {
    id<MTLTexture> texture = nil;
    std::unordered_map<uint64_t, id<MTLTexture>> swizzle_views;
  };

  id<MTLTexture> CreateTextureForKey(const TextureKey& key, MTLPixelFormat create_fmt,
                                     uint64_t& gpu_bytes_out);
  id<MTLTexture> GetSwizzledView(id<MTLTexture> base_tex, MTLPixelFormat view_fmt,
                                 MTLTextureType view_type, NSRange levels, NSRange slices,
                                 const Swizzle4& sw, uint64_t extra_salt,
                                 std::unordered_map<uint64_t, id<MTLTexture>>& cache);

  id<MTLDevice> device_ = nil;
  ResolvedLookupFn resolved_lookup_;

  std::unordered_map<TextureKey, CachedTexture, TextureKeyHasher> textures_;
  // Separate cache for BC4/BC5 snorm textures (Metal forbids unorm->snorm view reinterpretation).
  std::unordered_map<TextureKey, CachedTexture, TextureKeyHasher> signed_bc_textures_;
  std::unordered_map<uint64_t, id<MTLSamplerState>> samplers_;
  std::unordered_map<uint64_t, id<MTLTexture>> resolved_views_;

  id<MTLTexture> fallback_2d_ = nil;
  id<MTLTexture> fallback_2d_array_ = nil;
  id<MTLTexture> fallback_3d_ = nil;
  id<MTLTexture> fallback_cube_ = nil;

  HdTextureCache hd_;
  uint64_t resident_bytes_ = 0;
  std::atomic<uint32_t> textures_loaded_{0};
  uint64_t unsupported_logged_mask_ = 0;
  uint64_t mixed_sign_logged_mask_ = 0;
  bool missing_upload_logged_ = false;
};

}  // namespace pgr4::metal
