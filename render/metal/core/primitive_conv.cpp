// Portable Xenos primitive topology conversion and index buffer byte-swapping.
// Derived from Xenia / ReXGlue (BSD-3-Clause) and pgr4-native (MIT).
#include "primitive_conv.h"

#include <algorithm>
#include <cstring>

namespace pgr4::metal {

namespace {

using pgr4::gfx::IndexFormat;
using xenos::Endian;
using xenos::PrimitiveType;

inline uint32_t ReadGuestIndex(const uint8_t* data, uint32_t i, IndexFormat fmt, Endian endian) {
  if (fmt == IndexFormat::kNone) {
    return i;
  }
  if (fmt == IndexFormat::k16) {
    uint16_t v = 0;
    std::memcpy(&v, data + size_t(i) * 2u, 2);
    return xenos::GPUSwap16(v, endian);
  }
  uint32_t v = 0;
  std::memcpy(&v, data + size_t(i) * 4u, 4);
  return xenos::GPUSwap32(v, endian);
}

template <typename OutT>
void PushIndex(std::vector<uint8_t>& out, uint32_t v) {
  OutT val = static_cast<OutT>(v);
  size_t pos = out.size();
  out.resize(pos + sizeof(OutT));
  std::memcpy(out.data() + pos, &val, sizeof(OutT));
}

}  // namespace

Endian NormalizeIndexEndian(IndexFormat index_format, Endian endian) {
  if (index_format == IndexFormat::k16) {
    if (endian == Endian::k8in32) return Endian::k8in16;
    if (endian == Endian::k16in32) return Endian::kNone;
  }
  return endian;
}

bool IsPrimitivePolygonal(PrimitiveType prim) {
  switch (prim) {
    case PrimitiveType::kTriangleList:
    case PrimitiveType::kTriangleFan:
    case PrimitiveType::kTriangleStrip:
    case PrimitiveType::kTriangleWithWFlags:
    case PrimitiveType::kRectangleList:
    case PrimitiveType::kQuadList:
    case PrimitiveType::kQuadStrip:
    case PrimitiveType::kPolygon:
      return true;
    default:
      return false;
  }
}

PrimitivePlan PlanPrimitiveDraw(PrimitiveType prim, uint32_t count, IndexFormat index_format,
                                bool reset_enable, uint32_t reset_index) {
  PrimitivePlan plan{};
  if (count == 0) {
    plan.mode = DrawDispatchMode::kSkip;
    return plan;
  }

  const bool indexed = index_format != IndexFormat::kNone;
  const bool in32 = index_format == IndexFormat::k32;
  // Metal always interprets 0xFFFF as strip restart for 16-bit indices. If reset is disabled
  // on a 16-bit indexed strip, or if a non-indexed draw has >= 65535 vertices, widen to 32-bit
  // when converting.
  const bool need_32_for_count = !indexed && count >= 0xFFFFu;

  switch (prim) {
    case PrimitiveType::kTriangleList:
    case PrimitiveType::kTriangleWithWFlags: {
      if (count < 3u) {
        plan.mode = DrawDispatchMode::kSkip;
        return plan;
      }
      plan.mode = DrawDispatchMode::kDirect;
      plan.metal_primitive = MetalPrimitiveKind::kTriangle;
      plan.needs_index_conversion = indexed;
      plan.output_index_32bit = in32;
      plan.output_count = (count / 3u) * 3u;
      return plan;
    }

    case PrimitiveType::kTriangleStrip: {
      if (count < 3u) {
        plan.mode = DrawDispatchMode::kSkip;
        return plan;
      }
      plan.mode = DrawDispatchMode::kDirect;
      plan.metal_primitive = MetalPrimitiveKind::kTriangleStrip;
      plan.needs_index_conversion = indexed;
      // If 16-bit strip has reset disabled, widen to 32-bit so 0xFFFF won't spuriously restart,
      // unless reset_enable is true and reset_index fits in 16 bits.
      if (indexed && !in32) {
        plan.output_index_32bit = !reset_enable || (reset_index > 0xFFFFu);
      } else {
        plan.output_index_32bit = in32;
      }
      plan.output_count = count;
      return plan;
    }

    case PrimitiveType::kLineList: {
      if (count < 2u) {
        plan.mode = DrawDispatchMode::kSkip;
        return plan;
      }
      plan.mode = DrawDispatchMode::kDirect;
      plan.metal_primitive = MetalPrimitiveKind::kLine;
      plan.needs_index_conversion = indexed;
      plan.output_index_32bit = in32;
      plan.output_count = (count / 2u) * 2u;
      return plan;
    }

    case PrimitiveType::kLineStrip: {
      if (count < 2u) {
        plan.mode = DrawDispatchMode::kSkip;
        return plan;
      }
      plan.mode = DrawDispatchMode::kDirect;
      plan.metal_primitive = MetalPrimitiveKind::kLineStrip;
      plan.needs_index_conversion = indexed;
      if (indexed && !in32) {
        plan.output_index_32bit = !reset_enable || (reset_index > 0xFFFFu);
      } else {
        plan.output_index_32bit = in32;
      }
      plan.output_count = count;
      return plan;
    }

    case PrimitiveType::kLineLoop: {
      if (count < 2u) {
        plan.mode = DrawDispatchMode::kSkip;
        return plan;
      }
      plan.mode = DrawDispatchMode::kConvertedIndices;
      plan.metal_primitive = MetalPrimitiveKind::kLineStrip;
      plan.needs_index_conversion = true;
      plan.output_index_32bit = in32 || need_32_for_count || (indexed && !reset_enable);
      plan.output_count = count + 1u;
      return plan;
    }

    case PrimitiveType::kTriangleFan:
    case PrimitiveType::kPolygon: {
      if (count < 3u) {
        plan.mode = DrawDispatchMode::kSkip;
        return plan;
      }
      plan.mode = DrawDispatchMode::kConvertedIndices;
      plan.metal_primitive = MetalPrimitiveKind::kTriangle;
      plan.needs_index_conversion = true;
      plan.output_index_32bit = in32 || need_32_for_count;
      plan.output_count = (count - 2u) * 3u;
      return plan;
    }

    case PrimitiveType::kQuadList: {
      if (count < 4u) {
        plan.mode = DrawDispatchMode::kSkip;
        return plan;
      }
      plan.mode = DrawDispatchMode::kConvertedIndices;
      plan.metal_primitive = MetalPrimitiveKind::kTriangle;
      plan.needs_index_conversion = true;
      plan.output_index_32bit = in32 || need_32_for_count;
      plan.output_count = (count / 4u) * 6u;
      return plan;
    }

    case PrimitiveType::kQuadStrip: {
      if (count < 4u) {
        plan.mode = DrawDispatchMode::kSkip;
        return plan;
      }
      plan.mode = DrawDispatchMode::kConvertedIndices;
      plan.metal_primitive = MetalPrimitiveKind::kTriangle;
      plan.needs_index_conversion = true;
      plan.output_index_32bit = in32 || need_32_for_count;
      plan.output_count = ((count - 2u) / 2u) * 6u;
      return plan;
    }

    case PrimitiveType::kRectangleList: {
      if (indexed) {
        plan.mode = DrawDispatchMode::kUnsupported;
        plan.error = "indexed kRectangleList is not supported";
        return plan;
      }
      uint32_t rects = count / 3u;
      if (rects == 0) {
        plan.mode = DrawDispatchMode::kSkip;
        return plan;
      }
      // Contract (frame_api.h): rect_list emits 4 triangle-strip corners per 3 guest
      // vertices; corner from vertex_id (0..3), source rectangle from instance_id (0..rects-1).
      plan.mode = DrawDispatchMode::kInstancedQuad;
      plan.metal_primitive = MetalPrimitiveKind::kTriangleStrip;
      plan.rect_list = true;
      plan.needs_index_conversion = false;
      plan.output_index_32bit = in32;
      plan.output_count = 4u;
      plan.instance_count = rects;
      return plan;
    }

    case PrimitiveType::kPointList: {
      // Contract (frame_api.h): point_sprite emits 4 triangle-strip corners per point.
      plan.mode = DrawDispatchMode::kInstancedQuad;
      plan.metal_primitive = MetalPrimitiveKind::kTriangleStrip;
      plan.point_sprite = true;
      plan.needs_index_conversion = indexed;
      plan.output_index_32bit = in32;
      plan.output_count = 4u;
      plan.instance_count = count;
      return plan;
    }

    default:
      plan.mode = DrawDispatchMode::kUnsupported;
      plan.error = "unsupported Xenos primitive type";
      return plan;
  }
}

bool ConvertIndexBuffer(const PrimitivePlan& plan, PrimitiveType prim, uint32_t count,
                        IndexFormat index_format, const uint8_t* guest_index_data,
                        size_t guest_index_bytes, Endian index_endian, bool reset_enable,
                        uint32_t reset_index, bool provoking_vertex_last,
                        std::vector<uint8_t>& out_bytes, uint32_t& out_index_count) {
  out_bytes.clear();
  out_index_count = 0;

  if (plan.mode == DrawDispatchMode::kSkip || plan.mode == DrawDispatchMode::kUnsupported) {
    return plan.mode == DrawDispatchMode::kSkip;
  }

  const bool indexed = index_format != IndexFormat::kNone;
  const size_t elem_size = (index_format == IndexFormat::k32) ? 4u : 2u;
  if (indexed) {
    if (!guest_index_data || guest_index_bytes < size_t(count) * elem_size) {
      return false;
    }
  }

  const Endian norm_endian = NormalizeIndexEndian(index_format, index_endian);
  const uint32_t reset_mask = (index_format == IndexFormat::k16) ? 0xFFFFu : 0xFFFFFFu;
  const uint32_t masked_reset = reset_index & reset_mask;
  const uint32_t metal_restart = plan.output_index_32bit ? 0xFFFFFFFFu : 0xFFFFu;

  auto emit = [&](uint32_t idx) {
    if (plan.output_index_32bit) {
      PushIndex<uint32_t>(out_bytes, idx);
    } else {
      PushIndex<uint16_t>(out_bytes, idx);
    }
    ++out_index_count;
  };

  auto read = [&](uint32_t i) -> uint32_t {
    return ReadGuestIndex(guest_index_data, i, index_format, norm_endian);
  };

  auto is_reset = [&](uint32_t v) -> bool {
    return indexed && reset_enable && ((v & reset_mask) == masked_reset);
  };

  // Direct primitives (lists and strips): swap bytes and translate strip restart index if needed.
  if (plan.mode == DrawDispatchMode::kDirect || plan.mode == DrawDispatchMode::kInstancedQuad) {
    const uint32_t copy_count = (plan.mode == DrawDispatchMode::kDirect) ? plan.output_count : count;
    const bool is_strip = (prim == PrimitiveType::kTriangleStrip || prim == PrimitiveType::kLineStrip);
    out_bytes.reserve(size_t(copy_count) * (plan.output_index_32bit ? 4u : 2u));
    for (uint32_t i = 0; i < copy_count; ++i) {
      uint32_t v = read(i);
      if (is_strip && is_reset(v)) {
        v = metal_restart;
      }
      emit(v);
    }
    return true;
  }

  // Converted primitives.
  out_bytes.reserve(size_t(plan.output_count) * (plan.output_index_32bit ? 4u : 2u));

  switch (prim) {
    case PrimitiveType::kTriangleFan:
    case PrimitiveType::kPolygon: {
      // Split on primitive reset; each sub-fan emits (v1, v2, v0) or (v0, v1, v2).
      uint32_t i = 0;
      while (i < count) {
        while (i < count && is_reset(read(i))) ++i;
        if (i + 2u >= count) break;
        const uint32_t v0 = read(i);
        uint32_t prev = read(i + 1u);
        if (is_reset(prev)) {
          i += 2u;
          continue;
        }
        i += 2u;
        while (i < count) {
          const uint32_t cur = read(i++);
          if (is_reset(cur)) break;
          if (provoking_vertex_last) {
            emit(v0);
            emit(prev);
            emit(cur);
          } else {
            // Places v0 last while preserving cyclic winding (matches Xenia / pgr4-native).
            emit(prev);
            emit(cur);
            emit(v0);
          }
          prev = cur;
        }
      }
      return true;
    }

    case PrimitiveType::kQuadList: {
      for (uint32_t i = 0; i + 3u < count; i += 4u) {
        uint32_t v0 = read(i + 0u);
        uint32_t v1 = read(i + 1u);
        uint32_t v2 = read(i + 2u);
        uint32_t v3 = read(i + 3u);
        if (is_reset(v0) || is_reset(v1) || is_reset(v2) || is_reset(v3)) continue;
        // Two triangles preserving orientation: (v0, v1, v2) and (v0, v2, v3).
        emit(v0);
        emit(v1);
        emit(v2);
        emit(v0);
        emit(v2);
        emit(v3);
      }
      return true;
    }

    case PrimitiveType::kQuadStrip: {
      uint32_t i = 0;
      while (i + 3u < count) {
        uint32_t v0 = read(i + 0u);
        uint32_t v1 = read(i + 1u);
        if (is_reset(v0) || is_reset(v1)) {
          i += 1u;
          continue;
        }
        i += 2u;
        while (i + 1u < count) {
          uint32_t v2 = read(i + 0u);
          uint32_t v3 = read(i + 1u);
          if (is_reset(v2) || is_reset(v3)) {
            i += 2u;
            break;
          }
          // Quad strip vertices (v0, v1, v2, v3) form quad (v0, v1, v3, v2):
          // triangles (v0, v1, v3) and (v0, v3, v2).
          emit(v0);
          emit(v1);
          emit(v3);
          emit(v0);
          emit(v3);
          emit(v2);
          v0 = v2;
          v1 = v3;
          i += 2u;
        }
      }
      return true;
    }

    case PrimitiveType::kLineLoop: {
      uint32_t i = 0;
      bool emitted_any_loop = false;
      while (i < count) {
        while (i < count && is_reset(read(i))) ++i;
        if (i + 1u >= count) break;
        const uint32_t first = read(i);
        uint32_t loop_len = 0;
        if (emitted_any_loop) emit(metal_restart);
        emit(first);
        ++loop_len;
        ++i;
        while (i < count) {
          const uint32_t cur = read(i++);
          if (is_reset(cur)) break;
          emit(cur);
          ++loop_len;
        }
        if (loop_len >= 2u) {
          emit(first);
          emitted_any_loop = true;
        }
      }
      return true;
    }

    default:
      return false;
  }
}

}  // namespace pgr4::metal
