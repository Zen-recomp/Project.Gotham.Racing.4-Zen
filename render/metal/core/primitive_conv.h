// Portable Xenos primitive topology conversion and index buffer byte-swapping for Metal.
//
// Primitive conversion rules follow Xenia / ReXGlue PrimitiveProcessor (BSD-3-Clause)
// and pgr4-native DrawRenderer (MIT License).
// Plain C++20, no platform headers.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "../../frame_api.h"
#include "xenos_defs.h"

namespace pgr4::metal {

enum class MetalPrimitiveKind : uint8_t {
  kUnsupported = 0,
  kPoint,
  kLine,
  kLineStrip,
  kTriangle,
  kTriangleStrip,
};

enum class DrawDispatchMode : uint8_t {
  kSkip = 0,
  kUnsupported,
  kDirect,            // draw directly (indexed or non-indexed)
  kConvertedIndices,  // draw indexed using converted host index buffer
  kInstancedQuad,     // draw 4 triangle-strip vertices x instance_count (rect_list / point_sprite)
};

struct PrimitivePlan {
  DrawDispatchMode mode = DrawDispatchMode::kSkip;
  MetalPrimitiveKind metal_primitive = MetalPrimitiveKind::kUnsupported;
  bool rect_list = false;
  bool point_sprite = false;
  bool needs_index_conversion = false;
  bool output_index_32bit = false;
  uint32_t output_count = 0;    // vertex count or max index count
  uint32_t instance_count = 1;  // >1 for rect_list / point_sprite
  const char* error = nullptr;
};

// Plans how a Xenos primitive draw maps to Metal.
// Metal always treats 0xFFFF (16-bit) / 0xFFFFFFFF (32-bit) as strip restart indices.
PrimitivePlan PlanPrimitiveDraw(xenos::PrimitiveType prim, uint32_t count,
                                pgr4::gfx::IndexFormat index_format, bool reset_enable,
                                uint32_t reset_index);

// Normalizes index endianness for 16-bit vs 32-bit index buffers (matches pgr4-native).
xenos::Endian NormalizeIndexEndian(pgr4::gfx::IndexFormat index_format, xenos::Endian endian);

// Returns true if the Xenos primitive type is polygonal (for culling / polygon offset).
bool IsPrimitivePolygonal(xenos::PrimitiveType prim);

// Converts and endian-swaps guest indices (or auto-generates indices when index_format == kNone)
// into a host-endian index buffer (out_bytes, tightly packed uint16_t or uint32_t).
// Returns the exact number of emitted host indices (may be < plan.output_count if primitive reset
// cuts strips/fans/loops). Returns false if guest memory bounds are invalid or mode unsupported.
bool ConvertIndexBuffer(const PrimitivePlan& plan, xenos::PrimitiveType prim, uint32_t count,
                        pgr4::gfx::IndexFormat index_format, const uint8_t* guest_index_data,
                        size_t guest_index_bytes, xenos::Endian index_endian, bool reset_enable,
                        uint32_t reset_index, bool provoking_vertex_last,
                        std::vector<uint8_t>& out_bytes, uint32_t& out_index_count);

}  // namespace pgr4::metal
