// Standalone macOS offscreen self-test for the Metal backend (Milestone 3).
//
// Exercises CreateMetalBackend() + ReadFrame() with hand-written MSL shaders matching the
// exact render/frame_api.h buffer/texture contract (kBufferSystem..kBufferMemory), and checks
// rendered pixels automatically for:
//   1. Solid triangle (big-endian guest vertex pulling + patched VertexFetch::address)
//   2. Textured tiled RGBA8 quad (TileTexture -> guest RAM -> UntileTexture + kQuadList conv)
//   3. Alpha blend (SrcAlpha / OneMinusSrcAlpha)
//   4. Depth test (near occludes far, farther rejected)
//   5. 4x MSAA resolve (tile-folded MTLStoreActionMultisampleResolve anti-aliased edge)
//   6. 7e3 clamp (negative, NaN, +Inf, overflow clamped cleanly to [0, 31.875] without NaN)
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

#include "../frame_api.h"
#include "core/texture_layout.h"
#include "core/xenos_defs.h"

// ---------------------------------------------------------------- local stub TranslateShader
// Standalone selftest provides hand-written MSL shaders keyed by ucode[0] (shader ID).
namespace pgr4::gfx {

namespace {

constexpr uint32_t kVsPullPosColor = 1;
constexpr uint32_t kPsSolidColor = 2;
constexpr uint32_t kVsPullPosUv = 3;
constexpr uint32_t kPsSampleTex0 = 4;
constexpr uint32_t kPs7e3Stress = 5;

static const char* kMslVsPullPosColor = R"(
#include <metal_stdlib>
using namespace metal;

struct SystemConstants {
  float4 ndc_scale;
  float4 ndc_offset;
  uint vte_flags;
  float alpha_ref;
  float2 point_size;
  float4 color_scale;
  float2 texture_scale;
  float2 point_ndc_per_pixel;
  float4 clip_plane[6];
};

static inline uint swap32(uint v) {
  return ((v & 0xFFu) << 24) | ((v & 0xFF00u) << 8) | ((v >> 8) & 0xFF00u) | (v >> 24);
}

static inline float read_be_f32(device const uchar* mem, uint byte_off) {
  uint raw = uint(mem[byte_off]) | (uint(mem[byte_off + 1]) << 8) |
             (uint(mem[byte_off + 2]) << 16) | (uint(mem[byte_off + 3]) << 24);
  return as_type<float>(swap32(raw));
}

struct VsOut {
  float4 pos [[position]];
  float4 color;
};

vertex VsOut vs_main(uint vid [[vertex_id]],
                     constant SystemConstants& sys [[buffer(0)]],
                     constant float4* vs_c [[buffer(1)]],
                     constant uint* fetch [[buffer(3)]],
                     device const uchar* mem [[buffer(4)]]) {
  // Vertex fetch slot 0: dwords 0..1; address is in dwords at bits 2..31.
  uint base_bytes = (fetch[0] >> 2) << 2;
  uint off = base_bytes + vid * 16u;
  float x = read_be_f32(mem, off + 0u);
  float y = read_be_f32(mem, off + 4u);
  float z = read_be_f32(mem, off + 8u);
  float w = read_be_f32(mem, off + 12u);
  VsOut o;
  o.pos = float4(x * sys.ndc_scale.x + sys.ndc_offset.x * w,
                 y * sys.ndc_scale.y + sys.ndc_offset.y * w,
                 z * sys.ndc_scale.z + sys.ndc_offset.z * w, w);
  o.color = vs_c[0];
  return o;
}
)";

static const char* kMslPsSolidColor = R"(
#include <metal_stdlib>
using namespace metal;

struct VsOut {
  float4 pos [[position]];
  float4 color;
};

fragment float4 ps_main(VsOut in [[stage_in]],
                        constant float4* ps_c [[buffer(1)]]) {
  return in.color * ps_c[0];
}
)";

static const char* kMslVsPullPosUv = R"(
#include <metal_stdlib>
using namespace metal;

struct SystemConstants {
  float4 ndc_scale;
  float4 ndc_offset;
  uint vte_flags;
  float alpha_ref;
  float2 point_size;
  float4 color_scale;
  float2 texture_scale;
  float2 point_ndc_per_pixel;
  float4 clip_plane[6];
};

static inline uint swap32(uint v) {
  return ((v & 0xFFu) << 24) | ((v & 0xFF00u) << 8) | ((v >> 8) & 0xFF00u) | (v >> 24);
}

static inline float read_be_f32(device const uchar* mem, uint byte_off) {
  uint raw = uint(mem[byte_off]) | (uint(mem[byte_off + 1]) << 8) |
             (uint(mem[byte_off + 2]) << 16) | (uint(mem[byte_off + 3]) << 24);
  return as_type<float>(swap32(raw));
}

struct VsOut {
  float4 pos [[position]];
  float2 uv;
};

vertex VsOut vs_main(uint vid [[vertex_id]],
                     constant SystemConstants& sys [[buffer(0)]],
                     constant uint* fetch [[buffer(3)]],
                     device const uchar* mem [[buffer(4)]]) {
  // Vertex fetch slot 3 (dwords 6..7) avoids overlapping texture fetch slot 0 (dwords 0..5).
  uint base_bytes = (fetch[6] >> 2) << 2;
  uint off = base_bytes + vid * 24u;
  float x = read_be_f32(mem, off + 0u);
  float y = read_be_f32(mem, off + 4u);
  float z = read_be_f32(mem, off + 8u);
  float w = read_be_f32(mem, off + 12u);
  float u = read_be_f32(mem, off + 16u);
  float v = read_be_f32(mem, off + 20u);
  VsOut o;
  o.pos = float4(x * sys.ndc_scale.x + sys.ndc_offset.x * w,
                 y * sys.ndc_scale.y + sys.ndc_offset.y * w,
                 z * sys.ndc_scale.z + sys.ndc_offset.z * w, w);
  o.uv = float2(u, v);
  return o;
}
)";

static const char* kMslPsSampleTex0 = R"(
#include <metal_stdlib>
using namespace metal;

struct VsOut {
  float4 pos [[position]];
  float2 uv;
};

fragment float4 ps_main(VsOut in [[stage_in]],
                        texture2d<float> t0 [[texture(0)]],
                        sampler s0 [[sampler(0)]]) {
  return t0.sample(s0, in.uv);
}
)";

// Writes four vertical bands to test 7e3 clamping:
//   band 0 (x < 32): negative (-5.0)       -> clamped to 0
//   band 1 (32..63): NaN (0.0/0.0)         -> clamped to 0 (no NaN poisoning)
//   band 2 (64..95): overflow (+1000.0)    -> clamped to 31.875 (saturates to 1.0 in RGBA8)
//   band 3 (96..127): valid (0.5, 0.25, 0) -> preserved accurately
static const char* kMslPs7e3Stress = R"(
#include <metal_stdlib>
using namespace metal;

struct VsOut {
  float4 pos [[position]];
  float4 color;
};

fragment float4 ps_main(VsOut in [[stage_in]],
                        constant float4* ps_c [[buffer(1)]]) {
  float x = in.pos.x;
  float zero = ps_c[0].w;  // 0.0f at runtime so compiler doesn't fold 0/0
  if (x < 32.0f) return float4(-5.0f, -1.0f, -0.5f, 1.0f);
  if (x < 64.0f) return float4(zero / zero, -1.0f / zero, zero / zero, 1.0f);
  if (x < 96.0f) return float4(1000.0f, 1.0f / zero, 40.0f, 1.0f);
  return float4(0.5f, 0.25f, 0.0f, 1.0f);
}
)";

}  // namespace

ShaderResult TranslateShader(const uint32_t* ucode, uint32_t dwords, const ShaderOptions&) {
  ShaderResult r{};
  if (!ucode || dwords == 0) {
    r.error = "empty ucode";
    return r;
  }
  switch (ucode[0]) {
    case kVsPullPosColor:
      r.ok = true;
      r.msl = kMslVsPullPosColor;
      r.float_constants = 1;
      r.vertex_fetch_slots[0] = 1u;
      return r;
    case kPsSolidColor:
      r.ok = true;
      r.msl = kMslPsSolidColor;
      r.float_constants = 1;
      r.color_exports = 1u;
      return r;
    case kVsPullPosUv:
      r.ok = true;
      r.msl = kMslVsPullPosUv;
      r.vertex_fetch_slots[0] = (1u << 3);
      return r;
    case kPsSampleTex0: {
      r.ok = true;
      r.msl = kMslPsSampleTex0;
      r.color_exports = 1u;
      TextureBinding tb{};
      tb.fetch_slot = 0;
      tb.metal_index = 0;
      tb.kind = TextureKind::k2D;
      r.textures.push_back(tb);
      return r;
    }
    case kPs7e3Stress:
      r.ok = true;
      r.msl = kMslPs7e3Stress;
      r.float_constants = 1;
      r.color_exports = 1u;
      return r;
    default:
      r.error = "unknown selftest shader id";
      return r;
  }
}

}  // namespace pgr4::gfx

// ---------------------------------------------------------------- selftest harness

namespace {

using namespace pgr4::gfx;
using namespace pgr4::metal;
namespace x = pgr4::metal::xenos;

constexpr uint32_t kW = 128;
constexpr uint32_t kH = 128;

struct TestState {
  std::vector<uint32_t> regs;
  std::vector<float> vs_float;
  std::vector<float> ps_float;
  std::vector<uint32_t> bool_loop;
  std::vector<uint32_t> fetch;
  uint64_t ver = 1;

  TestState()
      : regs(x::kRegWindowCount, 0),
        vs_float(256 * 4, 0.0f),
        ps_float(256 * 4, 0.0f),
        bool_loop(40, 0),
        fetch(192, 0) {}

  void SetReg(uint32_t r, uint32_t v) { regs[r - x::kRegWindowBase] = v; }
  void SetRegF(uint32_t r, float f) {
    uint32_t bits = 0;
    std::memcpy(&bits, &f, 4);
    SetReg(r, bits);
  }

  void SetupDefault(uint32_t edram_base, x::ColorRenderTargetFormat fmt,
                    x::MSAASamples msaa = x::MSAASamples::k1X, bool depth_en = false) {
    std::fill(regs.begin(), regs.end(), 0);
    x::RB_MODECONTROL mc{};
    mc.edram_mode = static_cast<uint32_t>(x::EDRAMMode::kColorDepth);
    SetReg(x::reg_idx::kRB_MODECONTROL, mc.value);

    x::RB_SURFACE_INFO si{};
    si.surface_pitch = kW;
    si.msaa_samples = static_cast<uint32_t>(msaa);
    SetReg(x::reg_idx::kRB_SURFACE_INFO, si.value);

    x::RB_COLOR_INFO ci{};
    ci.color_base = edram_base;
    ci.color_format = static_cast<uint32_t>(fmt);
    SetReg(x::reg_idx::kRB_COLOR_INFO, ci.value);

    SetReg(x::reg_idx::kRB_COLOR_MASK, 0xFu);
    SetReg(x::reg_idx::kRB_BLENDCONTROL0, 0x00010001u);  // one, zero, add: no blending

    if (depth_en) {
      x::RB_DEPTH_INFO di{};
      di.depth_base = 512;
      di.depth_format = static_cast<uint32_t>(x::DepthRenderTargetFormat::kD24S8);
      SetReg(x::reg_idx::kRB_DEPTH_INFO, di.value);
      x::RB_DEPTHCONTROL dc{};
      dc.z_enable = 1;
      dc.z_write_enable = 1;
      dc.zfunc = static_cast<uint32_t>(x::CompareFunction::kLess);
      SetReg(x::reg_idx::kRB_DEPTHCONTROL, dc.value);
    }

    // Identity viewport [0..kW, 0..kH], z [0..1].
    x::PA_CL_VTE_CNTL vte{};
    vte.vport_x_scale_ena = 1;
    vte.vport_x_offset_ena = 1;
    vte.vport_y_scale_ena = 1;
    vte.vport_y_offset_ena = 1;
    vte.vport_z_scale_ena = 1;
    vte.vport_z_offset_ena = 1;
    SetReg(x::reg_idx::kPA_CL_VTE_CNTL, vte.value);
    SetRegF(x::reg_idx::kPA_CL_VPORT_XSCALE, float(kW) * 0.5f);
    SetRegF(x::reg_idx::kPA_CL_VPORT_XOFFSET, float(kW) * 0.5f);
    SetRegF(x::reg_idx::kPA_CL_VPORT_YSCALE, -float(kH) * 0.5f);
    SetRegF(x::reg_idx::kPA_CL_VPORT_YOFFSET, float(kH) * 0.5f);
    SetRegF(x::reg_idx::kPA_CL_VPORT_ZSCALE, 1.0f);
    SetRegF(x::reg_idx::kPA_CL_VPORT_ZOFFSET, 0.0f);

    x::PA_SC_WINDOW_SCISSOR_BR sbr{};
    sbr.br_x = kW;
    sbr.br_y = kH;
    SetReg(x::reg_idx::kPA_SC_WINDOW_SCISSOR_BR, sbr.value);
    x::PA_SC_SCREEN_SCISSOR_BR scbr{};
    scbr.br_x = kW;
    scbr.br_y = kH;
    SetReg(x::reg_idx::kPA_SC_SCREEN_SCISSOR_BR, scbr.value);

    // Default vs_c[0] = white, ps_c[0] = white.
    SetFloat4(vs_float, 0, 1, 1, 1, 1);
    SetFloat4(ps_float, 0, 1, 1, 1, 1);
  }

  static void SetFloat4(std::vector<float>& buf, uint32_t idx, float x, float y, float z, float w) {
    buf[idx * 4 + 0] = x;
    buf[idx * 4 + 1] = y;
    buf[idx * 4 + 2] = z;
    buf[idx * 4 + 3] = w;
  }

  void SetVertexFetch0(uint32_t byte_addr, uint32_t byte_size) {
    x::VertexFetch vf{};
    vf.type = static_cast<uint32_t>(x::FetchConstantType::kVertex);
    vf.address = byte_addr >> 2;
    vf.size = byte_size >> 2;
    std::memcpy(fetch.data(), &vf, sizeof(vf));
  }

  GuestState MakeGuestState() {
    GuestState gs{};
    gs.regs = {regs.data(), ++ver};
    gs.vs_float = {reinterpret_cast<const uint32_t*>(vs_float.data()), ++ver};
    gs.ps_float = {reinterpret_cast<const uint32_t*>(ps_float.data()), ++ver};
    gs.bool_loop = {bool_loop.data(), ++ver};
    gs.fetch = {fetch.data(), ++ver};
    return gs;
  }
};

void WriteBeFloats(uint8_t* phys, uint32_t addr, const std::vector<float>& vals) {
  for (size_t i = 0; i < vals.size(); ++i) {
    uint32_t u = 0;
    std::memcpy(&u, &vals[i], 4);
    uint32_t be = x::GPUSwap32(u, x::Endian::k8in32);
    std::memcpy(phys + addr + i * 4u, &be, 4);
  }
}

void MakeTextureFetch2D(uint32_t out[6], uint32_t base_addr, uint32_t w, uint32_t h,
                        x::TextureFormat fmt, bool tiled,
                        x::Endian endian = x::Endian::kNone) {
  x::TextureFetch tf{};
  tf.type = static_cast<uint32_t>(x::FetchConstantType::kTexture);
  tf.dimension = static_cast<uint32_t>(x::DataDimension::k2DOrStacked);
  tf.format = static_cast<uint32_t>(fmt);
  tf.tiled = tiled ? 1u : 0u;
  tf.endianness = static_cast<uint32_t>(endian);
  tf.base_address = base_addr >> 12;
  tf.size_2d.width = w - 1u;
  tf.size_2d.height = h - 1u;
  tf.pitch = ((w + 31u) & ~31u) >> 5;
  // Identity swizzle: R=0, G=1, B=2, A=3.
  tf.swizzle = (0u << 0) | (1u << 3) | (2u << 6) | (3u << 9);
  tf.mag_filter = static_cast<uint32_t>(x::TextureFilter::kPoint);
  tf.min_filter = static_cast<uint32_t>(x::TextureFilter::kPoint);
  tf.mip_filter = static_cast<uint32_t>(x::TextureFilter::kBaseMap);
  std::memcpy(out, &tf, sizeof(tf));
}

bool Near(uint8_t actual, int expected, int tol = 4) {
  return std::abs(int(actual) - expected) <= tol;
}

const uint8_t* PixelAt(const std::vector<uint8_t>& rgba, uint32_t w, uint32_t x_pos,
                       uint32_t y_pos) {
  return &rgba[(size_t(y_pos) * w + x_pos) * 4u];
}

void ResolveAndSwap(IBackend& backend, TestState& st, uint32_t dest_addr,
                    x::TextureFormat dst_fmt = x::TextureFormat::k_8_8_8_8,
                    x::CopySampleSelect sample_sel = x::CopySampleSelect::k0) {
  ResolveCall rc{};
  rc.state = st.MakeGuestState();
  rc.source = 0;
  rc.sample_select = static_cast<uint32_t>(sample_sel);
  rc.width = kW;
  rc.height = kH;
  rc.dest_base = dest_addr;
  MakeTextureFetch2D(rc.dest_fetch, dest_addr, kW, kH, dst_fmt, false);
  backend.Resolve(rc);

  SwapCall sc{};
  MakeTextureFetch2D(sc.front_fetch, dest_addr, kW, kH, dst_fmt, false);
  sc.width = kW;
  sc.height = kH;
  backend.Swap(sc);
}

}  // namespace

int main() {
  std::vector<uint8_t> guest_ram(8ull << 20, 0);  // 8 MB guest physical memory for selftest

  BackendConfig cfg{};
  cfg.metal_layer = nullptr;  // offscreen mode (sync pipeline compile + ReadFrame)
  cfg.memory.physical = guest_ram.data();
  cfg.memory.size = guest_ram.size();
  cfg.render_width = kW;
  cfg.render_height = kH;

  auto backend = CreateMetalBackend();
  if (!backend || !backend->Init(cfg)) {
    std::fprintf(stderr, "FAIL: CreateMetalBackend()->Init() failed\n");
    return 1;
  }

  const uint32_t vs_pos_col = 1, ps_solid = 2, vs_pos_uv = 3, ps_tex0 = 4, ps_7e3 = 5;
  int failures = 0;
  std::vector<uint8_t> rgba;
  uint32_t rw = 0, rh = 0;
  TestState st;

  auto check_scene = [&](const char* name, bool ok, const char* detail = "") {
    BackendStats stats = backend->Stats();
    bool no_skips = (stats.skipped_draws == 0);
    if (ok && no_skips) {
      std::printf("PASS: %s (passes=%u draws=%u gpu=%.2f ms)\n", name, stats.passes, stats.draws,
                  stats.gpu_ms);
    } else {
      std::printf("FAIL: %s (ok=%d skipped=%u) %s\n", name, int(ok), stats.skipped_draws, detail);
      ++failures;
    }
  };

  // ---- Test 1: Solid red triangle over dark-blue clear ----
  {
    st.SetupDefault(0, x::ColorRenderTargetFormat::k_8_8_8_8);
    WriteBeFloats(guest_ram.data(), 0x1000, {
        0.0f, 0.7f, 0.5f, 1.0f,
        -0.7f, -0.7f, 0.5f, 1.0f,
        0.7f, -0.7f, 0.5f, 1.0f,
    });
    st.SetVertexFetch0(0x1000, 3 * 16);
    TestState::SetFloat4(st.vs_float, 0, 1.0f, 0.0f, 0.0f, 1.0f);

    ClearCall clr{};
    clr.state = st.MakeGuestState();
    clr.color_mask = 1u;
    clr.rgba[0] = 0.0f;
    clr.rgba[1] = 0.0f;
    clr.rgba[2] = 0.5f;
    clr.rgba[3] = 1.0f;
    backend->Clear(clr);

    DrawCall dc{};
    dc.state = st.MakeGuestState();
    dc.vs = {101, &vs_pos_col, 1};
    dc.ps = {201, &ps_solid, 1};
    dc.primitive = static_cast<uint32_t>(x::PrimitiveType::kTriangleList);
    dc.count = 3;
    backend->Draw(dc);

    ResolveAndSwap(*backend, st, 0x100000);
    bool ok = backend->ReadFrame(rgba, rw, rh) && rw == kW && rh == kH;
    const uint8_t* center = PixelAt(rgba, rw, kW / 2, kH / 2);
    const uint8_t* corner = PixelAt(rgba, rw, 2, 2);
    ok = ok && Near(center[0], 255) && Near(center[1], 0) && Near(center[2], 0) &&
         Near(corner[0], 0) && Near(corner[1], 0) && Near(corner[2], 128);
    check_scene("1. Solid triangle", ok);
  }

  // ---- Test 2: Textured tiled 32x32 RGBA8 checkerboard via kQuadList ----
  {
    st.SetupDefault(0, x::ColorRenderTargetFormat::k_8_8_8_8);
    // Build a 32x32 linear 2x2 quadrant texture (TL=red, TR=green, BL=blue, BR=yellow) and tile it.
    constexpr uint32_t tw = 32, th = 32;
    std::vector<uint8_t> linear(tw * th * 4u);
    for (uint32_t y = 0; y < th; ++y) {
      for (uint32_t x0 = 0; x0 < tw; ++x0) {
        uint8_t* p = &linear[(y * tw + x0) * 4u];
        bool right = x0 >= 16, bot = y >= 16;
        p[0] = (!right && !bot) || (right && bot) ? 255 : 0;
        p[1] = (right && !bot) || (right && bot) ? 255 : 0;
        p[2] = (!right && bot) ? 255 : 0;
        p[3] = 255;
      }
    }
    constexpr uint32_t tex_addr = 0x200000;
    uint32_t tex_fetch[6]{};
    MakeTextureFetch2D(tex_fetch, tex_addr, tw, th, x::TextureFormat::k_8_8_8_8, true);
    TextureKey tkey{};
    TextureKeyFromFetch(tex_fetch, &tkey);
    GuestTextureLayout tlayout = GetGuestLayout(tkey);
    std::vector<HostSubresource> subs;
    GetHostFootprints(tkey, 1, 1, &subs);
    uint32_t base_bytes = 0, mip_bytes = 0;
    GetGuestExtents(tkey, tlayout, &base_bytes, &mip_bytes);
    TileTexture(tkey, tlayout, subs, linear.data(), guest_ram.data() + tex_addr, base_bytes,
                nullptr, 0);

    WriteBeFloats(guest_ram.data(), 0x2000, {
        -1.0f,  1.0f, 0.5f, 1.0f, 0.0f, 0.0f,
         1.0f,  1.0f, 0.5f, 1.0f, 1.0f, 0.0f,
         1.0f, -1.0f, 0.5f, 1.0f, 1.0f, 1.0f,
        -1.0f, -1.0f, 0.5f, 1.0f, 0.0f, 1.0f,
    });
    std::memcpy(st.fetch.data(), tex_fetch, sizeof(tex_fetch));
    // Vertex fetch slot 3 (dwords 6..7) — does not overlap texture slot 0 (dwords 0..5).
    x::VertexFetch vf3{};
    vf3.type = static_cast<uint32_t>(x::FetchConstantType::kVertex);
    vf3.address = 0x2000 >> 2;
    vf3.size = (4 * 24) >> 2;
    std::memcpy(st.fetch.data() + 6, &vf3, sizeof(vf3));

    ClearCall clr{};
    clr.state = st.MakeGuestState();
    clr.color_mask = 1u;
    backend->Clear(clr);

    DrawCall dc{};
    dc.state = st.MakeGuestState();
    dc.vs = {102, &vs_pos_uv, 1};
    dc.ps = {202, &ps_tex0, 1};
    dc.primitive = static_cast<uint32_t>(x::PrimitiveType::kQuadList);
    dc.count = 4;
    backend->Draw(dc);

    ResolveAndSwap(*backend, st, 0x100000);
    bool ok = backend->ReadFrame(rgba, rw, rh);
    const uint8_t* tl = PixelAt(rgba, rw, 32, 32);
    const uint8_t* tr = PixelAt(rgba, rw, 96, 32);
    const uint8_t* bl = PixelAt(rgba, rw, 32, 96);
    const uint8_t* br = PixelAt(rgba, rw, 96, 96);
    ok = ok && Near(tl[0], 255) && Near(tl[1], 0) && Near(tl[2], 0) &&
         Near(tr[0], 0) && Near(tr[1], 255) && Near(tr[2], 0) &&
         Near(bl[0], 0) && Near(bl[1], 0) && Near(bl[2], 255) &&
         Near(br[0], 255) && Near(br[1], 255) && Near(br[2], 0);
    check_scene("2. Textured tiled quad (kQuadList + Untile)", ok);
  }

  // ---- Test 3: Alpha blend (0.5 green over red -> 128, 128, 0) ----
  {
    st.SetupDefault(0, x::ColorRenderTargetFormat::k_8_8_8_8);
    WriteBeFloats(guest_ram.data(), 0x3000, {
        -1.0f,  1.0f, 0.5f, 1.0f,
         1.0f,  1.0f, 0.5f, 1.0f,
         1.0f, -1.0f, 0.5f, 1.0f,
        -1.0f, -1.0f, 0.5f, 1.0f,
    });
    st.SetVertexFetch0(0x3000, 4 * 16);

    ClearCall clr{};
    clr.state = st.MakeGuestState();
    clr.color_mask = 1u;
    clr.rgba[0] = 1.0f;
    clr.rgba[3] = 1.0f;
    backend->Clear(clr);

    x::RB_BLENDCONTROL bc{};
    bc.color_srcblend = static_cast<uint32_t>(x::BlendFactor::kSrcAlpha);
    bc.color_destblend = static_cast<uint32_t>(x::BlendFactor::kOneMinusSrcAlpha);
    bc.color_comb_fcn = static_cast<uint32_t>(x::BlendOp::kAdd);
    bc.alpha_srcblend = static_cast<uint32_t>(x::BlendFactor::kOne);
    bc.alpha_destblend = static_cast<uint32_t>(x::BlendFactor::kZero);
    bc.alpha_comb_fcn = static_cast<uint32_t>(x::BlendOp::kAdd);
    st.SetReg(x::reg_idx::kRB_BLENDCONTROL0, bc.value);
    TestState::SetFloat4(st.vs_float, 0, 0.0f, 1.0f, 0.0f, 0.5f);

    DrawCall dc{};
    dc.state = st.MakeGuestState();
    dc.vs = {101, &vs_pos_col, 1};
    dc.ps = {201, &ps_solid, 1};
    dc.primitive = static_cast<uint32_t>(x::PrimitiveType::kQuadList);
    dc.count = 4;
    backend->Draw(dc);

    ResolveAndSwap(*backend, st, 0x100000);
    bool ok = backend->ReadFrame(rgba, rw, rh);
    const uint8_t* p = PixelAt(rgba, rw, kW / 2, kH / 2);
    ok = ok && Near(p[0], 128, 6) && Near(p[1], 128, 6) && Near(p[2], 0, 4);
    check_scene("3. Alpha blend (SrcAlpha/InvSrcAlpha)", ok);
  }

  // ---- Test 4: Depth test (far red, near blue wins, farther green rejected) ----
  {
    st.SetupDefault(0, x::ColorRenderTargetFormat::k_8_8_8_8, x::MSAASamples::k1X, true);

    ClearCall clr{};
    clr.state = st.MakeGuestState();
    clr.color_mask = 1u;
    clr.depth = true;
    clr.depth_value = 1.0f;
    backend->Clear(clr);

    auto draw_quad_z = [&](uint32_t addr, float z, float r, float g, float b) {
      WriteBeFloats(guest_ram.data(), addr, {
          -1.0f,  1.0f, z, 1.0f,
           1.0f,  1.0f, z, 1.0f,
           1.0f, -1.0f, z, 1.0f,
          -1.0f, -1.0f, z, 1.0f,
      });
      st.SetVertexFetch0(addr, 4 * 16);
      TestState::SetFloat4(st.vs_float, 0, r, g, b, 1.0f);
      DrawCall dc{};
      dc.state = st.MakeGuestState();
      dc.vs = {101, &vs_pos_col, 1};
      dc.ps = {201, &ps_solid, 1};
      dc.primitive = static_cast<uint32_t>(x::PrimitiveType::kQuadList);
      dc.count = 4;
      backend->Draw(dc);
    };

    draw_quad_z(0x4000, 0.8f, 1.0f, 0.0f, 0.0f);  // far red
    draw_quad_z(0x4100, 0.2f, 0.0f, 0.0f, 1.0f);  // near blue (wins)
    draw_quad_z(0x4200, 0.9f, 0.0f, 1.0f, 0.0f);  // farther green (rejected)

    ResolveAndSwap(*backend, st, 0x100000);
    bool ok = backend->ReadFrame(rgba, rw, rh);
    const uint8_t* p = PixelAt(rgba, rw, kW / 2, kH / 2);
    ok = ok && Near(p[0], 0) && Near(p[1], 0) && Near(p[2], 255);
    check_scene("4. Depth test (near occludes far)", ok);
  }

  // ---- Test 5: 4x MSAA tile-folded resolve (intermediate edge coverage) ----
  {
    st.SetupDefault(256, x::ColorRenderTargetFormat::k_8_8_8_8, x::MSAASamples::k4X);
    WriteBeFloats(guest_ram.data(), 0x5000, {
        -0.8f,  0.9f, 0.5f, 1.0f,
        -0.8f, -0.9f, 0.5f, 1.0f,
         0.7f, -0.4f, 0.5f, 1.0f,
    });
    st.SetVertexFetch0(0x5000, 3 * 16);
    TestState::SetFloat4(st.vs_float, 0, 1.0f, 1.0f, 1.0f, 1.0f);

    ClearCall clr{};
    clr.state = st.MakeGuestState();
    clr.color_mask = 1u;
    clr.rgba[3] = 1.0f;
    backend->Clear(clr);

    DrawCall dc{};
    dc.state = st.MakeGuestState();
    dc.vs = {101, &vs_pos_col, 1};
    dc.ps = {201, &ps_solid, 1};
    dc.primitive = static_cast<uint32_t>(x::PrimitiveType::kTriangleList);
    dc.count = 3;
    backend->Draw(dc);

    ResolveAndSwap(*backend, st, 0x120000, x::TextureFormat::k_8_8_8_8,
                   x::CopySampleSelect::k0123);
    bool ok = backend->ReadFrame(rgba, rw, rh);
    int aa_pixels = 0, white_pixels = 0, black_pixels = 0;
    for (uint32_t y = 0; y < rh; ++y) {
      for (uint32_t x0 = 0; x0 < rw; ++x0) {
        uint8_t r = PixelAt(rgba, rw, x0, y)[0];
        if (r == 255) ++white_pixels;
        else if (r == 0) ++black_pixels;
        else ++aa_pixels;
      }
    }
    ok = ok && white_pixels > 500 && black_pixels > 500 && aa_pixels > 10;
    check_scene("5. 4x MSAA resolve (anti-aliased edge)", ok);
  }

  // ---- Test 6: 7e3 clamp (negative, NaN, overflow -> [0, 31.875], valid preserved) ----
  {
    st.SetupDefault(512, x::ColorRenderTargetFormat::k_2_10_10_10_FLOAT);
    WriteBeFloats(guest_ram.data(), 0x6000, {
        -1.0f,  1.0f, 0.5f, 1.0f,
         1.0f,  1.0f, 0.5f, 1.0f,
         1.0f, -1.0f, 0.5f, 1.0f,
        -1.0f, -1.0f, 0.5f, 1.0f,
    });
    st.SetVertexFetch0(0x6000, 4 * 16);
    TestState::SetFloat4(st.ps_float, 0, 1.0f, 1.0f, 1.0f, 0.0f);  // w = 0.0 for NaN gen

    ClearCall clr{};
    clr.state = st.MakeGuestState();
    clr.color_mask = 1u;
    backend->Clear(clr);

    DrawCall dc{};
    dc.state = st.MakeGuestState();
    dc.vs = {101, &vs_pos_col, 1};
    dc.ps = {205, &ps_7e3, 1};
    dc.primitive = static_cast<uint32_t>(x::PrimitiveType::kQuadList);
    dc.count = 4;
    backend->Draw(dc);

    ResolveAndSwap(*backend, st, 0x140000, x::TextureFormat::k_8_8_8_8, x::CopySampleSelect::k0);
    bool ok = backend->ReadFrame(rgba, rw, rh);
    const uint8_t* neg = PixelAt(rgba, rw, 16, 64);
    const uint8_t* nan_px = PixelAt(rgba, rw, 48, 64);
    const uint8_t* ovf = PixelAt(rgba, rw, 80, 64);
    const uint8_t* val = PixelAt(rgba, rw, 112, 64);
    ok = ok && Near(neg[0], 0) && Near(neg[1], 0) && Near(neg[2], 0) &&
         Near(nan_px[0], 0) && Near(nan_px[1], 0) && Near(nan_px[2], 0) &&
         Near(ovf[0], 255) && Near(ovf[1], 255) && Near(ovf[2], 255) &&
         Near(val[0], 128, 6) && Near(val[1], 64, 6) && Near(val[2], 0);
    check_scene("6. 7e3 clamp (neg/NaN->0, overflow->max, valid preserved)", ok);
  }

  // ---- Test 7: the settings menu's overlay: blending, clip, display units, texture kept and deleted ----
  {
    st.SetupDefault(0, x::ColorRenderTargetFormat::k_8_8_8_8);
    auto frame = [&](std::shared_ptr<const OverlayFrame> overlay) {
      ClearCall clr{};
      clr.state = st.MakeGuestState();
      clr.color_mask = 1u;
      clr.rgba[2] = clr.rgba[3] = 1.0f;  // blue
      backend->Clear(clr);
      backend->SetOverlay(std::move(overlay));
      ResolveAndSwap(*backend, st, 0x150000);
      return backend->ReadFrame(rgba, rw, rh);
    };
    // Half-transparent red over the whole picture, clipped to the left half. Units: half pixels.
    OverlayFrame menu;
    menu.display_width = kW / 2.0f;
    menu.display_height = kH / 2.0f;
    const uint32_t red = 0x800000FFu;
    menu.vertices = {{0, 0, 0, 0, red},
                     {menu.display_width, 0, 1, 0, red},
                     {menu.display_width, menu.display_height, 1, 1, red},
                     {0, menu.display_height, 0, 1, red}};
    menu.indices = {0, 1, 2, 0, 2, 3};
    menu.commands = {{77, 0, 6, 0, {0, 0, menu.display_width / 2, menu.display_height}}};
    auto second = std::make_shared<OverlayFrame>(menu);  // relies on the texture of the frame before
    menu.textures = {{77, 1, 1, {255, 255, 255, 255}}};
    auto left_red = [&] {
      const uint8_t* l = PixelAt(rgba, rw, kW / 4, kH / 2);
      const uint8_t* r = PixelAt(rgba, rw, kW * 3 / 4, kH / 2);
      return Near(l[0], 128) && Near(l[2], 127) && Near(r[0], 0) && Near(r[2], 255);
    };
    bool ok = frame(std::make_shared<OverlayFrame>(menu)) && left_red();
    ok = frame(second) && left_red() && ok;
    ok = frame(nullptr) && Near(PixelAt(rgba, rw, kW / 4, kH / 2)[0], 0) && ok;
    auto gone = std::make_shared<OverlayFrame>(*second);
    gone->textures = {{77, 0, 0, {}}};
    ok = frame(gone) && Near(PixelAt(rgba, rw, kW / 4, kH / 2)[0], 0) && ok;
    check_scene("7. Overlay (blend, clip, texture kept and deleted)", ok);
  }

  std::printf("\nSelftest summary: %s (%d failures)\n", failures == 0 ? "ALL PASSED" : "FAILED",
              failures);
  return failures == 0 ? 0 : 1;
}
