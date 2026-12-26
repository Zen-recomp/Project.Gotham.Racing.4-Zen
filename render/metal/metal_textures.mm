// Metal texture and sampler cache implementation (macOS 14+).
// Encode-thread-only after Init(); never touches guest physical memory.
#include "metal_textures.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "metal_types.h"

namespace pgr4::metal {

namespace {

MTLTextureType ToMTLTextureType(const TextureKey& key, pgr4::gfx::TextureKind expected_kind) {
  if (key.dimension == xenos::DataDimension::k3D) return MTLTextureType3D;
  if (expected_kind == pgr4::gfx::TextureKind::kCube ||
      key.dimension == xenos::DataDimension::kCube) {
    return MTLTextureTypeCube;
  }
  if (expected_kind == pgr4::gfx::TextureKind::k2DArray || key.array_size() > 1u) {
    return MTLTextureType2DArray;
  }
  return MTLTextureType2D;
}

id<MTLTexture> MakeFallback(id<MTLDevice> device, MTLTextureType type) {
  MTLTextureDescriptor* desc = [[MTLTextureDescriptor alloc] init];
  desc.textureType = type;
  desc.pixelFormat = MTLPixelFormatRGBA8Unorm;
  desc.width = 1;
  desc.height = 1;
  desc.depth = 1;
  desc.mipmapLevelCount = 1;
  desc.arrayLength = 1;
  desc.storageMode = MTLStorageModeShared;
  desc.usage = MTLTextureUsageShaderRead;
  id<MTLTexture> tex = [device newTextureWithDescriptor:desc];
  const uint32_t zero = 0xFF000000u;
  uint32_t slices = (type == MTLTextureTypeCube) ? 6u : 1u;
  for (uint32_t s = 0; s < slices; ++s) {
    [tex replaceRegion:MTLRegionMake3D(0, 0, 0, 1, 1, 1)
           mipmapLevel:0
                 slice:s
             withBytes:&zero
           bytesPerRow:4
         bytesPerImage:4];
  }
  return tex;
}

}  // namespace

bool MetalTextureCache::Init(id<MTLDevice> device) {
  device_ = device;
  fallback_2d_ = MakeFallback(device, MTLTextureType2D);
  fallback_2d_array_ = MakeFallback(device, MTLTextureType2DArray);
  fallback_3d_ = MakeFallback(device, MTLTextureType3D);
  fallback_cube_ = MakeFallback(device, MTLTextureTypeCube);
  return fallback_2d_ && fallback_2d_array_ && fallback_3d_ && fallback_cube_;
}

id<MTLTexture> MetalTextureCache::FallbackTexture(pgr4::gfx::TextureKind kind) const {
  switch (kind) {
    case pgr4::gfx::TextureKind::k2DArray:
      return fallback_2d_array_;
    case pgr4::gfx::TextureKind::k3D:
      return fallback_3d_;
    case pgr4::gfx::TextureKind::kCube:
      return fallback_cube_;
    case pgr4::gfx::TextureKind::k2D:
    default:
      return fallback_2d_;
  }
}

id<MTLTexture> MetalTextureCache::GetSwizzledView(
    id<MTLTexture> base_tex, MTLPixelFormat view_fmt, MTLTextureType view_type, NSRange levels,
    NSRange slices, const Swizzle4& sw, uint64_t extra_salt,
    std::unordered_map<uint64_t, id<MTLTexture>>& cache) {
  const NSUInteger base_slices =
      (base_tex.textureType == MTLTextureTypeCube) ? 6u : base_tex.arrayLength;
  const bool full_range = (levels.location == 0 && levels.length == base_tex.mipmapLevelCount &&
                           slices.location == 0 && slices.length == base_slices);
  const bool identity_swizzle =
      sw.r == SwizzleChannel::kRed && sw.g == SwizzleChannel::kGreen &&
      sw.b == SwizzleChannel::kBlue && sw.a == SwizzleChannel::kAlpha;
  if (full_range && identity_swizzle && base_tex.pixelFormat == view_fmt &&
      base_tex.textureType == view_type) {
    return base_tex;
  }

  uint64_t vkey = (uint64_t(view_fmt) << 24) | (uint64_t(view_type) << 16) |
                  (uint64_t(sw.r) << 0) | (uint64_t(sw.g) << 4) | (uint64_t(sw.b) << 8) |
                  (uint64_t(sw.a) << 12);
  vkey ^= (uint64_t(levels.location) << 40) | (uint64_t(levels.length) << 46) |
          (uint64_t(slices.location) << 52) | (uint64_t(slices.length) << 58);
  if (extra_salt != 0) {
    vkey ^= extra_salt * 0x9E3779B97F4A7C15ull;
  }
  auto it = cache.find(vkey);
  if (it != cache.end()) return it->second;

  id<MTLTexture> view = [base_tex newTextureViewWithPixelFormat:view_fmt
                                                    textureType:view_type
                                                         levels:levels
                                                         slices:slices
                                                        swizzle:ToMTLSwizzleChannels(sw)];
  if (!view) return base_tex;
  cache.emplace(vkey, view);
  return view;
}

id<MTLTexture> MetalTextureCache::CreateTextureForKey(const TextureKey& key,
                                                      MTLPixelFormat create_fmt,
                                                      uint64_t& gpu_bytes_out) {
  MTLTextureDescriptor* desc = [[MTLTextureDescriptor alloc] init];
  desc.pixelFormat = create_fmt;
  desc.width = key.width;
  desc.height = key.height;
  desc.depth = key.depth();
  desc.mipmapLevelCount = key.mip_levels();
  if (key.dimension == xenos::DataDimension::k3D) {
    desc.textureType = MTLTextureType3D;
    desc.arrayLength = 1;
  } else if (key.dimension == xenos::DataDimension::kCube) {
    desc.textureType = MTLTextureTypeCube;
    desc.arrayLength = 1;
  } else if (key.array_size() > 1u) {
    desc.textureType = MTLTextureType2DArray;
    desc.arrayLength = key.array_size();
  } else {
    desc.textureType = MTLTextureType2D;
    desc.arrayLength = 1;
  }
  desc.storageMode = MTLStorageModePrivate;
  desc.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
  id<MTLTexture> tex = [device_ newTextureWithDescriptor:desc];
  if (!tex) return nil;
  gpu_bytes_out = uint64_t(tex.allocatedSize);
  return tex;
}

void MetalTextureCache::ApplyEvictions(const std::vector<PreparedTextureKey>& evicted) {
  for (const PreparedTextureKey& pk : evicted) {
    auto& map = pk.signed_bc ? signed_bc_textures_ : textures_;
    auto it = map.find(pk.key);
    if (it != map.end()) {
      resident_bytes_ -= std::min(resident_bytes_, it->second.gpu_bytes);
      map.erase(it);
    }
  }
}

void MetalTextureCache::ApplyPreparedUploads(const std::vector<TextureUploadSpec>& uploads,
                                             const std::vector<id<MTLBuffer>>& staging_slabs,
                                             id<MTLCommandBuffer> cb, uint64_t frame_id) {
  if (uploads.empty() || !cb) return;

  id<MTLBlitCommandEncoder> blit = nil;
  uint32_t uploaded_count = 0;

  for (const TextureUploadSpec& up : uploads) {
    if (up.slab_index >= staging_slabs.size()) continue;
    id<MTLBuffer> slab = staging_slabs[up.slab_index];
    if (!slab || up.subresources.empty()) continue;

    const MetalHostFormat* host = GetMetalHostFormat(up.key.format);
    if (!host) continue;
    const MTLPixelFormat create_fmt =
        ToMTLPixelFormat(up.signed_bc ? host->snorm : host->unorm);
    auto& cache_map = up.signed_bc ? signed_bc_textures_ : textures_;

    auto it = cache_map.find(up.key);
    if (it == cache_map.end()) {
      CachedTexture ct{};
      ct.key = up.key;
      ct.texture = CreateTextureForKey(up.key, create_fmt, ct.gpu_bytes);
      if (!ct.texture) continue;
      resident_bytes_ += ct.gpu_bytes;
      it = cache_map.emplace(up.key, std::move(ct)).first;
    }

    CachedTexture& entry = it->second;
    entry.last_frame = frame_id;
    entry.contents.Uploaded(up.content_hash, frame_id);
    entry.in_hd_pack = hd_.Has(up.content_hash);

    if (!blit) blit = [cb blitCommandEncoder];
    for (const HostSubresource& s : up.subresources) {
      [blit copyFromBuffer:slab
                 sourceOffset:up.staging_offset + s.offset
            sourceBytesPerRow:s.row_pitch
          sourceBytesPerImage:s.slice_bytes()
                   sourceSize:MTLSizeMake(s.width, s.height, s.depth)
                    toTexture:entry.texture
             destinationSlice:s.slice
             destinationLevel:s.level
            destinationOrigin:MTLOriginMake(0, 0, 0)];
    }
    ++uploaded_count;
  }

  if (blit) [blit endEncoding];
  if (uploaded_count > 0) {
    textures_loaded_.fetch_add(uploaded_count, std::memory_order_relaxed);
  }
}

id<MTLTexture> MetalTextureCache::GetTexture(const uint32_t fetch_dwords[6],
                                             pgr4::gfx::TextureKind expected_kind,
                                             uint64_t frame_id, uint32_t* hd_levels) {
  if (hd_levels) *hd_levels = 0;
  TextureKey key{};
  if (!TextureKeyFromFetch(fetch_dwords, &key)) {
    return FallbackTexture(expected_kind);
  }
  const MetalHostFormat* host = GetMetalHostFormat(key.format);
  if (!host) {
    uint64_t bit = 1ull << (static_cast<uint32_t>(key.format) & 63u);
    if (!(unsupported_logged_mask_ & bit)) {
      unsupported_logged_mask_ |= bit;
      const GuestFormatInfo* gi = GetGuestFormatInfo(key.format);
      std::fprintf(stderr, "pgr4-metal: unsupported guest texture format %u (%s)\n",
                   static_cast<uint32_t>(key.format), gi ? gi->name : "unknown");
    }
    return FallbackTexture(expected_kind);
  }

  xenos::TextureFetch tf{};
  std::memcpy(&tf, fetch_dwords, sizeof(tf));
  const Swizzle4 sw = ComposeSwizzle(tf.swizzle, host->host_swizzle);
  const uint8_t signs = SwizzleSigns(tf);
  const bool all_signed = (signs == 0x55u);
  if (signs != 0 && !all_signed) {
    uint64_t bit = 1ull << (static_cast<uint32_t>(key.format) & 63u);
    if (!(mixed_sign_logged_mask_ & bit)) {
      mixed_sign_logged_mask_ |= bit;
      std::fprintf(stderr,
                   "pgr4-metal: mixed signed/unsigned texture components (fmt=%u signs=0x%02X)\n",
                   static_cast<uint32_t>(key.format), signs);
    }
  }

  const MetalPixelFormat mfmt =
      (all_signed && host->snorm != MetalPixelFormat::kInvalid) ? host->snorm : host->unorm;
  const MTLPixelFormat view_fmt = ToMTLPixelFormat(mfmt);
  const MTLTextureType view_type = ToMTLTextureType(key, expected_kind);
  // The shader's own fetch decides the type it declares; a slot holding another one reads as empty.
  id<MTLTexture> fallback = FallbackTexture(expected_kind);
  if (view_type != fallback.textureType) return fallback;

  // 1. Resolved-image priority (supports 2D, 2DArray, Cube faces, and full/partial mip chains).
  if (resolved_lookup_ && key.base_page != 0 && !key.is_3d()) {
    ResolvedTextureMatch match{};
    if (resolved_lookup_(key, match) && match.texture != nil) {
      MTLPixelFormat rf = match.texture.pixelFormat;
      MTLPixelFormat use_fmt = (rf == view_fmt) ? view_fmt : rf;
      if (resolved_views_.size() > 512) resolved_views_.clear();
      NSRange levels = NSMakeRange(match.base_level, match.level_count);
      NSRange slices = NSMakeRange(match.base_slice, match.slice_count);
      if (view_type == MTLTextureTypeCube && slices.length != 6) return fallback;
      const Swizzle4 rsw = match.rb_swapped ? SwapSwizzleRB(sw) : sw;
      return GetSwizzledView(match.texture, use_fmt, view_type, levels, slices, rsw, match.seq,
                             resolved_views_);
    }
  }

  // 2. Resident GPU texture cache lookup (must already have been uploaded by ApplyPreparedUploads).
  const bool use_signed_bc =
      all_signed && host->snorm != MetalPixelFormat::kInvalid &&
      MetalFormatNeedsSeparateSignedTexture(host->unorm);
  auto& cache_map = use_signed_bc ? signed_bc_textures_ : textures_;

  auto it = cache_map.find(key);
  if (it == cache_map.end() || !it->second.texture) {
    if (!missing_upload_logged_) {
      missing_upload_logged_ = true;
      std::fprintf(stderr,
                   "pgr4-metal: error: texture missing from prepared uploads (base=0x%x %ux%u)\n",
                   key.base_page << 12, key.width, key.height);
    }
    return fallback;
  }

  CachedTexture& entry = it->second;
  entry.last_frame = frame_id;

  // 3. The HD replacement of exactly these contents, once it is loaded.
  if (hd_levels && entry.in_hd_pack && entry.contents.Settled(frame_id)) {
    const HdTextureCache::Ready hd = hd_.Use(entry.contents.hash, use_signed_bc, key);
    HdTexture* t = static_cast<HdTexture*>(hd.texture);
    if (t && (t->texture.textureType == MTLTextureType3D) == key.is_3d()) {
      *hd_levels = hd.extra_levels;
      return GetSwizzledView(t->texture, view_fmt, view_type,
                             NSMakeRange(0, t->texture.mipmapLevelCount), NSMakeRange(0, 1), sw, 0,
                             t->swizzle_views);
    }
  }

  NSRange levels = NSMakeRange(0, entry.texture.mipmapLevelCount);
  NSRange slices = NSMakeRange(
      0, (view_type == MTLTextureTypeCube) ? 6u : entry.texture.arrayLength);
  return GetSwizzledView(entry.texture, view_fmt, view_type, levels, slices, sw, 0,
                         entry.swizzle_views);
}

bool MetalTextureCache::OpenHdPack(const std::string& path) {
  if (path.empty()) return false;
  id<MTLDevice> device = device_;
  HdTextureCache::Host host;
  // Both run on the loading threads; MTLDevice may be used from any thread.
  host.staging = [device](size_t bytes, uint8_t** memory) -> std::shared_ptr<void> {
    @autoreleasepool {
      // Cached memory: the decoder reads back what it wrote.
      id<MTLBuffer> buffer = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
      if (!buffer) return nullptr;
      *memory = static_cast<uint8_t*>(buffer.contents);
      return std::shared_ptr<void>(const_cast<void*>(CFBridgingRetain(buffer)),
                                   [](void* p) { CFRelease(p); });
    }
  };
  host.texture = [device](const HdImage& image, uint32_t first_level,
                          bool is_signed) -> std::shared_ptr<void> {
    @autoreleasepool {
      MetalPixelFormat format = image.format;
      if (is_signed && format == MetalPixelFormat::kBC4_RUnorm) format = MetalPixelFormat::kBC4_RSnorm;
      if (is_signed && format == MetalPixelFormat::kBC5_RGUnorm) format = MetalPixelFormat::kBC5_RGSnorm;
      const HdLevel& top = image.levels[first_level];
      MTLTextureDescriptor* desc = [[MTLTextureDescriptor alloc] init];
      desc.textureType = image.volume ? MTLTextureType3D : MTLTextureType2D;
      desc.pixelFormat = ToMTLPixelFormat(format);
      desc.width = top.width;
      desc.height = top.height;
      desc.depth = top.depth;
      desc.mipmapLevelCount = image.levels.size() - first_level;
      desc.storageMode = MTLStorageModePrivate;
      desc.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
      auto t = std::make_shared<HdTexture>();
      t->texture = [device newTextureWithDescriptor:desc];
      if (!t->texture) return nullptr;
      return t;
    }
  };
  std::string error;
  if (!hd_.Open(path, std::move(host), {}, &error)) {
    std::fprintf(stderr, "pgr4-metal: the HD texture pack %s\n", error.c_str());
    return false;
  }
  std::fprintf(stderr, "pgr4-metal: HD texture pack with %zu textures (%zu unusable)\n",
               hd_.Pack().Count(), hd_.Pack().Rejected());
  return true;
}

void MetalTextureCache::UpdateHd(id<MTLCommandBuffer> cb, uint64_t frame_id, bool enabled) {
  if (!hd_.IsOpen()) return;
  hd_.BeginFrame(frame_id, enabled);
  if (!hd_.UploadsWaiting()) return;
  id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
  hd_.Upload(kHdUploadBytesPerFrame, [&](const HdTextureCache::Copy& c) {
    [blit copyFromBuffer:(__bridge id<MTLBuffer>)c.staging
               sourceOffset:c.offset
          sourceBytesPerRow:c.row_bytes
        sourceBytesPerImage:c.bytes
                 sourceSize:MTLSizeMake(c.width, c.height, 1)
                  toTexture:static_cast<HdTexture*>(c.texture)->texture
           destinationSlice:0
           destinationLevel:c.level
          destinationOrigin:MTLOriginMake(0, c.y, c.z)];
  });
  [blit endEncoding];
}

id<MTLSamplerState> MetalTextureCache::GetSampler(const uint32_t fetch_dwords[6],
                                                  uint8_t mag_override, uint8_t min_override,
                                                  uint8_t mip_override, uint8_t aniso_override,
                                                  uint8_t anisotropy_setting,
                                                  uint32_t hd_levels) {
  SamplerStateDesc desc = DecodeSamplerFromFetch(fetch_dwords, mag_override, min_override,
                                                 mip_override, aniso_override, anisotropy_setting);
  AdjustSamplerForHd(desc, hd_levels);
  uint64_t key = desc.Hash();
  auto it = samplers_.find(key);
  if (it != samplers_.end()) return it->second;

  MTLSamplerDescriptor* sd = [[MTLSamplerDescriptor alloc] init];
  sd.sAddressMode = ToMTLAddressMode(desc.address_u);
  sd.tAddressMode = ToMTLAddressMode(desc.address_v);
  sd.rAddressMode = ToMTLAddressMode(desc.address_w);
  sd.borderColor = ToMTLBorderColor(desc.border_color);
  sd.minFilter = ToMTLFilter(desc.min_filter);
  sd.magFilter = ToMTLFilter(desc.mag_filter);
  sd.mipFilter = ToMTLMipFilter(desc.mip_filter);
  sd.maxAnisotropy = std::max<NSUInteger>(desc.max_anisotropy, 1);
  sd.lodMinClamp = float(desc.lod_min);
  sd.lodMaxClamp = float(desc.lod_max);
  sd.normalizedCoordinates = YES;
  id<MTLSamplerState> state = [device_ newSamplerStateWithDescriptor:sd];
  samplers_.emplace(key, state);
  return state;
}

}  // namespace pgr4::metal
