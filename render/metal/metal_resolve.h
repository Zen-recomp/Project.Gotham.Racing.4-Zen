// Metal EDRAM resolve engine: full 2D / 2DArray / Cube / mip-chain resolved texture pool
// backed by portable ResolvedImageRegistry (Review Points 1 & 6), blit copies, and compute
// resolves with Xenos 7e3 clamping/quantization, 20e4 float depth, MSAA sample selection, and
// exponent bias / RB swap (macOS 14+).
#pragma once

#import <Metal/Metal.h>

#include <cstdint>
#include <unordered_set>
#include <vector>

#include "core/resolved_registry.h"
#include "core/rt_tracker.h"
#include "metal_textures.h"

namespace pgr4::metal {

class MetalResolver {
 public:
  bool Init(id<MTLDevice> device);

  // Gets or creates the GPU-resident whole texture (all cube faces / array slices / mip levels)
  // for `dest`, ready for tile-resolve, blit, or compute resolve into (dst_slice, dst_level).
  // `cb` (no encoder open) is needed when need_shader_write is set: an image that compute shaders
  // could not write so far is replaced by one they can, with its contents.
  id<MTLTexture> GetOrCreateDestTexture(const ResolveDestDesc& dest, bool is_depth,
                                        bool need_shader_write, id<MTLCommandBuffer> cb = nil);

  // Returns a ping-pong texture matching `dest` that is distinct from any currently registered
  // texture at `dest` (so a 1x pass can sample the previous resolved image while rendering
  // directly into the next one without a read-write hazard). Does not register it yet: call
  // RegisterTileResolved() after the render pass ends.
  id<MTLTexture> GetFreshDestTexture(const ResolveDestDesc& dest, bool is_depth);

  // Executes a non-tile ResolveOp (kBlitCopy or kComputeResolve) on `cb`.
  bool ExecuteResolve(id<MTLCommandBuffer> cb, const ResolveOp& op, id<MTLTexture> src_texture);

  // Bumps sequence / registers a tile-folded resolve output in the resolved-image registry.
  void RegisterTileResolved(const ResolveDestDesc& dest, bool is_depth, id<MTLTexture> tex);

  // Looks up the most recent GPU-resident resolved image matching `sample_key` (any address).
  bool Find(const TextureKey& sample_key, ResolvedTextureMatch& out) const;

  // Drops resolved entries whose GUEST physical extent overlaps [address, address + size).
  void Invalidate(uint32_t address, uint32_t size);

 private:
  // Metal compresses a texture without loss only if it has neither the shader-write nor the
  // pixel-format-view usage. Screen-sized images that only render passes and blits write go without
  // both; they are only ever viewed in their own format.
  bool MayCompress(MTLTextureDescriptor* td, const ResolveDestDesc& dest) const;
  static uint64_t ImageKey(const ResolveDestDesc& dest) {
    const uint32_t page = dest.texture_key.base_page ? dest.texture_key.base_page : dest.guest_address >> 12;
    return uint64_t(page) << 32 | static_cast<uint32_t>(dest.metal_format);
  }
  void LogImage(const char* what, id<MTLTexture> tex, const ResolveDestDesc& dest) const;
  bool opt_compress_ = true;
  bool log_ = false;  // PGR4_PROFILE_LOG
  std::unordered_set<uint64_t> compute_written_;  // images a compute resolve has written once

  id<MTLDevice> device_ = nil;
  id<MTLComputePipelineState> pso_color_1x_ = nil;
  id<MTLComputePipelineState> pso_color_msaa_ = nil;
  id<MTLComputePipelineState> pso_depth_1x_ = nil;
  id<MTLComputePipelineState> pso_depth_msaa_ = nil;

  ResolvedImageRegistry registry_;
  std::vector<id<MTLTexture>> textures_;
  std::vector<id<MTLTexture>> spare_textures_;
};

}  // namespace pgr4::metal
