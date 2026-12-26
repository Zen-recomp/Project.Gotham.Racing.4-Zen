#import "metal_overlay.h"

#import <Foundation/Foundation.h>

#include <cstdio>

#include "core/overlay_clip.h"

namespace pgr4::metal {
namespace {

using pgr4::gfx::OverlayFrame;
static_assert(sizeof(OverlayFrame::Vertex) == 20);

constexpr const char* kSource = R"msl(
#include <metal_stdlib>
using namespace metal;
struct Vertex { packed_float2 position; packed_float2 uv; uint rgba; };
struct Varying { float4 position [[position]]; float2 uv; float4 color; };
vertex Varying overlay_vs(uint id [[vertex_id]], const device Vertex* vertices [[buffer(0)]],
                          constant float2& display [[buffer(1)]]) {
  const device Vertex& v = vertices[id];
  const float2 at = float2(v.position) / display * 2.0 - 1.0;
  Varying out;
  out.position = float4(at.x, -at.y, 0.0, 1.0);
  out.uv = float2(v.uv);
  out.color = unpack_unorm4x8_to_float(v.rgba);
  return out;
}
fragment float4 overlay_ps(Varying in [[stage_in]], texture2d<float> image [[texture(0)]],
                           sampler smooth [[sampler(0)]]) {
  return in.color * image.sample(smooth, in.uv);
}
)msl";

}  // namespace

void MetalOverlay::ApplyTextures(id<MTLDevice> device, const std::vector<OverlayRef>& frames) {
  device_ = device;
  for (const OverlayRef& frame : frames) {
    if (!frame) continue;
    for (const OverlayFrame::Texture& t : frame->textures) {
      if (t.rgba.empty()) {
        textures_.erase(t.id);
        continue;
      }
      if (!t.width || !t.height || t.rgba.size() < size_t(t.width) * t.height * 4u) continue;
      MTLTextureDescriptor* td =
          [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                             width:t.width
                                                            height:t.height
                                                         mipmapped:NO];
      td.usage = MTLTextureUsageShaderRead;
      td.storageMode = MTLStorageModeShared;
      id<MTLTexture> texture = [device_ newTextureWithDescriptor:td];
      if (!texture) continue;
      [texture replaceRegion:MTLRegionMake2D(0, 0, t.width, t.height)
                 mipmapLevel:0
                   withBytes:t.rgba.data()
                 bytesPerRow:size_t(t.width) * 4u];
      textures_[t.id] = texture;
    }
  }
}

id<MTLRenderPipelineState> MetalOverlay::Pipeline(MTLPixelFormat format) {
  if (auto it = pipelines_.find(uint64_t(format)); it != pipelines_.end()) return it->second;
  if (failed_) return nil;
  NSError* error = nil;
  if (!library_) {
    library_ = [device_ newLibraryWithSource:[NSString stringWithUTF8String:kSource] options:nil error:&error];
    MTLSamplerDescriptor* sd = [[MTLSamplerDescriptor alloc] init];
    sd.minFilter = MTLSamplerMinMagFilterLinear;
    sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    sampler_ = [device_ newSamplerStateWithDescriptor:sd];
  }
  id<MTLRenderPipelineState> pso = nil;
  if (library_) {
    MTLRenderPipelineDescriptor* pd = [[MTLRenderPipelineDescriptor alloc] init];
    pd.vertexFunction = [library_ newFunctionWithName:@"overlay_vs"];
    pd.fragmentFunction = [library_ newFunctionWithName:@"overlay_ps"];
    pd.colorAttachments[0].pixelFormat = format;
    pd.colorAttachments[0].blendingEnabled = YES;
    pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
    pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    pso = [device_ newRenderPipelineStateWithDescriptor:pd error:&error];
  }
  if (!pso) {
    failed_ = true;
    std::fprintf(stderr, "pgr4-metal: the settings menu cannot be drawn: %s\n",
                 error ? error.localizedDescription.UTF8String : "no error text");
    return nil;
  }
  pipelines_.emplace(uint64_t(format), pso);
  return pso;
}

void MetalOverlay::Draw(id<MTLRenderCommandEncoder> enc, const OverlayFrame& frame, MTLPixelFormat format,
                        uint32_t width, uint32_t height) {
  if (!device_ || frame.commands.empty() || frame.vertices.empty() || frame.indices.empty()) return;
  id<MTLRenderPipelineState> pso = Pipeline(format);
  if (!pso) return;
  id<MTLBuffer> vertices = [device_ newBufferWithBytes:frame.vertices.data()
                                                length:frame.vertices.size() * sizeof(OverlayFrame::Vertex)
                                               options:MTLResourceStorageModeShared];
  id<MTLBuffer> indices = [device_ newBufferWithBytes:frame.indices.data()
                                               length:frame.indices.size() * sizeof(uint16_t)
                                              options:MTLResourceStorageModeShared];
  if (!vertices || !indices) return;
  const float display[2] = {frame.display_width, frame.display_height};
  MTLViewport viewport;
  viewport.originX = 0.0;
  viewport.originY = 0.0;
  viewport.width = double(width);
  viewport.height = double(height);
  viewport.znear = 0.0;
  viewport.zfar = 1.0;
  [enc setViewport:viewport];
  [enc setCullMode:MTLCullModeNone];
  [enc setRenderPipelineState:pso];
  [enc setVertexBuffer:vertices offset:0 atIndex:0];
  [enc setVertexBytes:display length:sizeof(display) atIndex:1];
  [enc setFragmentSamplerState:sampler_ atIndex:0];
  uint64_t bound = 0;
  for (const OverlayFrame::Command& c : frame.commands) {
    OverlayScissor s;
    const auto texture = textures_.find(c.texture);
    if (texture == textures_.end() || !c.index_count ||
        uint64_t(c.first_index) + c.index_count > frame.indices.size() ||
        !ClipToScissor(c.clip, frame.display_width, frame.display_height, width, height, s)) {
      continue;
    }
    if (bound != c.texture) {
      [enc setFragmentTexture:texture->second atIndex:0];
      bound = c.texture;
    }
    MTLScissorRect rect;
    rect.x = s.x;
    rect.y = s.y;
    rect.width = s.width;
    rect.height = s.height;
    [enc setScissorRect:rect];
    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                    indexCount:c.index_count
                     indexType:MTLIndexTypeUInt16
                   indexBuffer:indices
             indexBufferOffset:size_t(c.first_index) * sizeof(uint16_t)
                 instanceCount:1
                    baseVertex:NSInteger(c.base_vertex)
                  baseInstance:0];
  }
}

}  // namespace pgr4::metal
