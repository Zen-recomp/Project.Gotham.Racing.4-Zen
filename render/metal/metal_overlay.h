// Draws an OverlayFrame (the settings menu) over the finished picture. Encode thread only.
#pragma once

#import <Metal/Metal.h>

#include <memory>
#include <unordered_map>
#include <vector>

#include "../frame_api.h"

namespace pgr4::metal {

using OverlayRef = std::shared_ptr<const pgr4::gfx::OverlayFrame>;

class MetalOverlay {
 public:
  // Textures are made, replaced and deleted here, whether or not the frame is shown. Command buffers
  // in flight keep the ones they use.
  void ApplyTextures(id<MTLDevice> device, const std::vector<OverlayRef>& frames);
  // Inside a render pass with one colour target of this format and size.
  void Draw(id<MTLRenderCommandEncoder> enc, const pgr4::gfx::OverlayFrame& frame, MTLPixelFormat format,
            uint32_t width, uint32_t height);

 private:
  id<MTLRenderPipelineState> Pipeline(MTLPixelFormat format);

  id<MTLDevice> device_ = nil;
  id<MTLLibrary> library_ = nil;
  id<MTLSamplerState> sampler_ = nil;
  bool failed_ = false;
  std::unordered_map<uint64_t, id<MTLRenderPipelineState>> pipelines_;
  std::unordered_map<uint64_t, id<MTLTexture>> textures_;
};

}  // namespace pgr4::metal
