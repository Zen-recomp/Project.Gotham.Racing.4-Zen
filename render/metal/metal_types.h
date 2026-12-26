// 1:1 mapping from portable render/metal/core enums to Apple Metal enums (macOS 14+).
#pragma once

#import <Metal/Metal.h>

#include "core/pipeline_state.h"
#include "core/primitive_conv.h"
#include "core/rt_tracker.h"
#include "core/texture_layout.h"

namespace pgr4::metal {

inline MTLPixelFormat ToMTLPixelFormat(MetalPixelFormat f) {
  switch (f) {
    case MetalPixelFormat::kR8Unorm:
      return MTLPixelFormatR8Unorm;
    case MetalPixelFormat::kR8Snorm:
      return MTLPixelFormatR8Snorm;
    case MetalPixelFormat::kR8Uint:
      return MTLPixelFormatR8Uint;
    case MetalPixelFormat::kRG8Unorm:
      return MTLPixelFormatRG8Unorm;
    case MetalPixelFormat::kRG8Snorm:
      return MTLPixelFormatRG8Snorm;
    case MetalPixelFormat::kRG8Uint:
      return MTLPixelFormatRG8Uint;
    case MetalPixelFormat::kB5G6R5Unorm:
      return MTLPixelFormatB5G6R5Unorm;
    case MetalPixelFormat::kA1BGR5Unorm:
      return MTLPixelFormatA1BGR5Unorm;
    case MetalPixelFormat::kABGR4Unorm:
      return MTLPixelFormatABGR4Unorm;
    case MetalPixelFormat::kRGBA8Unorm:
      return MTLPixelFormatRGBA8Unorm;
    case MetalPixelFormat::kRGBA8Snorm:
      return MTLPixelFormatRGBA8Snorm;
    case MetalPixelFormat::kRGBA8Unorm_sRGB:
      return MTLPixelFormatRGBA8Unorm_sRGB;
    case MetalPixelFormat::kRGBA8Uint:
      return MTLPixelFormatRGBA8Uint;
    case MetalPixelFormat::kBGRA8Unorm:
      return MTLPixelFormatBGRA8Unorm;
    case MetalPixelFormat::kRGB10A2Unorm:
      return MTLPixelFormatRGB10A2Unorm;
    case MetalPixelFormat::kRGB10A2Uint:
      return MTLPixelFormatRGB10A2Uint;
    case MetalPixelFormat::kR16Unorm:
      return MTLPixelFormatR16Unorm;
    case MetalPixelFormat::kR16Snorm:
      return MTLPixelFormatR16Snorm;
    case MetalPixelFormat::kR16Float:
      return MTLPixelFormatR16Float;
    case MetalPixelFormat::kR16Uint:
      return MTLPixelFormatR16Uint;
    case MetalPixelFormat::kRG16Unorm:
      return MTLPixelFormatRG16Unorm;
    case MetalPixelFormat::kRG16Snorm:
      return MTLPixelFormatRG16Snorm;
    case MetalPixelFormat::kRG16Float:
      return MTLPixelFormatRG16Float;
    case MetalPixelFormat::kRG16Uint:
      return MTLPixelFormatRG16Uint;
    case MetalPixelFormat::kRGBA16Unorm:
      return MTLPixelFormatRGBA16Unorm;
    case MetalPixelFormat::kRGBA16Snorm:
      return MTLPixelFormatRGBA16Snorm;
    case MetalPixelFormat::kRGBA16Float:
      return MTLPixelFormatRGBA16Float;
    case MetalPixelFormat::kRGBA16Uint:
      return MTLPixelFormatRGBA16Uint;
    case MetalPixelFormat::kR32Float:
      return MTLPixelFormatR32Float;
    case MetalPixelFormat::kR32Uint:
      return MTLPixelFormatR32Uint;
    case MetalPixelFormat::kRG32Float:
      return MTLPixelFormatRG32Float;
    case MetalPixelFormat::kRG32Uint:
      return MTLPixelFormatRG32Uint;
    case MetalPixelFormat::kRGBA32Float:
      return MTLPixelFormatRGBA32Float;
    case MetalPixelFormat::kRGBA32Uint:
      return MTLPixelFormatRGBA32Uint;
    case MetalPixelFormat::kBC1_RGBA:
      return MTLPixelFormatBC1_RGBA;
    case MetalPixelFormat::kBC2_RGBA:
      return MTLPixelFormatBC2_RGBA;
    case MetalPixelFormat::kBC3_RGBA:
      return MTLPixelFormatBC3_RGBA;
    case MetalPixelFormat::kBC4_RUnorm:
      return MTLPixelFormatBC4_RUnorm;
    case MetalPixelFormat::kBC4_RSnorm:
      return MTLPixelFormatBC4_RSnorm;
    case MetalPixelFormat::kBC5_RGUnorm:
      return MTLPixelFormatBC5_RGUnorm;
    case MetalPixelFormat::kBC5_RGSnorm:
      return MTLPixelFormatBC5_RGSnorm;
    case MetalPixelFormat::kDepth32Float_Stencil8:
      return MTLPixelFormatDepth32Float_Stencil8;
    case MetalPixelFormat::kDepth32Float:
      return MTLPixelFormatDepth32Float;
    case MetalPixelFormat::kInvalid:
    default:
      return MTLPixelFormatInvalid;
  }
}

inline MTLTextureSwizzle ToMTLSwizzle(SwizzleChannel c) {
  switch (c) {
    case SwizzleChannel::kRed:
      return MTLTextureSwizzleRed;
    case SwizzleChannel::kGreen:
      return MTLTextureSwizzleGreen;
    case SwizzleChannel::kBlue:
      return MTLTextureSwizzleBlue;
    case SwizzleChannel::kAlpha:
      return MTLTextureSwizzleAlpha;
    case SwizzleChannel::kZero:
      return MTLTextureSwizzleZero;
    case SwizzleChannel::kOne:
    default:
      return MTLTextureSwizzleOne;
  }
}

inline MTLTextureSwizzleChannels ToMTLSwizzleChannels(const Swizzle4& sw) {
  return MTLTextureSwizzleChannelsMake(ToMTLSwizzle(sw.r), ToMTLSwizzle(sw.g), ToMTLSwizzle(sw.b),
                                       ToMTLSwizzle(sw.a));
}

inline MTLBlendFactor ToMTLBlendFactor(MetalBlendFactor f) {
  switch (f) {
    case MetalBlendFactor::kZero:
      return MTLBlendFactorZero;
    case MetalBlendFactor::kOne:
      return MTLBlendFactorOne;
    case MetalBlendFactor::kSrcColor:
      return MTLBlendFactorSourceColor;
    case MetalBlendFactor::kOneMinusSrcColor:
      return MTLBlendFactorOneMinusSourceColor;
    case MetalBlendFactor::kSrcAlpha:
      return MTLBlendFactorSourceAlpha;
    case MetalBlendFactor::kOneMinusSrcAlpha:
      return MTLBlendFactorOneMinusSourceAlpha;
    case MetalBlendFactor::kDstColor:
      return MTLBlendFactorDestinationColor;
    case MetalBlendFactor::kOneMinusDstColor:
      return MTLBlendFactorOneMinusDestinationColor;
    case MetalBlendFactor::kDstAlpha:
      return MTLBlendFactorDestinationAlpha;
    case MetalBlendFactor::kOneMinusDstAlpha:
      return MTLBlendFactorOneMinusDestinationAlpha;
    case MetalBlendFactor::kBlendColor:
      return MTLBlendFactorBlendColor;
    case MetalBlendFactor::kOneMinusBlendColor:
      return MTLBlendFactorOneMinusBlendColor;
    case MetalBlendFactor::kBlendAlpha:
      return MTLBlendFactorBlendAlpha;
    case MetalBlendFactor::kOneMinusBlendAlpha:
      return MTLBlendFactorOneMinusBlendAlpha;
    case MetalBlendFactor::kSrcAlphaSaturated:
      return MTLBlendFactorSourceAlphaSaturated;
    default:
      return MTLBlendFactorOne;
  }
}

inline MTLBlendOperation ToMTLBlendOp(MetalBlendOp op) {
  switch (op) {
    case MetalBlendOp::kSubtract:
      return MTLBlendOperationSubtract;
    case MetalBlendOp::kReverseSubtract:
      return MTLBlendOperationReverseSubtract;
    case MetalBlendOp::kMin:
      return MTLBlendOperationMin;
    case MetalBlendOp::kMax:
      return MTLBlendOperationMax;
    case MetalBlendOp::kAdd:
    default:
      return MTLBlendOperationAdd;
  }
}

inline MTLCompareFunction ToMTLCompare(MetalCompareFunc f) {
  switch (f) {
    case MetalCompareFunc::kNever:
      return MTLCompareFunctionNever;
    case MetalCompareFunc::kLess:
      return MTLCompareFunctionLess;
    case MetalCompareFunc::kEqual:
      return MTLCompareFunctionEqual;
    case MetalCompareFunc::kLessEqual:
      return MTLCompareFunctionLessEqual;
    case MetalCompareFunc::kGreater:
      return MTLCompareFunctionGreater;
    case MetalCompareFunc::kNotEqual:
      return MTLCompareFunctionNotEqual;
    case MetalCompareFunc::kGreaterEqual:
      return MTLCompareFunctionGreaterEqual;
    case MetalCompareFunc::kAlways:
    default:
      return MTLCompareFunctionAlways;
  }
}

inline MTLStencilOperation ToMTLStencilOp(MetalStencilOp op) {
  switch (op) {
    case MetalStencilOp::kZero:
      return MTLStencilOperationZero;
    case MetalStencilOp::kReplace:
      return MTLStencilOperationReplace;
    case MetalStencilOp::kIncrementClamp:
      return MTLStencilOperationIncrementClamp;
    case MetalStencilOp::kDecrementClamp:
      return MTLStencilOperationDecrementClamp;
    case MetalStencilOp::kInvert:
      return MTLStencilOperationInvert;
    case MetalStencilOp::kIncrementWrap:
      return MTLStencilOperationIncrementWrap;
    case MetalStencilOp::kDecrementWrap:
      return MTLStencilOperationDecrementWrap;
    case MetalStencilOp::kKeep:
    default:
      return MTLStencilOperationKeep;
  }
}

inline MTLCullMode ToMTLCullMode(MetalCullMode m) {
  switch (m) {
    case MetalCullMode::kFront:
      return MTLCullModeFront;
    case MetalCullMode::kBack:
      return MTLCullModeBack;
    case MetalCullMode::kNone:
    default:
      return MTLCullModeNone;
  }
}

inline MTLWinding ToMTLWinding(MetalWinding w) {
  return (w == MetalWinding::kClockwise) ? MTLWindingClockwise : MTLWindingCounterClockwise;
}

inline MTLTriangleFillMode ToMTLFillMode(MetalFillMode f) {
  return (f == MetalFillMode::kLines) ? MTLTriangleFillModeLines : MTLTriangleFillModeFill;
}

inline MTLPrimitiveType ToMTLPrimitiveType(MetalPrimitiveKind k) {
  switch (k) {
    case MetalPrimitiveKind::kPoint:
      return MTLPrimitiveTypePoint;
    case MetalPrimitiveKind::kLine:
      return MTLPrimitiveTypeLine;
    case MetalPrimitiveKind::kLineStrip:
      return MTLPrimitiveTypeLineStrip;
    case MetalPrimitiveKind::kTriangleStrip:
      return MTLPrimitiveTypeTriangleStrip;
    case MetalPrimitiveKind::kTriangle:
    default:
      return MTLPrimitiveTypeTriangle;
  }
}

inline MTLSamplerAddressMode ToMTLAddressMode(MetalAddressMode m) {
  switch (m) {
    case MetalAddressMode::kRepeat:
      return MTLSamplerAddressModeRepeat;
    case MetalAddressMode::kMirrorRepeat:
      return MTLSamplerAddressModeMirrorRepeat;
    case MetalAddressMode::kMirrorClampToEdge:
      return MTLSamplerAddressModeMirrorClampToEdge;
    case MetalAddressMode::kClampToBorderColor:
      return MTLSamplerAddressModeClampToBorderColor;
    case MetalAddressMode::kClampToEdge:
    default:
      return MTLSamplerAddressModeClampToEdge;
  }
}

inline MTLSamplerMinMagFilter ToMTLFilter(MetalFilter f) {
  return (f == MetalFilter::kLinear) ? MTLSamplerMinMagFilterLinear
                                     : MTLSamplerMinMagFilterNearest;
}

inline MTLSamplerMipFilter ToMTLMipFilter(MetalMipFilter f) {
  switch (f) {
    case MetalMipFilter::kNearest:
      return MTLSamplerMipFilterNearest;
    case MetalMipFilter::kLinear:
      return MTLSamplerMipFilterLinear;
    case MetalMipFilter::kNotMipmapped:
    default:
      return MTLSamplerMipFilterNotMipmapped;
  }
}

inline MTLSamplerBorderColor ToMTLBorderColor(MetalBorderColor b) {
  switch (b) {
    case MetalBorderColor::kOpaqueWhite:
      return MTLSamplerBorderColorOpaqueWhite;
    case MetalBorderColor::kOpaqueBlack:
      return MTLSamplerBorderColorOpaqueBlack;
    case MetalBorderColor::kTransparentBlack:
    default:
      return MTLSamplerBorderColorTransparentBlack;
  }
}

inline MTLLoadAction ToMTLLoadAction(LoadAction a) {
  switch (a) {
    case LoadAction::kLoad:
      return MTLLoadActionLoad;
    case LoadAction::kClear:
      return MTLLoadActionClear;
    case LoadAction::kDontCare:
    default:
      return MTLLoadActionDontCare;
  }
}

inline MTLStoreAction ToMTLStoreAction(StoreAction a) {
  switch (a) {
    case StoreAction::kStore:
      return MTLStoreActionStore;
    case StoreAction::kMultisampleResolve:
      return MTLStoreActionMultisampleResolve;
    case StoreAction::kStoreAndMultisampleResolve:
      return MTLStoreActionStoreAndMultisampleResolve;
    case StoreAction::kDontCare:
    default:
      return MTLStoreActionDontCare;
  }
}

inline MTLColorWriteMask ToMTLWriteMask(uint8_t mask) {
  MTLColorWriteMask m = MTLColorWriteMaskNone;
  if (mask & 1u) m |= MTLColorWriteMaskRed;
  if (mask & 2u) m |= MTLColorWriteMaskGreen;
  if (mask & 4u) m |= MTLColorWriteMaskBlue;
  if (mask & 8u) m |= MTLColorWriteMaskAlpha;
  return m;
}

}  // namespace pgr4::metal
