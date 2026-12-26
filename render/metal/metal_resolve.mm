// Metal EDRAM resolve compute shaders and blit fast-path (macOS 14+).
//
// Format packing & 7e3 / 20e4 math follow Xenia / ReXGlue (BSD-3-Clause) and
// pgr4-native/src/native/resolve.cpp (MIT License).
#include "metal_resolve.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "metal_types.h"

namespace pgr4::metal {

namespace {

static NSString* const kResolveMsl = @R"(
#include <metal_stdlib>
using namespace metal;

struct ResolveParams {
  int2 src_origin;
  uint2 size;
  uint2 dst_origin;
  uint src_format;      // ColorRenderTargetFormat or DepthRenderTargetFormat
  uint sample_select;   // xenos::CopySampleSelect (0..6)
  uint sample_count;    // 1, 2, or 4
  uint flags;           // bit 0: swap_rb, bit 1: is_7e3, bit 2: dest_is_unorm
  float exp_scale;      // exp2(exp_bias)
  uint pad;
};

static inline float3 quantize_7e3(float3 c) {
  c = select(c, float3(0.0f), isnan(c));
  c = clamp(c, float3(0.0f), float3(31.875f));
  uint3 u = as_type<uint3>(c);
  float3 normal = as_type<float3>((u + 0x7FFFu + ((u >> 16u) & 1u)) & 0xFFFF0000u);
  uint3 t = uint3(c * 33554432.0f);
  float3 denormal = float3((t + 0x7FFFu + ((t >> 16u) & 1u)) >> 16u) * (1.0f / 512.0f);
  return select(normal, denormal, c < 0.25f);
}

static inline float4 edram_sample(float4 c, uint flags) {
  if (flags & 2u) {
    float a = isnan(c.a) ? 0.0f : clamp(c.a, 0.0f, 1.0f);
    a = floor(a * 3.0f + 0.5f) * (1.0f / 3.0f);
    return float4(quantize_7e3(c.rgb), a);
  }
  return c;
}

static inline uint map_sample(uint s, uint n) {
  if (n == 4u) return s & 3u;
  if (n == 2u) return 1u - (s & 1u);
  return 0u;
}

kernel void resolve_color_1x(texture2d<float, access::read> src [[texture(0)]],
                             texture2d<float, access::write> dst [[texture(1)]],
                             constant ResolveParams& p [[buffer(0)]],
                             uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.size.x || gid.y >= p.size.y) return;
  uint2 sp = uint2(max(p.src_origin + int2(gid), int2(0)));
  float4 c = edram_sample(src.read(sp), p.flags);
  c *= p.exp_scale;
  if (p.flags & 1u) c = c.bgra;
  if (p.flags & 4u) c = clamp(select(c, float4(0.0f), isnan(c)), 0.0f, 1.0f);
  dst.write(c, p.dst_origin + gid);
}

kernel void resolve_color_msaa(texture2d_ms<float, access::read> src [[texture(0)]],
                               texture2d<float, access::write> dst [[texture(1)]],
                               constant ResolveParams& p [[buffer(0)]],
                               uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.size.x || gid.y >= p.size.y) return;
  uint2 sp = uint2(max(p.src_origin + int2(gid), int2(0)));
  float4 c;
  if (p.sample_select <= 3u) {
    c = edram_sample(src.read(sp, map_sample(p.sample_select, p.sample_count)), p.flags);
  } else if (p.sample_count == 4u && p.sample_select == 6u) {
    c = (edram_sample(src.read(sp, 0), p.flags) + edram_sample(src.read(sp, 1), p.flags) +
         edram_sample(src.read(sp, 2), p.flags) + edram_sample(src.read(sp, 3), p.flags)) * 0.25f;
  } else if (p.sample_count == 4u && p.sample_select == 5u) {
    c = (edram_sample(src.read(sp, 2), p.flags) + edram_sample(src.read(sp, 3), p.flags)) * 0.5f;
  } else {
    c = (edram_sample(src.read(sp, 0), p.flags) + edram_sample(src.read(sp, 1), p.flags)) * 0.5f;
  }
  c *= p.exp_scale;
  if (p.flags & 1u) c = c.bgra;
  if (p.flags & 4u) c = clamp(select(c, float4(0.0f), isnan(c)), 0.0f, 1.0f);
  dst.write(c, p.dst_origin + gid);
}

static inline float quantize_depth(float d, uint src_format) {
  d = isnan(d) ? 0.0f : clamp(d, 0.0f, 1.0f);
  if (src_format == 1u) {
    uint u = as_type<uint>(clamp(d, 0.0f, 1.99999988f));
    if (u < 0x38800000u) {
      uint shift = 113u - (u >> 23u);
      u = shift < 24u ? (((u & 0x7FFFFFu) | 0x800000u) >> shift) : 0u;
    } else {
      u += 0xC8000000u;
    }
    uint d24 = (u >> 3u) & 0xFFFFFFu;
    if (d24 == 0u) return 0.0f;
    uint m = d24 & 0xFFFFFu;
    int e = int(d24 >> 20u);
    if (e == 0) {
      int lz = int(clz(m)) - (32 - 21);
      e = 1 - lz;
      m = (m << uint(lz)) & 0xFFFFFu;
    }
    return as_type<float>((uint(e + 112) << 23u) | (m << 3u));
  }
  float d24 = rint(d * 16777215.0f);
  return d24 * (1.0f / 16777215.0f);
}

kernel void resolve_depth_1x(texture2d<float, access::read> src [[texture(0)]],
                             texture2d<float, access::write> dst [[texture(1)]],
                             constant ResolveParams& p [[buffer(0)]],
                             uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.size.x || gid.y >= p.size.y) return;
  uint2 sp = uint2(max(p.src_origin + int2(gid), int2(0)));
  float d = quantize_depth(src.read(sp).x, p.src_format);
  dst.write(float4(d, d, d, 1.0f), p.dst_origin + gid);
}

kernel void resolve_depth_msaa(texture2d_ms<float, access::read> src [[texture(0)]],
                               texture2d<float, access::write> dst [[texture(1)]],
                               constant ResolveParams& p [[buffer(0)]],
                               uint2 gid [[thread_position_in_grid]]) {
  if (gid.x >= p.size.x || gid.y >= p.size.y) return;
  uint2 sp = uint2(max(p.src_origin + int2(gid), int2(0)));
  uint sel = p.sample_select <= 3u ? p.sample_select
                                   : ((p.sample_select == 5u && p.sample_count == 4u) ? 2u : 0u);
  float d = quantize_depth(src.read(sp, map_sample(sel, p.sample_count)).x, p.src_format);
  dst.write(float4(d, d, d, 1.0f), p.dst_origin + gid);
}
)";

struct ResolveShaderParams {
  int32_t src_origin[2];
  uint32_t size[2];
  uint32_t dst_origin[2];
  uint32_t src_format;
  uint32_t sample_select;
  uint32_t sample_count;
  uint32_t flags;
  float exp_scale;
  uint32_t pad;
};
static_assert(sizeof(ResolveShaderParams) == 48);

bool IsUnormDest(MetalPixelFormat f) {
  switch (f) {
    case MetalPixelFormat::kR8Unorm:
    case MetalPixelFormat::kRG8Unorm:
    case MetalPixelFormat::kB5G6R5Unorm:
    case MetalPixelFormat::kRGBA8Unorm:
    case MetalPixelFormat::kBGRA8Unorm:
    case MetalPixelFormat::kRGB10A2Unorm:
    case MetalPixelFormat::kR16Unorm:
    case MetalPixelFormat::kRG16Unorm:
    case MetalPixelFormat::kRGBA16Unorm:
      return true;
    default:
      return false;
  }
}

bool FormatSupportsShaderWrite(MetalPixelFormat fmt) {
  switch (fmt) {
    case MetalPixelFormat::kDepth32Float:
    case MetalPixelFormat::kDepth32Float_Stencil8:
    case MetalPixelFormat::kB5G6R5Unorm:
    case MetalPixelFormat::kA1BGR5Unorm:
    case MetalPixelFormat::kABGR4Unorm:
    case MetalPixelFormat::kBC1_RGBA:
    case MetalPixelFormat::kBC2_RGBA:
    case MetalPixelFormat::kBC3_RGBA:
    case MetalPixelFormat::kBC4_RUnorm:
    case MetalPixelFormat::kBC4_RSnorm:
    case MetalPixelFormat::kBC5_RGUnorm:
    case MetalPixelFormat::kBC5_RGSnorm:
      return false;
    default:
      return true;
  }
}

}  // namespace

bool MetalResolver::Init(id<MTLDevice> device) {
  device_ = device;
  const char* compress = std::getenv("PGR4_OPT_COMPRESS");
  opt_compress_ = !(compress && std::strcmp(compress, "0") == 0);
  const char* log = std::getenv("PGR4_PROFILE_LOG");
  log_ = log && std::strcmp(log, "0") != 0;
  MTLCompileOptions* opts = [[MTLCompileOptions alloc] init];
  opts.preserveInvariance = YES;
#if defined(__MAC_15_0)
  if (@available(macOS 15.0, *)) {
    opts.mathMode = MTLMathModeSafe;
    opts.mathFloatingPointFunctions = MTLMathFloatingPointFunctionsPrecise;
  } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    opts.fastMathEnabled = NO;
#pragma clang diagnostic pop
  }
#else
  opts.fastMathEnabled = NO;
#endif
  NSError* err = nil;
  id<MTLLibrary> lib = [device newLibraryWithSource:kResolveMsl options:opts error:&err];
  if (!lib) {
    std::fprintf(stderr, "pgr4-metal: resolve shader compile failed: %s\n",
                 err ? err.localizedDescription.UTF8String : "unknown");
    return false;
  }
  auto make_pso = [&](NSString* name) -> id<MTLComputePipelineState> {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) return nil;
    NSError* pe = nil;
    id<MTLComputePipelineState> pso = [device newComputePipelineStateWithFunction:fn error:&pe];
    if (!pso) {
      std::fprintf(stderr, "pgr4-metal: resolve PSO %s failed: %s\n", name.UTF8String,
                   pe ? pe.localizedDescription.UTF8String : "unknown");
    }
    return pso;
  };
  pso_color_1x_ = make_pso(@"resolve_color_1x");
  pso_color_msaa_ = make_pso(@"resolve_color_msaa");
  pso_depth_1x_ = make_pso(@"resolve_depth_1x");
  pso_depth_msaa_ = make_pso(@"resolve_depth_msaa");
  return pso_color_1x_ && pso_color_msaa_ && pso_depth_1x_ && pso_depth_msaa_;
}

void MetalResolver::LogImage(const char* what, id<MTLTexture> tex, const ResolveDestDesc& dest) const {
  if (!log_ || !tex) return;
  std::fprintf(stderr, "pgr4-metal: image at page 0x%x, %lux%lu format %lu: %s\n",
               static_cast<unsigned>(ImageKey(dest) >> 32), static_cast<unsigned long>(tex.width),
               static_cast<unsigned long>(tex.height), static_cast<unsigned long>(tex.pixelFormat), what);
}

bool MetalResolver::MayCompress(MTLTextureDescriptor* td, const ResolveDestDesc& dest) const {
  return opt_compress_ && td.textureType == MTLTextureType2D && td.mipmapLevelCount == 1 &&
         td.width * td.height >= 512u * 1024u && !compute_written_.count(ImageKey(dest));
}

id<MTLTexture> MetalResolver::GetOrCreateDestTexture(const ResolveDestDesc& dest, bool is_depth,
                                                     bool need_shader_write,
                                                     id<MTLCommandBuffer> cb) {
  if (need_shader_write && opt_compress_) compute_written_.insert(ImageKey(dest));
  bool recreated = false;
  const ResolvedImageEntry& entry = registry_.RegisterResolve(dest, is_depth, recreated);
  if (entry.id >= textures_.size()) textures_.resize(entry.id + 1, nil);

  id<MTLTexture> keep = nil;  // the contents to take over
  if (!recreated && textures_[entry.id] != nil) {
    id<MTLTexture> have = textures_[entry.id];
    if (!need_shader_write || !opt_compress_ || (have.usage & MTLTextureUsageShaderWrite) ||
        !FormatSupportsShaderWrite(entry.key.metal_format)) {
      return have;
    }
    keep = have;
  }

  const ResolvedTextureKey& k = entry.key;
  MTLTextureDescriptor* td = [[MTLTextureDescriptor alloc] init];
  if (k.dimension == xenos::DataDimension::kCube) {
    td.textureType = MTLTextureTypeCube;
    td.arrayLength = 1;
  } else if (k.array_size > 1u) {
    td.textureType = MTLTextureType2DArray;
    td.arrayLength = k.array_size;
  } else {
    td.textureType = MTLTextureType2D;
    td.arrayLength = 1;
  }
  // Compute shaders cannot write the packed 16-bit formats. No render target has one, so such an image
  // only ever comes from the compute path, and it is sampled through views of its own format.
  const bool packed16 = k.metal_format == MetalPixelFormat::kB5G6R5Unorm ||
                        k.metal_format == MetalPixelFormat::kA1BGR5Unorm ||
                        k.metal_format == MetalPixelFormat::kABGR4Unorm;
  const MetalPixelFormat host_format = packed16 ? MetalPixelFormat::kRGBA8Unorm : k.metal_format;
  td.pixelFormat = ToMTLPixelFormat(host_format);
  td.width = std::max<NSUInteger>(k.host_width ? k.host_width : k.width, 1);
  td.height = std::max<NSUInteger>(k.host_height ? k.host_height : k.height, 1);
  td.mipmapLevelCount = std::max<NSUInteger>(k.mip_levels, 1);
  td.storageMode = MTLStorageModePrivate;

  const bool writable = FormatSupportsShaderWrite(host_format);
  td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget |
             MTLTextureUsagePixelFormatView;
  if ((need_shader_write || writable) && writable) {
    td.usage |= MTLTextureUsageShaderWrite;
  }
  const bool compress = !need_shader_write && MayCompress(td, dest);
  if (compress) td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;

  id<MTLTexture> tex = [device_ newTextureWithDescriptor:td];
  if (compress) LogImage("compressible", tex, dest);
  if (keep) LogImage("replaced for a compute copy", tex, dest);
  if (keep && tex && cb) {
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:keep toTexture:tex];
    [blit endEncoding];
  }
  textures_[entry.id] = tex;
  return tex;
}

id<MTLTexture> MetalResolver::GetFreshDestTexture(const ResolveDestDesc& dest, bool is_depth) {
  // Look up current texture (if any) without mutating registry_ so draws in the active pass
  // keep sampling the old texture until RegisterTileResolved() publishes the new one at pass end.
  ResolvedLookupResult cur{};
  id<MTLTexture> existing = nil;
  if (dest.texture_key.base_page != 0 && registry_.Find(dest.texture_key, cur) &&
      cur.id < textures_.size()) {
    existing = textures_[cur.id];
  }
  const uint32_t w = std::max<uint32_t>(dest.host_width ? dest.host_width : dest.width, 1u);
  const uint32_t h = std::max<uint32_t>(dest.host_height ? dest.host_height : dest.height, 1u);
  const MTLPixelFormat pf = ToMTLPixelFormat(dest.metal_format);
  if (cur.id < spare_textures_.size()) {
    id<MTLTexture> sp = spare_textures_[cur.id];
    if (sp && sp != existing && sp.width == w && sp.height == h && sp.pixelFormat == pf &&
        sp.textureType == MTLTextureType2D && sp.mipmapLevelCount == 1 && sp.arrayLength == 1 &&
        ((sp.usage & MTLTextureUsageShaderWrite) || !compute_written_.count(ImageKey(dest)))) {
      return sp;
    }
  }
  MTLTextureDescriptor* td = [[MTLTextureDescriptor alloc] init];
  td.textureType = MTLTextureType2D;
  td.pixelFormat = pf;
  td.width = w;
  td.height = h;
  td.mipmapLevelCount = 1;
  td.arrayLength = 1;
  td.storageMode = MTLStorageModePrivate;
  td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget |
             MTLTextureUsagePixelFormatView;
  if (FormatSupportsShaderWrite(dest.metal_format)) {
    td.usage |= MTLTextureUsageShaderWrite;
  }
  const bool compress = MayCompress(td, dest);
  if (compress) td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
  id<MTLTexture> tex = [device_ newTextureWithDescriptor:td];
  if (compress) LogImage("compressible", tex, dest);
  if (existing && cur.id < 4096u) {
    if (cur.id >= spare_textures_.size()) spare_textures_.resize(cur.id + 1, nil);
    spare_textures_[cur.id] = tex;
  }
  return tex;
}

void MetalResolver::RegisterTileResolved(const ResolveDestDesc& dest, bool is_depth,
                                         id<MTLTexture> tex) {
  if (!tex) return;
  bool recreated = false;
  const ResolvedImageEntry& entry = registry_.RegisterResolve(dest, is_depth, recreated);
  if (entry.id >= textures_.size()) textures_.resize(entry.id + 1, nil);
  if (entry.id >= spare_textures_.size()) spare_textures_.resize(entry.id + 1, nil);
  if (textures_[entry.id] && textures_[entry.id] != tex) {
    spare_textures_[entry.id] = textures_[entry.id];
  }
  textures_[entry.id] = tex;
}

bool MetalResolver::ExecuteResolve(id<MTLCommandBuffer> cb, const ResolveOp& planned,
                                   id<MTLTexture> src_texture) {
  if (!src_texture) return false;
  ResolveOp op = planned;
  if (!op.dest.rb_swapped) registry_.AdoptOrder(op.dest, op.source_is_depth);
  const bool swap_rb = op.swap_rb != op.dest.rb_swapped;
  const bool is_blit = op.kind == ResolveKind::kBlitCopy && !swap_rb;
  // The same test as below: the image has the format of `dest`, except the 16-bit ones, and no render
  // target has those.
  const bool copies = is_blit && src_texture.sampleCount == 1 &&
                      src_texture.pixelFormat == ToMTLPixelFormat(op.dest.metal_format);
  id<MTLTexture> dst_tex = GetOrCreateDestTexture(op.dest, op.source_is_depth, !copies, cb);
  if (!dst_tex) return false;

  const uint32_t dst_level =
      std::min<uint32_t>(op.dest.dst_level, uint32_t(dst_tex.mipmapLevelCount - 1));
  const uint32_t max_slices =
      (dst_tex.textureType == MTLTextureTypeCube) ? 6u : uint32_t(dst_tex.arrayLength);
  const uint32_t dst_slice = std::min<uint32_t>(op.dest.dst_slice, max_slices - 1u);
  const uint32_t dst_w = std::max<uint32_t>(1u, uint32_t(dst_tex.width) >> dst_level);
  const uint32_t dst_h = std::max<uint32_t>(1u, uint32_t(dst_tex.height) >> dst_level);

  const Rect2D src_rect = (!op.host_src_rect.empty()) ? op.host_src_rect : op.src_rect;
  const uint32_t dst_x = op.dest.scaled ? op.dest.host_dst_x : op.dest.dst_x;
  const uint32_t dst_y = op.dest.scaled ? op.dest.host_dst_y : op.dest.dst_y;

  const uint32_t sx = uint32_t(std::max(src_rect.x, 0));
  const uint32_t sy = uint32_t(std::max(src_rect.y, 0));
  if (sx >= src_texture.width || sy >= src_texture.height || dst_x >= dst_w || dst_y >= dst_h) {
    return true;
  }
  const uint32_t copy_w = std::min<uint32_t>(
      uint32_t(std::max(src_rect.width, 0)),
      std::min<uint32_t>(uint32_t(src_texture.width) - sx, dst_w - dst_x));
  const uint32_t copy_h = std::min<uint32_t>(
      uint32_t(std::max(src_rect.height, 0)),
      std::min<uint32_t>(uint32_t(src_texture.height) - sy, dst_h - dst_y));
  if (copy_w == 0 || copy_h == 0) return true;

  if (is_blit && src_texture.pixelFormat == dst_tex.pixelFormat && src_texture.sampleCount == 1) {
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:src_texture
              sourceSlice:0
              sourceLevel:0
             sourceOrigin:MTLOriginMake(sx, sy, 0)
               sourceSize:MTLSizeMake(copy_w, copy_h, 1)
                toTexture:dst_tex
         destinationSlice:dst_slice
         destinationLevel:dst_level
        destinationOrigin:MTLOriginMake(dst_x, dst_y, 0)];
    [blit endEncoding];
  } else {
    // Write to a single-slice, single-level 2D view so compute resolves work identically
    // for flat 2D images, 2D arrays, reflection cube faces, and mip chains.
    id<MTLTexture> dst_view = dst_tex;
    if (dst_tex.textureType != MTLTextureType2D || dst_level != 0 || dst_slice != 0) {
      dst_view = [dst_tex newTextureViewWithPixelFormat:dst_tex.pixelFormat
                                            textureType:MTLTextureType2D
                                                 levels:NSMakeRange(dst_level, 1)
                                                 slices:NSMakeRange(dst_slice, 1)];
      if (!dst_view) return false;
    }

    const bool msaa = src_texture.sampleCount > 1;
    id<MTLComputePipelineState> pso =
        op.source_is_depth ? (msaa ? pso_depth_msaa_ : pso_depth_1x_)
                           : (msaa ? pso_color_msaa_ : pso_color_1x_);
    ResolveShaderParams params{};
    params.src_origin[0] = src_rect.x;
    params.src_origin[1] = src_rect.y;
    params.size[0] = copy_w;
    params.size[1] = copy_h;
    params.dst_origin[0] = dst_x;
    params.dst_origin[1] = dst_y;
    params.src_format = op.source_guest_format;
    params.sample_select = static_cast<uint32_t>(op.sample_select);
    params.sample_count = uint32_t(src_texture.sampleCount);
    const bool is_7e3 =
        !op.source_is_depth &&
        xenos::IsColorRenderTargetFormat7e3(
            static_cast<xenos::ColorRenderTargetFormat>(op.source_guest_format));
    params.flags = (swap_rb ? 1u : 0u) | (is_7e3 ? 2u : 0u) |
                   (IsUnormDest(op.dest.metal_format) ? 4u : 0u);
    params.exp_scale = std::exp2(float(op.exp_bias));

    id<MTLComputeCommandEncoder> comp = [cb computeCommandEncoder];
    [comp setComputePipelineState:pso];
    [comp setTexture:src_texture atIndex:0];
    [comp setTexture:dst_view atIndex:1];
    [comp setBytes:&params length:sizeof(params) atIndex:0];
    [comp dispatchThreads:MTLSizeMake(copy_w, copy_h, 1)
        threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [comp endEncoding];
  }

  return true;
}

bool MetalResolver::Find(const TextureKey& sample_key, ResolvedTextureMatch& out) const {
  ResolvedLookupResult res{};
  if (!registry_.Find(sample_key, res)) return false;
  if (res.id >= textures_.size() || textures_[res.id] == nil) return false;
  out.texture = textures_[res.id];
  out.base_level = res.base_level;
  out.level_count = res.level_count;
  out.base_slice = res.base_slice;
  out.slice_count = res.slice_count;
  out.seq = res.seq;
  out.rb_swapped = res.rb_swapped;
  return true;
}

void MetalResolver::Invalidate(uint32_t address, uint32_t size) {
  auto dropped = registry_.Invalidate(address, size);
  for (ResolvedImageId id : dropped) {
    if (id < textures_.size()) textures_[id] = nil;
    if (id < spare_textures_.size()) spare_textures_[id] = nil;
  }
}

}  // namespace pgr4::metal
