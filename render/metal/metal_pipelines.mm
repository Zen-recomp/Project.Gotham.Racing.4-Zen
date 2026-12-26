// Metal shader/pipeline cache, async worker compilation, saved pipeline list,
// and utility present / partial-clear pipelines (macOS 14+).
#include "metal_pipelines.h"

#import <Foundation/Foundation.h>

#include <chrono>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>

#include "core/product_form.h"
#include "metal_types.h"

namespace pgr4::metal {

namespace {

static NSString* const kUtilityMsl = @R"(
#include <metal_stdlib>
using namespace metal;

struct PresentUniforms {
  float2 scale;
  float2 offset;
  float gamma;
  float exp_scale;
  uint flags;
  float edge;
};

struct PresentOut {
  float4 pos [[position]];
  float2 uv;
};

vertex PresentOut present_vs(uint vid [[vertex_id]],
                             constant PresentUniforms& u [[buffer(0)]]) {
  // Fullscreen triangle covering [-1, 1].
  float2 p = float2((vid == 1u) ? 3.0f : -1.0f, (vid == 2u) ? 3.0f : -1.0f);
  PresentOut o;
  o.pos = float4(p, 0.0f, 1.0f);
  // Map screen NDC back through letterbox scale/offset into [0, 1] UV (Y flipped for top-left).
  float2 uv = float2(p.x * 0.5f + 0.5f, 0.5f - p.y * 0.5f);
  o.uv = (uv - u.offset) / u.scale;
  return o;
}

fragment float4 present_ps(PresentOut in [[stage_in]],
                           texture2d<float> src [[texture(0)]],
                           sampler samp [[sampler(0)]],
                           constant PresentUniforms& u [[buffer(0)]]) {
  if (in.uv.x < 0.0f || in.uv.x > 1.0f || in.uv.y < 0.0f || in.uv.y > 1.0f) {
    return float4(0.0f, 0.0f, 0.0f, 1.0f);
  }
  float2 uv = in.uv;
  if (u.edge > 0.0f) {
    float2 pixel = 1.0f / float2(src.get_width(), src.get_height());
    uv = clamp(uv, (u.edge + 0.5f) * pixel, 1.0f - (u.flags & 4u ? u.edge + 0.5f : 1.5f) * pixel);
  }
  float4 c = src.sample(samp, uv);
  if ((u.flags & 3u) != 0u || u.exp_scale != 1.0f) {
    c *= u.exp_scale;
    if (u.flags & 1u) c = c.bgra;
    if (u.flags & 2u) c = clamp(select(c, float4(0.0f), isnan(c)), 0.0f, 1.0f);
  }
  if (u.gamma > 0.0f && u.gamma != 1.0f) {
    c.rgb = pow(max(c.rgb, float3(0.0f)), float3(u.gamma));
  }
  return float4(c.rgb, 1.0f);
}

struct PartialClearUniforms {
  float4 color;
  float4 rect_ndc;
  float depth;
  float pad0;
  float pad1;
  float pad2;
};

vertex float4 clear_vs(uint vid [[vertex_id]],
                       constant PartialClearUniforms& u [[buffer(0)]]) {
  float2 p;
  p.x = (vid & 1u) ? u.rect_ndc.z : u.rect_ndc.x;
  p.y = (vid & 2u) ? u.rect_ndc.w : u.rect_ndc.y;
  return float4(p, u.depth, 1.0f);
}

struct ClearFragOut {
  float4 c0 [[color(0)]];
  float4 c1 [[color(1)]];
  float4 c2 [[color(2)]];
  float4 c3 [[color(3)]];
};

fragment ClearFragOut clear_ps(constant PartialClearUniforms& u [[buffer(0)]]) {
  ClearFragOut o;
  o.c0 = u.color;
  o.c1 = u.color;
  o.c2 = u.color;
  o.c3 = u.color;
  return o;
}
)";

bool SwitchedOn(const char* name) {
  const char* e = std::getenv(name);
  return !(e && std::strcmp(e, "0") == 0);
}

MTLCompileOptions* MakeSafeCompileOptions() {
  MTLCompileOptions* opts = [[MTLCompileOptions alloc] init];
  opts.languageVersion = MTLLanguageVersion3_1;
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
  return opts;
}

}  // namespace

MetalPipelineCache::~MetalPipelineCache() { Shutdown(); }

bool MetalPipelineCache::Init(id<MTLDevice> device, const std::string& cache_dir, bool sync_mode) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  device_ = device;

  // Compile built-in present and partial-clear utility library.
  NSError* err = nil;
  util_lib_ = [device_ newLibraryWithSource:kUtilityMsl
                                    options:MakeSafeCompileOptions()
                                      error:&err];
  if (!util_lib_) {
    std::fprintf(stderr, "pgr4-metal: utility shader compile failed: %s\n",
                 err ? err.localizedDescription.UTF8String : "unknown");
    return false;
  }

  MTLSamplerDescriptor* sd = [[MTLSamplerDescriptor alloc] init];
  sd.minFilter = MTLSamplerMinMagFilterLinear;
  sd.magFilter = MTLSamplerMinMagFilterLinear;
  sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
  sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
  sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
  present_sampler_ = [device_ newSamplerStateWithDescriptor:sd];

  // Build 4 depth-stencil combinations for partial clears (depth on/off x stencil on/off).
  for (int i = 0; i < 4; ++i) {
    const bool cd = (i & 1) != 0;
    const bool cs = (i & 2) != 0;
    MTLDepthStencilDescriptor* dsd = [[MTLDepthStencilDescriptor alloc] init];
    dsd.depthCompareFunction = MTLCompareFunctionAlways;
    dsd.depthWriteEnabled = cd ? YES : NO;
    if (cs) {
      MTLStencilDescriptor* st = [[MTLStencilDescriptor alloc] init];
      st.stencilCompareFunction = MTLCompareFunctionAlways;
      st.stencilFailureOperation = MTLStencilOperationReplace;
      st.depthFailureOperation = MTLStencilOperationReplace;
      st.depthStencilPassOperation = MTLStencilOperationReplace;
      st.readMask = 0xFF;
      st.writeMask = 0xFF;
      dsd.frontFaceStencil = st;
      dsd.backFaceStencil = st;
    }
    clear_dss_[i] = [device_ newDepthStencilStateWithDescriptor:dsd];
  }

  compiler_.device = device;
  compiler_.one_test_product = SwitchedOn("PGR4_OPT_PRODUCT");
  queue_ = std::make_unique<PipelineQueue<Compiler>>(compiler_);
  queue_->SetShareFunctions(SwitchedOn("PGR4_OPT_SHARE_SHADERS"));
  if (SwitchedOn("PGR4_OPT_URGENT_COMPILE")) {
    queue_->SetUrgentBoost(true);
    const NSUInteger before = device.maximumConcurrentCompilationTaskCount;
    device.shouldMaximizeConcurrentCompilation = YES;
    std::fprintf(stderr, "pgr4-metal: shader compiler tasks at once: %lu, was %lu\n",
                 static_cast<unsigned long>(device.maximumConcurrentCompilationTaskCount),
                 static_cast<unsigned long>(before));
  }
  queue_->StartFiles(cache_dir, shader_list_path_, sync_mode, deadline);
  return true;
}

void MetalPipelineCache::Shutdown() {
  if (queue_) queue_->Shutdown();
  known_shaders_.clear();
  known_pipelines_.clear();
}

void MetalPipelineCache::WaitForPending() {
  if (queue_) queue_->WaitForPending();
}

void MetalPipelineCache::PruneUnusedMsaaPipelines(uint8_t keep_msaa) {
  if (!queue_) return;
  const auto pruned = queue_->PruneUnusedMsaaPipelines(keep_msaa);
  for (const PipelineStateDesc& desc : pruned) {
    known_pipelines_.erase(desc);
  }
  clear_psos_.clear();
}

void MetalPipelineCache::Compiler::Background() {
  if (pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0))
    std::fprintf(stderr, "pgr4-metal: setting compiler QoS failed\n");
}

MetalPipelineCache::Compiler::Priority MetalPipelineCache::Compiler::Boost(pthread_t worker) {
  auto token = pthread_override_qos_class_start_np(worker, QOS_CLASS_USER_INTERACTIVE, 0);
  if (!token) std::fprintf(stderr, "pgr4-metal: raising compiler QoS failed\n");
  return {token};
}

MetalPipelineCache::Compiler::Priority::~Priority() {
  if (token) pthread_override_qos_class_end_np(token);
}

gfx::ShaderResult MetalPipelineCache::Compiler::Translate(const uint32_t* words, uint32_t count,
                                                         const gfx::ShaderOptions& options) {
  auto result = gfx::TranslateShader(words, count, options);
  if (!result.ok) std::fprintf(stderr, "pgr4-metal: TranslateShader failed: %s\n", result.error.c_str());
  return result;
}

id<MTLFunction> MetalPipelineCache::Compiler::Compile(const TranslatedShader& shader,
                                                     gfx::ShaderStage stage) {
  @autoreleasepool {
    const std::string msl =
        one_test_product ? OneTestProduct(shader.result.msl) : shader.result.msl;
    NSString* src = [[NSString alloc] initWithBytes:msl.data()
                                             length:msl.size()
                                           encoding:NSUTF8StringEncoding];
    NSError* err = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:src options:MakeSafeCompileOptions() error:&err];
    NSString* name = stage == gfx::ShaderStage::kPixel ? @"ps_main" : @"vs_main";
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn)
      std::fprintf(stderr, "pgr4-metal: %s compile failed: %s\n", name.UTF8String,
                   err ? err.localizedDescription.UTF8String : "missing entry");
    return fn;
  }
}

id<MTLRenderPipelineState> MetalPipelineCache::Compiler::Build(const PipelineStateDesc& desc,
                                                              Function vs_fn, Function ps_fn) {
  @autoreleasepool {
    MTLRenderPipelineDescriptor* pd = [[MTLRenderPipelineDescriptor alloc] init];
    pd.vertexFunction = vs_fn;
    pd.fragmentFunction = desc.rasterization_enabled ? ps_fn : nil;
    pd.rasterizationEnabled = desc.rasterization_enabled ? YES : NO;
    pd.rasterSampleCount = std::max<NSUInteger>(desc.sample_count, 1);
    pd.alphaToCoverageEnabled = desc.alpha_to_coverage ? YES : NO;

    for (uint32_t i = 0; i < 4u; ++i) {
      const ColorAttachmentDesc& ca = desc.color[i];
      if (!(desc.color_target_mask & (1u << i)) || ca.format == MetalPixelFormat::kInvalid) {
        continue;
      }
      MTLRenderPipelineColorAttachmentDescriptor* cad = pd.colorAttachments[i];
      cad.pixelFormat = ToMTLPixelFormat(ca.format);
      cad.writeMask = ToMTLWriteMask(ca.write_mask);
      cad.blendingEnabled = ca.blend_enable ? YES : NO;
      if (ca.blend_enable) {
        cad.sourceRGBBlendFactor = ToMTLBlendFactor(ca.src_rgb);
        cad.destinationRGBBlendFactor = ToMTLBlendFactor(ca.dst_rgb);
        cad.rgbBlendOperation = ToMTLBlendOp(ca.op_rgb);
        cad.sourceAlphaBlendFactor = ToMTLBlendFactor(ca.src_alpha);
        cad.destinationAlphaBlendFactor = ToMTLBlendFactor(ca.dst_alpha);
        cad.alphaBlendOperation = ToMTLBlendOp(ca.op_alpha);
      }
    }

    if (desc.depth_format != MetalPixelFormat::kInvalid) {
      pd.depthAttachmentPixelFormat = ToMTLPixelFormat(desc.depth_format);
    }
    if (desc.stencil_format != MetalPixelFormat::kInvalid) {
      pd.stencilAttachmentPixelFormat = ToMTLPixelFormat(desc.stencil_format);
    }

    NSError* perr = nil;
    id<MTLRenderPipelineState> pso = [device newRenderPipelineStateWithDescriptor:pd error:&perr];
    if (!pso) {
      std::fprintf(stderr, "pgr4-metal: PSO build failed: %s\n",
                   perr ? perr.localizedDescription.UTF8String : "unknown");
      return nil;
    }
    return pso;
  }
}

const TranslatedShader* MetalPipelineCache::Translate(const pgr4::gfx::ShaderRef& ref,
                                                     const pgr4::gfx::ShaderOptions& opts,
                                                     uint64_t precomputed_opts_hash) {
  if (!ref.hash) return nullptr;
  if (!precomputed_opts_hash) precomputed_opts_hash = HashShaderOptions(opts);
  const ShaderCacheKey key{ref.hash, precomputed_opts_hash};
  if (auto it = known_shaders_.find(key); it != known_shaders_.end()) return it->second;
  const TranslatedShader* shader = queue_->Translate(ref, opts, precomputed_opts_hash);
  if (shader && shader->result.ok) known_shaders_.emplace(key, shader);
  return shader;
}

id<MTLRenderPipelineState> MetalPipelineCache::RequestPipeline(const PipelineStateDesc& desc,
                                                              const TranslatedShader& vs,
                                                              const TranslatedShader* ps) {
  if (auto it = known_pipelines_.find(desc); it != known_pipelines_.end()) return it->second;
  id<MTLRenderPipelineState> pso = queue_->RequestPipeline(desc, vs, ps);
  if (pso) known_pipelines_.emplace(desc, pso);
  return pso;
}

id<MTLRenderPipelineState> MetalPipelineCache::GetPipeline(const PipelineStateDesc& desc) {
  return queue_->GetPipeline(desc);
}

id<MTLRenderPipelineState> MetalPipelineCache::GetOrWaitPipeline(const PipelineStateDesc& desc,
                                                                const TranslatedShader& vs,
                                                                const TranslatedShader* ps) {
  if (auto it = known_pipelines_.find(desc); it != known_pipelines_.end()) return it->second;
  id<MTLRenderPipelineState> pso = queue_->GetOrWaitPipeline(desc, vs, ps);
  if (pso) known_pipelines_.emplace(desc, pso);
  return pso;
}

id<MTLDepthStencilState> MetalPipelineCache::GetDepthStencilState(
    const DepthStencilStateDesc& desc) {
  if (auto it = dss_cache_.find(desc); it != dss_cache_.end()) return it->second;

  MTLDepthStencilDescriptor* dsd = [[MTLDepthStencilDescriptor alloc] init];
  dsd.depthCompareFunction =
      desc.depth_enable ? ToMTLCompare(desc.depth_compare) : MTLCompareFunctionAlways;
  dsd.depthWriteEnabled = (desc.depth_enable && desc.depth_write) ? YES : NO;

  if (desc.stencil_enable) {
    auto fill_face = [](const StencilFaceDesc& f) {
      MTLStencilDescriptor* st = [[MTLStencilDescriptor alloc] init];
      st.stencilCompareFunction = ToMTLCompare(f.compare);
      st.stencilFailureOperation = ToMTLStencilOp(f.fail_op);
      st.depthFailureOperation = ToMTLStencilOp(f.depth_fail_op);
      st.depthStencilPassOperation = ToMTLStencilOp(f.pass_op);
      st.readMask = f.read_mask;
      st.writeMask = f.write_mask;
      return st;
    };
    dsd.frontFaceStencil = fill_face(desc.front);
    dsd.backFaceStencil = fill_face(desc.back);
  }

  id<MTLDepthStencilState> state = [device_ newDepthStencilStateWithDescriptor:dsd];
  dss_cache_.emplace(desc, state);
  return state;
}

id<MTLRenderPipelineState> MetalPipelineCache::GetPresentPipeline(MTLPixelFormat out_format) {
  uint64_t key = static_cast<uint64_t>(out_format);
  if (auto it = present_psos_.find(key); it != present_psos_.end()) return it->second;

  MTLRenderPipelineDescriptor* pd = [[MTLRenderPipelineDescriptor alloc] init];
  pd.vertexFunction = [util_lib_ newFunctionWithName:@"present_vs"];
  pd.fragmentFunction = [util_lib_ newFunctionWithName:@"present_ps"];
  pd.colorAttachments[0].pixelFormat = out_format;

  NSError* err = nil;
  id<MTLRenderPipelineState> pso = [device_ newRenderPipelineStateWithDescriptor:pd error:&err];
  if (pso) present_psos_.emplace(key, pso);
  return pso;
}

id<MTLRenderPipelineState> MetalPipelineCache::GetPartialClearPipeline(
    const MTLPixelFormat color_formats[4], MTLPixelFormat depth_format,
    MTLPixelFormat stencil_format, uint32_t sample_count, uint8_t color_write_mask) {
  struct ClearKey {
    uint16_t c[4];
    uint16_t d;
    uint16_t s;
    uint8_t samples;
    uint8_t mask;
    uint8_t pad[2];
  } k{};
  for (int i = 0; i < 4; ++i) k.c[i] = static_cast<uint16_t>(color_formats[i]);
  k.d = static_cast<uint16_t>(depth_format);
  k.s = static_cast<uint16_t>(stencil_format);
  k.samples = static_cast<uint8_t>(std::max(sample_count, 1u));
  k.mask = color_write_mask;
  uint64_t h = HashBytes64(&k, sizeof(k));
  if (auto it = clear_psos_.find(h); it != clear_psos_.end()) return it->second;

  MTLRenderPipelineDescriptor* pd = [[MTLRenderPipelineDescriptor alloc] init];
  pd.vertexFunction = [util_lib_ newFunctionWithName:@"clear_vs"];
  pd.fragmentFunction = [util_lib_ newFunctionWithName:@"clear_ps"];
  pd.rasterSampleCount = k.samples;
  for (int i = 0; i < 4; ++i) {
    if (color_formats[i] != MTLPixelFormatInvalid) {
      pd.colorAttachments[i].pixelFormat = color_formats[i];
      pd.colorAttachments[i].writeMask =
          (color_write_mask & (1u << i)) ? MTLColorWriteMaskAll : MTLColorWriteMaskNone;
    }
  }
  pd.depthAttachmentPixelFormat = depth_format;
  pd.stencilAttachmentPixelFormat = stencil_format;

  NSError* err = nil;
  id<MTLRenderPipelineState> pso = [device_ newRenderPipelineStateWithDescriptor:pd error:&err];
  if (pso) clear_psos_.emplace(h, pso);
  return pso;
}

id<MTLDepthStencilState> MetalPipelineCache::GetPartialClearDepthStencil(bool clear_depth,
                                                                         bool clear_stencil) {
  return clear_dss_[(clear_depth ? 1 : 0) | (clear_stencil ? 2 : 0)];
}

}  // namespace pgr4::metal
