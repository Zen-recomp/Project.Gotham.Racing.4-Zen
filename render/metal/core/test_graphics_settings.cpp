// Portable unit tests and 1,000-switch settings stress test for Round 5 (GraphicsSettings).
// Covers:
//   1. SanitizeGraphicsSettings, ShouldScaleSurface, ScaleExtent, ScaleEdge, MSAA & MetalFX rules
//   2. DecodeSamplerFromFetch anisotropy override (linear mipmapped 2D only)
//   3. PipelineQueue background MSAA cloning from listed 2x pipelines + stale pipeline pruning
//   4. 1,000 random GraphicsSettings switches across random menu/race frames on a 2-thread
//      FrameQueue, proving alive surfaces, resolved images, and pipelines equal a fresh start.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <vector>

#include "frame_queue.h"
#include "graphics_settings.h"
#include "pipeline_queue.h"
#include "pipeline_state.h"
#include "resolved_registry.h"
#include "rt_tracker.h"
#include "screen.h"

namespace {

using namespace pgr4::metal;
using pgr4::gfx::ClearCall;
using pgr4::gfx::DrawCall;
using pgr4::gfx::GraphicsSettings;
using pgr4::gfx::IndexFormat;
using pgr4::gfx::ResolveCall;
using pgr4::gfx::ShaderOptions;
using pgr4::gfx::ShaderRef;
using pgr4::gfx::ShaderResult;
using pgr4::gfx::ShaderStage;
namespace ri = xenos::reg_idx;

int g_checks = 0;
int g_fails = 0;

#define CHECK(cond)                                                              \
  do {                                                                           \
    ++g_checks;                                                                  \
    if (!(cond)) {                                                               \
      std::fprintf(stderr, "FAILED line %d: %s\n", __LINE__, #cond);             \
      ++g_fails;                                                                 \
    }                                                                            \
  } while (0)

uint32_t FloatBits(float f) {
  uint32_t u = 0;
  std::memcpy(&u, &f, 4);
  return u;
}

void InitRegs(std::vector<uint32_t>& r, uint32_t pitch, uint32_t samples, uint32_t color_base,
              xenos::ColorRenderTargetFormat cfmt, uint32_t depth_base, uint32_t w, uint32_t h,
              uint32_t color_mask = 0xFu, bool depth_en = true) {
  r.assign(0x1000, 0);
  auto set = [&](uint32_t idx, uint32_t val) { r[idx - 0x2000u] = val; };
  uint32_t msaa_bits = (samples == 4u) ? 2u : (samples == 2u ? 1u : 0u);
  set(ri::kRB_SURFACE_INFO, (pitch & 0x3FFFu) | (msaa_bits << 16));
  set(ri::kRB_COLOR_INFO, (color_base & 0xFFFu) | (static_cast<uint32_t>(cfmt) << 16));
  set(ri::kRB_DEPTH_INFO, (depth_base & 0xFFFu) | (1u << 16));  // D24FS8
  set(ri::kRB_MODECONTROL, 4u);                                 // kColorDepth
  set(ri::kRB_COLOR_MASK, color_mask);
  set(ri::kRB_DEPTHCONTROL, depth_en ? ((1u << 1) | (1u << 2) | (1u << 4)) : 0u);
  set(ri::kPA_CL_VTE_CNTL, 0x3Fu);
  set(ri::kPA_CL_VPORT_XSCALE, FloatBits(float(w) * 0.5f));
  set(ri::kPA_CL_VPORT_XOFFSET, FloatBits(float(w) * 0.5f));
  set(ri::kPA_CL_VPORT_YSCALE, FloatBits(-float(h) * 0.5f));
  set(ri::kPA_CL_VPORT_YOFFSET, FloatBits(float(h) * 0.5f));
  set(ri::kPA_SC_WINDOW_SCISSOR_TL, 0u);
  set(ri::kPA_SC_WINDOW_SCISSOR_BR, (w & 0x7FFFu) | ((h & 0x7FFFu) << 16));
  set(ri::kPA_SC_SCREEN_SCISSOR_TL, 0u);
  set(ri::kPA_SC_SCREEN_SCISSOR_BR, (w & 0x7FFFu) | ((h & 0x7FFFu) << 16));
}

void MakeDestFetch(uint32_t out[6], uint32_t phys_addr, uint32_t w, uint32_t h,
                   xenos::TextureFormat fmt,
                   xenos::DataDimension dim = xenos::DataDimension::k2DOrStacked) {
  std::memset(out, 0, 24);
  xenos::TextureFetch tf{};
  tf.type = static_cast<uint32_t>(xenos::FetchConstantType::kTexture);
  tf.tiled = 1;
  tf.format = static_cast<uint32_t>(fmt);
  tf.base_address = (phys_addr >> 12) & 0xFFFFFu;
  tf.dimension = static_cast<uint32_t>(dim);
  tf.size_2d.width = w > 0 ? w - 1u : 0u;
  tf.size_2d.height = h > 0 ? h - 1u : 0u;
  tf.swizzle = (0u) | (1u << 3) | (2u << 6) | (3u << 9);
  std::memcpy(out, &tf, sizeof(tf));
}

void TestScalingAndMsaaRules() {
  // Sanitize bounds & 1.0 snapping.
  GraphicsSettings s{};
  s.render_scale = 0.1f;
  s.msaa = 3;
  s.anisotropy = 99;
  s = SanitizeGraphicsSettings(s);
  CHECK(s.render_scale == 0.5f);
  CHECK(s.msaa == 2u);
  CHECK(s.anisotropy == 16u);

  s.render_scale = 5.0f;
  s.msaa = 8;
  s = SanitizeGraphicsSettings(s);
  CHECK(s.render_scale == 3.0f);
  CHECK(s.msaa == 4u);

  s.render_scale = 1.00001f;
  s = SanitizeGraphicsSettings(s);
  CHECK(s.render_scale == 1.0f);

  // ShouldScaleSurface against every surface category in menu & race.
  CHECK(ShouldScaleSurface(1280, 1280, 720, 1280, 720));   // main scene / composite / HUD
  CHECK(ShouldScaleSurface(1280, 1280, 480, 1280, 720));   // predicated-tile band 1
  CHECK(!ShouldScaleSurface(560, 512, 512, 1280, 720));    // shadow map
  CHECK(!ShouldScaleSurface(1280, 1280, 1280, 1280, 720)); // square 1280x1280 shadow map
  CHECK(!ShouldScaleSurface(280, 256, 256, 1280, 720));    // reflection cube
  CHECK(!ShouldScaleSurface(320, 320, 180, 1280, 720));    // rear-view mirror
  CHECK(!ShouldScaleSurface(320, 320, 184, 1280, 720));    // bloom quarter-res
  CHECK(!ShouldScaleSurface(160, 160, 128, 1280, 720));    // small mip chain / bloom
  CHECK(!ShouldScaleSurface(80, 80, 48, 1280, 720));       // bloom 1/16
  CHECK(!ShouldScaleSurface(80, 64, 64, 1280, 720));       // HDR luma
  CHECK(!ShouldScaleSurface(80, 8, 8, 1280, 720));         // eye adaptation
  CHECK(!ShouldScaleSurface(240, 200, 200, 1280, 720));    // minimap

  // Seam-free band edge scaling across all common scales.
  for (float sc : {0.5f, 0.75f, 1.0f, 1.25f, 1.5f, 2.0f, 3.0f}) {
    const uint32_t hw = ScaleExtent(1280, sc);
    const uint32_t hh = ScaleExtent(720, sc);
    const int32_t b0_y0 = ScaleEdge(0, hh, 720);
    const int32_t b0_y1 = ScaleEdge(480, hh, 720);
    const int32_t b1_y0 = ScaleEdge(480, hh, 720);
    const int32_t b1_y1 = ScaleEdge(720, hh, 720);
    CHECK(b0_y0 == 0);
    CHECK(b0_y1 == b1_y0);
    CHECK(b1_y1 == int32_t(hh));
    CHECK(ScaleEdge(1280, hw, 1280) == int32_t(hw));
  }

  // Host MSAA override: only main scene (scaled && guest > 1x).
  CHECK(ResolveHostSampleCount(2, true, 0) == 2u);
  CHECK(ResolveHostSampleCount(2, true, 1) == 1u);
  CHECK(ResolveHostSampleCount(2, true, 4) == 4u);
  CHECK(ResolveHostSampleCount(1, true, 4) == 1u);   // 1x HUD/composite stays 1x!
  CHECK(ResolveHostSampleCount(4, false, 1) == 4u);  // reflection cube / mirror stay 4x!

  // Resolve sample select remapping.
  CHECK(RemapResolveSampleSelect(xenos::CopySampleSelect::k01, 2, 4) ==
        xenos::CopySampleSelect::k0123);
  CHECK(RemapResolveSampleSelect(xenos::CopySampleSelect::k01, 2, 1) ==
        xenos::CopySampleSelect::k0);
  CHECK(RemapResolveSampleSelect(xenos::CopySampleSelect::k01, 2, 2) ==
        xenos::CopySampleSelect::k01);

  // MetalFX spatial activation policy.
  GraphicsSettings mfx{};
  mfx.upscaler = GraphicsSettings::Upscaler::kMetalFXSpatial;
  CHECK(ShouldUseMetalFXSpatial(mfx, 640, 360, 1280, 720));
  CHECK(ShouldUseMetalFXSpatial(mfx, 1280, 720, 2560, 1440));
  CHECK(!ShouldUseMetalFXSpatial(mfx, 1280, 720, 1280, 720));  // native 1:1
  CHECK(!ShouldUseMetalFXSpatial(mfx, 2560, 1440, 1280, 720)); // supersampling (scene > window)
  mfx.upscaler = GraphicsSettings::Upscaler::kBilinear;
  CHECK(!ShouldUseMetalFXSpatial(mfx, 640, 360, 1280, 720));
}

void TestAnisotropyOverride() {
  auto make_fetch = [](xenos::DataDimension dim, bool stacked, uint32_t mip_max,
                       xenos::TextureFilter minf, xenos::TextureFilter magf,
                       xenos::TextureFilter mipf, xenos::AnisoFilter aniso) {
    xenos::TextureFetch tf{};
    tf.type = static_cast<uint32_t>(xenos::FetchConstantType::kTexture);
    tf.dimension = static_cast<uint32_t>(dim);
    tf.stacked = stacked ? 1u : 0u;
    tf.size_2d.width = 255;
    tf.size_2d.height = 255;
    tf.mip_min_level = 0;
    tf.mip_max_level = mip_max;
    tf.mip_address = mip_max > 0 ? 0x100u : 0u;
    tf.min_filter = static_cast<uint32_t>(minf);
    tf.mag_filter = static_cast<uint32_t>(magf);
    tf.mip_filter = static_cast<uint32_t>(mipf);
    tf.aniso_filter = static_cast<uint32_t>(aniso);
    uint32_t d[6]{};
    std::memcpy(d, &tf, sizeof(tf));
    return std::array<uint32_t, 6>{d[0], d[1], d[2], d[3], d[4], d[5]};
  };

  // Linear mipmapped 2D texture: overridden by anisotropy = 16 and forced down by anisotropy = 1.
  auto f_2d_lin = make_fetch(xenos::DataDimension::k2DOrStacked, false, 6,
                             xenos::TextureFilter::kLinear, xenos::TextureFilter::kLinear,
                             xenos::TextureFilter::kLinear, xenos::AnisoFilter::kDisabled);
  SamplerStateDesc d0 = DecodeSamplerFromFetch(f_2d_lin.data(), 3, 3, 3, 7, 0);
  CHECK(d0.max_anisotropy == 1u);
  SamplerStateDesc d16 = DecodeSamplerFromFetch(f_2d_lin.data(), 3, 3, 3, 7, 16);
  CHECK(d16.max_anisotropy == 16u && d16.min_filter == MetalFilter::kLinear &&
        d16.mag_filter == MetalFilter::kLinear && d16.mip_filter == MetalMipFilter::kLinear);

  auto f_2d_game8 = make_fetch(xenos::DataDimension::k2DOrStacked, false, 6,
                               xenos::TextureFilter::kLinear, xenos::TextureFilter::kLinear,
                               xenos::TextureFilter::kLinear, xenos::AnisoFilter::kMax81);
  CHECK(DecodeSamplerFromFetch(f_2d_game8.data(), 3, 3, 3, 7, 0).max_anisotropy == 8u);
  CHECK(DecodeSamplerFromFetch(f_2d_game8.data(), 3, 3, 3, 7, 1).max_anisotropy == 1u);

  // Nearest-filtered 2D mipmapped texture: NOT overridden.
  auto f_2d_point = make_fetch(xenos::DataDimension::k2DOrStacked, false, 6,
                               xenos::TextureFilter::kPoint, xenos::TextureFilter::kPoint,
                               xenos::TextureFilter::kPoint, xenos::AnisoFilter::kDisabled);
  SamplerStateDesc dp = DecodeSamplerFromFetch(f_2d_point.data(), 3, 3, 3, 7, 16);
  CHECK(dp.max_anisotropy == 1u && dp.min_filter == MetalFilter::kNearest);

  // Single-level 2D texture (render target / HUD): NOT overridden.
  auto f_2d_nomip = make_fetch(xenos::DataDimension::k2DOrStacked, false, 0,
                               xenos::TextureFilter::kLinear, xenos::TextureFilter::kLinear,
                               xenos::TextureFilter::kLinear, xenos::AnisoFilter::kDisabled);
  CHECK(DecodeSamplerFromFetch(f_2d_nomip.data(), 3, 3, 3, 7, 16).max_anisotropy == 1u);

  // Base-map-only 2D texture: NOT overridden.
  auto f_2d_base = make_fetch(xenos::DataDimension::k2DOrStacked, false, 6,
                              xenos::TextureFilter::kLinear, xenos::TextureFilter::kLinear,
                              xenos::TextureFilter::kBaseMap, xenos::AnisoFilter::kDisabled);
  CHECK(DecodeSamplerFromFetch(f_2d_base.data(), 3, 3, 3, 7, 16).max_anisotropy == 1u);

  // Cube, 3D, and 2DArray linear mipmapped textures: NOT overridden.
  auto f_cube = make_fetch(xenos::DataDimension::kCube, false, 6, xenos::TextureFilter::kLinear,
                           xenos::TextureFilter::kLinear, xenos::TextureFilter::kLinear,
                           xenos::AnisoFilter::kDisabled);
  CHECK(DecodeSamplerFromFetch(f_cube.data(), 3, 3, 3, 7, 16).max_anisotropy == 1u);

  auto f_3d = make_fetch(xenos::DataDimension::k3D, false, 6, xenos::TextureFilter::kLinear,
                         xenos::TextureFilter::kLinear, xenos::TextureFilter::kLinear,
                         xenos::AnisoFilter::kDisabled);
  CHECK(DecodeSamplerFromFetch(f_3d.data(), 3, 3, 3, 7, 16).max_anisotropy == 1u);

  auto f_arr = make_fetch(xenos::DataDimension::k2DOrStacked, true, 6,
                          xenos::TextureFilter::kLinear, xenos::TextureFilter::kLinear,
                          xenos::TextureFilter::kLinear, xenos::AnisoFilter::kDisabled);
  CHECK(DecodeSamplerFromFetch(f_arr.data(), 3, 3, 3, 7, 16).max_anisotropy == 1u);
}

struct FakeCompiler {
  using Function = std::shared_ptr<int>;
  using Pipeline = std::shared_ptr<int>;
  struct Priority {};
  std::atomic<uint32_t> translates{0};
  std::atomic<uint32_t> compiles{0};
  std::atomic<uint32_t> builds{0};
  std::atomic<int> live_pipelines{0};

  void Background() {}
  Priority Boost(std::thread::native_handle_type) { return {}; }
  ShaderResult Translate(const uint32_t*, uint32_t, const ShaderOptions&) {
    ++translates;
    ShaderResult r{};
    r.ok = true;
    r.msl = "// fake";
    r.color_exports = 1;
    return r;
  }
  Function Compile(const TranslatedShader&, ShaderStage) {
    ++compiles;
    return std::make_shared<int>(1);
  }
  Pipeline Build(const PipelineStateDesc&, Function, Function) {
    ++builds;
    ++live_pipelines;
    return std::shared_ptr<int>(new int(1), [this](int* p) {
      delete p;
      --live_pipelines;
    });
  }
};

PipelineCacheManifest MakeListedManifest() {
  PipelineCacheManifest list{};
  ShaderOptions vopt{};
  vopt.stage = ShaderStage::kVertex;
  ShaderOptions popt{};
  popt.stage = ShaderStage::kPixel;

  // 4 shaders: VS1, PS1 (shared across 1x/2x/4x), VS2, PS2 (2x main scene only).
  list.shaders.emplace_back(0x101ull, vopt, ShaderResult{});
  list.shaders.emplace_back(0x201ull, popt, ShaderResult{});
  list.shaders.emplace_back(0x102ull, vopt, ShaderResult{});
  list.shaders.emplace_back(0x202ull, popt, ShaderResult{});

  auto add_pipe = [&](uint32_t vs_idx, uint32_t ps_idx, uint8_t samples, uint64_t salt) {
    PipelineStateDesc d{};
    d.vs_hash = list.shaders[vs_idx].ucode_hash;
    d.ps_hash = list.shaders[ps_idx].ucode_hash;
    d.vs_options_hash = HashShaderOptions(list.shaders[vs_idx].options);
    d.ps_options_hash = HashShaderOptions(list.shaders[ps_idx].options);
    d.sample_count = samples;
    d.color_target_mask = 1;
    d.color[0].format =
        (salt & 1u) ? MetalPixelFormat::kRGBA16Float : MetalPixelFormat::kRGBA8Unorm;
    d.color[0].write_mask = 0xF;
    d.depth_format = MetalPixelFormat::kDepth32Float_Stencil8;
    d.stencil_format = MetalPixelFormat::kDepth32Float_Stencil8;
    list.pipelines.push_back({d, vs_idx, ps_idx});
  };
  // 1x HUD/post (1 pipeline), 2x main scene (2 pipelines), 4x reflection cube (1 pipeline).
  add_pipe(0, 1, 1, 0);
  add_pipe(0, 1, 2, 1);
  add_pipe(2, 3, 2, 1);
  add_pipe(0, 1, 4, 1);
  return list;
}

void TestPipelineMsaaPrewarmAndPruning() {
  FakeCompiler comp;
  PipelineQueue<FakeCompiler> q(comp);
  PipelineCacheManifest list = MakeListedManifest();
  size_t saved_pipelines = 0;  // written by the queue's writer thread, read after Shutdown()
  bool saved_twice = false;
  q.Start({}, list, [&](const PipelineCacheManifest& m) {
    saved_pipelines = m.pipelines.size();
    for (size_t i = 0; i < m.pipelines.size(); ++i)
      for (size_t k = 0; k < i; ++k) saved_twice |= m.pipelines[i].desc == m.pipelines[k].desc;
    return true;
  }, false, 2);

  const uint32_t dummy_ucode[4] = {1, 2, 3, 4};
  q.Prepare({0x101ull, dummy_ucode, 4}, false);
  q.Prepare({0x201ull, dummy_ucode, 4}, true);
  q.Prepare({0x102ull, dummy_ucode, 4}, false);
  q.Prepare({0x202ull, dummy_ucode, 4}, true);
  q.WaitForPending();

  // Default: 4 pipelines live (1x + two 2x + 4x), 4 shaders translated.
  CHECK(q.LivePipelineCount() == 4u);
  CHECK(comp.live_pipelines.load() == 4);
  const uint32_t base_translates = comp.translates.load();
  const uint32_t base_compiles = comp.compiles.load();

  // Switch to msaa = 4: background clones for the two 2x pipelines are built with ZERO new
  // translations/compiles, then pruning drops the two stale 2x pipelines.
  q.SetSceneMsaa(4);
  q.WaitForPending();
  auto pruned4 = q.PruneUnusedMsaaPipelines(4);
  CHECK(pruned4.size() == 2u);
  CHECK(comp.translates.load() == base_translates);
  CHECK(comp.compiles.load() == base_compiles);
  // Alive: 1x (1) + original 4x cube (1, matched by clone 0) + cloned 4x scene #2 (1) = 3!
  // Wait: pipe(0,1,4,1) already existed in the list, so cloning pipe(0,1,2,1)->4 reuses it,
  // and cloning pipe(2,3,2,1)->4 creates 1 new 4x pipeline -> 3 live total.
  CHECK(q.LivePipelineCount() == 3u);
  CHECK(comp.live_pipelines.load() == 3);

  // Switch to msaa = 1: two 1x clones built in background, 4x clone pruned.
  q.SetSceneMsaa(1);
  q.WaitForPending();
  auto pruned1 = q.PruneUnusedMsaaPipelines(1);
  CHECK(pruned1.size() == 1u);
  CHECK(q.LivePipelineCount() == 4u);  // 1x HUD + two 1x scene clones + 4x reflection cube
  CHECK(comp.live_pipelines.load() == 4);

  // Switch back to msaa = 0 (game default 2x): 2x pipelines rebuilt, 1x clones pruned -> exact
  // fresh-start count (4)!
  q.SetSceneMsaa(0);
  q.WaitForPending();
  auto pruned0 = q.PruneUnusedMsaaPipelines(0);
  CHECK(pruned0.size() == 2u);
  CHECK(q.LivePipelineCount() == 4u);
  CHECK(comp.live_pipelines.load() == 4);
  CHECK(comp.translates.load() == base_translates);
  CHECK(comp.compiles.load() == base_compiles);

  // Built again after each switch, but saved once: a list with one twice is refused as invalid.
  q.Shutdown();
  CHECK(saved_pipelines == 4u);
  CHECK(!saved_twice);
}

// Simulated 2-thread backend harness mirroring MetalBackend's surface/resolved/pipeline lifecycle.
struct SimPacket {
  uint64_t frame_id = 0;
  FramePlan plan{};
  std::vector<SurfaceDesc> surfaces;
  GraphicsSettings graphics{};
  bool reset_surfaces = false;
  bool msaa_changed = false;

  void Reset() {
    frame_id = 0;
    plan = {};
    surfaces.clear();
    graphics = {};
    reset_surfaces = false;
    msaa_changed = false;
  }
};

struct SimSurface {
  uint32_t w = 0, h = 0, samples = 1;
  MetalPixelFormat fmt = MetalPixelFormat::kInvalid;
  bool memoryless = false;
  uint64_t bytes = 0;
};

struct SimResolved {
  uint32_t w = 0, h = 0;
  bool alive = false;
  uint64_t bytes = 0;
};

struct SimBackend {
  FakeCompiler comp;
  PipelineQueue<FakeCompiler> pipelines{comp};
  RenderTargetTracker tracker;
  FrameQueue<SimPacket> queue;
  GraphicsSettings active_gs{};
  GraphicsSettings pending_gs{};
  bool pending_dirty = false;
  bool frame_has_work = false;
  uint64_t frame_id = 1;
  uint32_t resolve_seq = 0;
  std::atomic<uint64_t> completed_frame{0};

  // Encode-thread-only pools.
  std::vector<SimSurface> gpu_surfaces;
  ResolvedImageRegistry resolved_reg;
  std::vector<SimResolved> gpu_resolved;
  bool has_pipe_prune = false;
  uint64_t pipe_prune_after = 0;
  uint8_t pipe_prune_msaa = 0;
  uint32_t frames_encoded = 0;

  void Init() {
    PipelineCacheManifest list = MakeListedManifest();
    pipelines.Start({}, list, {}, false, 2);
    const uint32_t ucode[4] = {1, 2, 3, 4};
    pipelines.Prepare({0x101ull, ucode, 4}, false);
    pipelines.Prepare({0x201ull, ucode, 4}, true);
    pipelines.Prepare({0x102ull, ucode, 4}, false);
    pipelines.Prepare({0x202ull, ucode, 4}, true);
    pipelines.WaitForPending();
    tracker.SetRenderDimensions(1280, 720);
    tracker.SetGraphics(active_gs);
    tracker.BeginFrame();
    queue.Init(true, [this](SimPacket& pkt) { Encode(pkt); });
  }

  void ApplyPending() {
    const bool sc = pending_gs.render_scale != active_gs.render_scale;
    const bool mc = pending_gs.msaa != active_gs.msaa;
    active_gs = pending_gs;
    pending_dirty = false;
    tracker.SetGraphics(active_gs);
    SimPacket& rec = queue.RecordingPacket();
    if (sc || mc) {
      tracker.Reset();
      rec.reset_surfaces = true;
    }
    if (mc) rec.msaa_changed = true;
  }

  void SetGraphics(const GraphicsSettings& s) {
    const GraphicsSettings clean = SanitizeGraphicsSettings(s);
    if (GraphicsSettingsEqual(clean, pending_gs)) return;
    pending_gs = clean;
    pending_dirty = true;
    pipelines.SetSceneMsaa(clean.msaa);
    if (!frame_has_work) ApplyPending();
  }

  void EmitDraw(const std::vector<uint32_t>& regs, uint64_t ver) {
    frame_has_work = true;
    DrawCall dc{};
    dc.state.regs = {regs.data(), ver};
    dc.vs = {0x101ull, nullptr, 0};
    dc.ps = {0x201ull, nullptr, 0};
    dc.primitive = static_cast<uint32_t>(xenos::PrimitiveType::kTriangleList);
    dc.count = 3;
    tracker.RecordDraw(dc, 0, 1u, 0u);
  }

  void EmitResolve(const std::vector<uint32_t>& regs, uint64_t ver, uint32_t src, uint32_t sel,
                   uint32_t w, uint32_t h, uint32_t dst_addr, xenos::TextureFormat dfmt,
                   xenos::DataDimension dim = xenos::DataDimension::k2DOrStacked,
                   uint32_t slice = 0) {
    frame_has_work = true;
    ResolveCall rc{};
    rc.state.regs = {regs.data(), ver};
    rc.source = src;
    rc.sample_select = sel;
    rc.width = int32_t(w);
    rc.height = int32_t(h);
    rc.dest_base = dst_addr;
    rc.dst_slice = slice;
    MakeDestFetch(rc.dest_fetch, dst_addr, w, h, dfmt, dim);
    tracker.RecordResolve(rc, resolve_seq++);
  }

  // Replays a synthetic menu-like or race-like frame (all key surface types).
  void RunSyntheticFrame(bool is_race, bool mid_frame_change, const GraphicsSettings& mid_gs) {
    std::vector<uint32_t> r;
    // 1. Shadow map 512x512 x1 depth
    InitRegs(r, 560, 1, 0, xenos::ColorRenderTargetFormat::k_8_8_8_8, 0, 512, 512, 0, true);
    EmitDraw(r, 1);
    EmitResolve(r, 1, 4, 0, 512, 512, 0x05000000u, xenos::TextureFormat::k_24_8_FLOAT);

    // 2. Reflection cube 256x256 x4
    InitRegs(r, 280, 4, 224, xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT, 0, 256, 256);
    EmitDraw(r, 2);
    EmitResolve(r, 2, 0, 6, 256, 256, 0x06000000u, xenos::TextureFormat::k_16_16_16_16_FLOAT,
                xenos::DataDimension::kCube, 0);

    // 3. Main scene 1280x720 x2 (scaled + MSAA override)
    InitRegs(r, 1280, 2, 0, xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT, 960, 1280, 720);
    EmitDraw(r, 3);
    if (mid_frame_change) {
      // Mid-frame call MUST NOT alter the current frame; takes effect at next Swap().
      SetGraphics(mid_gs);
    }
    EmitResolve(r, 3, 4, 0, 1280, 720, 0x08000000u, xenos::TextureFormat::k_24_8_FLOAT);
    EmitResolve(r, 3, 0, 4, 1280, 720, 0x09000000u, xenos::TextureFormat::k_16_16_16_16_FLOAT);

    if (is_race) {
      // 4. Bloom 320x184 x1 (unscaled)
      InitRegs(r, 320, 1, 0, xenos::ColorRenderTargetFormat::k_8_8_8_8, 720, 320, 184, 0xFu, false);
      EmitDraw(r, 4);
      EmitResolve(r, 4, 0, 0, 320, 184, 0x0A000000u, xenos::TextureFormat::k_8_8_8_8);
    } else {
      // 4. Menu background 1280x720 x1 (scaled)
      InitRegs(r, 1280, 1, 720, xenos::ColorRenderTargetFormat::k_8_8_8_8, 0, 1280, 720);
      EmitDraw(r, 5);
      EmitResolve(r, 5, 0, 0, 1280, 720, 0x0B000000u, xenos::TextureFormat::k_8_8_8_8);
    }

    // 5. Eye adaptation 8x8 x1 (unscaled, persistent across scale changes)
    InitRegs(r, 80, 1, 0, xenos::ColorRenderTargetFormat::k_32_FLOAT, 720, 8, 8, 0xFu, false);
    EmitDraw(r, 6);
    EmitResolve(r, 6, 0, 0, 8, 8, 0x0C000000u, xenos::TextureFormat::k_32_FLOAT);

    // 6. Composite + HUD 1280x720 x1 (scaled) -> front buffer
    InitRegs(r, 1280, 1, 0, xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT, 720, 1280, 720);
    EmitDraw(r, 7);
    EmitResolve(r, 7, 0, 0, 1280, 720, 0x1F1F8000u, xenos::TextureFormat::k_2_10_10_10);

    // Swap
    SimPacket& pkt = queue.RecordingPacket();
    pkt.frame_id = frame_id;
    pkt.graphics = active_gs;
    pkt.plan = tracker.FinalizeFrame();
    pkt.surfaces = tracker.Surfaces();
    queue.Submit();

    ++frame_id;
    resolve_seq = 0;
    frame_has_work = false;
    queue.RecordingPacket().Reset();
    if (pending_dirty) ApplyPending();
    tracker.BeginFrame();
  }

  void Encode(SimPacket& pkt) {
    if (pkt.reset_surfaces) gpu_surfaces.clear();
    if (pkt.msaa_changed) {
      has_pipe_prune = true;
      pipe_prune_after = pkt.frame_id > 1u ? pkt.frame_id - 1u : 0u;
      pipe_prune_msaa = pkt.graphics.msaa;
    }
    if (has_pipe_prune && completed_frame.load(std::memory_order_acquire) >= pipe_prune_after) {
      pipelines.PruneUnusedMsaaPipelines(pipe_prune_msaa);
      has_pipe_prune = false;
    }

    auto ensure_surf = [&](SurfaceId sid) {
      const SurfaceDesc& d = pkt.surfaces[sid];
      if (sid >= gpu_surfaces.size()) gpu_surfaces.resize(sid + 1);
      SimSurface& g = gpu_surfaces[sid];
      const uint32_t w = d.host_width, h = d.host_height, s = d.host_samples;
      if (g.w != w || g.h != h || g.samples != s || g.fmt != d.key.format) {
        g = {w, h, s, d.key.format, d.memoryless_eligible, uint64_t(w) * h * s * 8u};
      }
    };
    auto reg_resolve = [&](const ResolveDestDesc& dest, bool is_depth) {
      bool recreated = false;
      const ResolvedImageEntry& e = resolved_reg.RegisterResolve(dest, is_depth, recreated);
      if (e.id >= gpu_resolved.size()) gpu_resolved.resize(e.id + 1);
      if (recreated || !gpu_resolved[e.id].alive) {
        const uint32_t w = e.key.host_width ? e.key.host_width : e.key.width;
        const uint32_t h = e.key.host_height ? e.key.host_height : e.key.height;
        gpu_resolved[e.id] = {w, h, true, uint64_t(w) * h * 4u};
      }
    };

    for (const FrameOp& op : pkt.plan.ops) {
      if (op.kind == FrameOp::Kind::kRenderPass) {
        const RenderPassPlan& p = pkt.plan.passes[op.index];
        for (const auto& c : p.color) {
          if (c.surface != kInvalidSurface) {
            ensure_surf(c.surface);
            if (c.has_tile_resolve) reg_resolve(c.tile_resolve_dest, false);
          }
        }
        if (p.depth.surface != kInvalidSurface) {
          ensure_surf(p.depth.surface);
          if (p.depth.has_tile_resolve) reg_resolve(p.depth.tile_resolve_dest, true);
        }
      } else {
        const ResolveOp& r = pkt.plan.resolves[op.index];
        ensure_surf(r.source_surface);
        reg_resolve(r.dest, r.source_is_depth);
      }
    }
    ++frames_encoded;
    completed_frame.store(pkt.frame_id, std::memory_order_release);
  }

  void Shutdown() {
    queue.Shutdown();
    pipelines.Shutdown();
  }

  size_t LiveGpuSurfaceCount() const {
    size_t n = 0;
    for (const auto& s : gpu_surfaces) {
      if (s.w > 0) ++n;
    }
    return n;
  }
  uint64_t LiveGpuSurfaceBytes() const {
    uint64_t total = 0;
    for (const auto& s : gpu_surfaces) total += s.bytes;
    return total;
  }
  size_t LiveGpuResolvedCount() const {
    size_t n = 0;
    for (const auto& r : gpu_resolved) {
      if (r.alive) ++n;
    }
    return n;
  }
};

void Test1000RandomSwitches() {
  const float scales[] = {0.5f, 0.75f, 1.0f, 1.25f, 1.5f, 2.0f, 3.0f};
  const uint8_t msaas[] = {0, 1, 2, 4};
  const uint8_t anisos[] = {0, 1, 4, 8, 16};
  const GraphicsSettings::Upscaler upscalers[] = {GraphicsSettings::Upscaler::kBilinear,
                                                  GraphicsSettings::Upscaler::kMetalFXSpatial};

  // Fresh start baselines (1 race frame at 1x/default and 1 race frame at 2x/4x MSAA).
  SimBackend fresh_1x;
  fresh_1x.Init();
  fresh_1x.RunSyntheticFrame(true, false, {});
  fresh_1x.queue.WaitIdle();
  fresh_1x.pipelines.WaitForPending();

  SimBackend fresh_2x4;
  fresh_2x4.Init();
  GraphicsSettings gs_2x4{};
  gs_2x4.render_scale = 2.0f;
  gs_2x4.msaa = 4;
  gs_2x4.anisotropy = 16;
  fresh_2x4.SetGraphics(gs_2x4);
  fresh_2x4.RunSyntheticFrame(true, false, {});
  fresh_2x4.queue.WaitIdle();
  fresh_2x4.pipelines.WaitForPending();
  fresh_2x4.pipelines.PruneUnusedMsaaPipelines(4);

  // Stress instance: 1,000 random settings switches across random menu/race frames!
  SimBackend stress;
  stress.Init();
  std::mt19937 rng(0x5A17C0DEu);
  int switches = 0;
  for (int i = 0; i < 1000; ++i) {
    GraphicsSettings next{};
    next.render_scale = scales[rng() % 7];
    next.msaa = msaas[rng() % 4];
    next.anisotropy = anisos[rng() % 5];
    next.upscaler = upscalers[rng() % 2];
    const bool is_race = (rng() & 1u) != 0u;
    const bool mid_frame = (rng() % 5u) == 0u;
    if (!mid_frame) {
      stress.SetGraphics(next);
      ++switches;
      stress.RunSyntheticFrame(is_race, false, {});
    } else {
      ++switches;
      stress.RunSyntheticFrame(is_race, true, next);
    }
  }

  // Verify returning to 2x / 4x MSAA equals fresh_2x4!
  stress.SetGraphics(gs_2x4);
  // Two race frames so any pending pipeline prune fires after GPU completes the prior frame.
  stress.RunSyntheticFrame(true, false, {});
  stress.RunSyntheticFrame(true, false, {});
  stress.queue.WaitIdle();
  stress.pipelines.WaitForPending();
  if (stress.has_pipe_prune) {
    stress.pipelines.PruneUnusedMsaaPipelines(stress.pipe_prune_msaa);
    stress.has_pipe_prune = false;
  }

  CHECK(stress.tracker.Surfaces().size() == fresh_2x4.tracker.Surfaces().size());
  CHECK(stress.LiveGpuSurfaceCount() == fresh_2x4.LiveGpuSurfaceCount());
  CHECK(stress.LiveGpuSurfaceBytes() == fresh_2x4.LiveGpuSurfaceBytes());
  CHECK(stress.resolved_reg.ActiveCount() == fresh_2x4.resolved_reg.ActiveCount());
  CHECK(stress.LiveGpuResolvedCount() == fresh_2x4.LiveGpuResolvedCount());
  CHECK(stress.pipelines.LivePipelineCount() == fresh_2x4.pipelines.LivePipelineCount());

  // Verify returning to default 1x / 0 MSAA equals fresh_1x!
  GraphicsSettings def{};
  stress.SetGraphics(def);
  stress.RunSyntheticFrame(true, false, {});
  stress.RunSyntheticFrame(true, false, {});
  stress.queue.WaitIdle();
  stress.pipelines.WaitForPending();
  if (stress.has_pipe_prune) {
    stress.pipelines.PruneUnusedMsaaPipelines(stress.pipe_prune_msaa);
    stress.has_pipe_prune = false;
  }

  CHECK(stress.tracker.Surfaces().size() == fresh_1x.tracker.Surfaces().size());
  CHECK(stress.LiveGpuSurfaceCount() == fresh_1x.LiveGpuSurfaceCount());
  CHECK(stress.LiveGpuSurfaceBytes() == fresh_1x.LiveGpuSurfaceBytes());
  CHECK(stress.resolved_reg.ActiveCount() == fresh_1x.resolved_reg.ActiveCount());
  CHECK(stress.LiveGpuResolvedCount() == fresh_1x.LiveGpuResolvedCount());
  CHECK(stress.pipelines.LivePipelineCount() == fresh_1x.pipelines.LivePipelineCount());
  CHECK(switches == 1000);

  std::printf(
      "1000-switch stress: surfaces=%zu (fresh=%zu), bytes=%llu (fresh=%llu), resolved=%zu "
      "(fresh=%zu), live_pipelines=%zu (fresh=%zu)\n",
      stress.LiveGpuSurfaceCount(), fresh_1x.LiveGpuSurfaceCount(),
      static_cast<unsigned long long>(stress.LiveGpuSurfaceBytes()),
      static_cast<unsigned long long>(fresh_1x.LiveGpuSurfaceBytes()),
      stress.LiveGpuResolvedCount(), fresh_1x.LiveGpuResolvedCount(),
      stress.pipelines.LivePipelineCount(), fresh_1x.pipelines.LivePipelineCount());

  stress.Shutdown();
  fresh_1x.Shutdown();
  fresh_2x4.Shutdown();
}

void TestScreen() {
  // 16:9 fills the screen: nothing changes. 16:10: bars above and below. Wider: at the sides.
  CHECK(UncoveredEdge(1280, 1280, false) == 0 && UncoveredEdge(1920, 1280, false) == 2);
  CHECK(UncoveredEdge(3840, 1280, false) == 3 && UncoveredEdge(2880, 1280, true) == 6);
  PicturePlacement p = PlacePicture(1280, 720, 2560, 1440, false);
  CHECK(p.width == 2560 && p.height == 1440 && p.scale[0] == 1 && p.scale[1] == 1 && p.offset[1] == 0);
  p = PlacePicture(1280, 720, 2880, 1800, false);
  CHECK(p.width == 2880 && p.height == 1620 && p.scale[0] == 1);
  CHECK(std::fabs(p.scale[1] - 0.9f) < 1e-6f && std::fabs(p.offset[1] - 0.05f) < 1e-6f && p.offset[0] == 0);
  p = PlacePicture(1280, 720, 3440, 1440, false);
  CHECK(p.width == 2560 && p.height == 1440 && p.scale[1] == 1 && std::fabs(p.scale[0] - 2560.f / 3440.f) < 1e-6f);
  p = PlacePicture(1280, 720, 2880, 1800, true);
  CHECK(p.width == 2880 && p.height == 1800 && p.scale[0] == 1 && p.scale[1] == 1 && p.offset[0] == 0 && p.offset[1] == 0);
  CHECK(ScreenRenderScale(2880, 1800) == 2.25f && ScreenRenderScale(3840, 2160) == 3 && ScreenRenderScale(0, 5) == 0);

  ScreenShape air{1440, 900, 2, 2880, 1800, 2880, 1620, 1280, 720};
  CHECK(air.FullPixels());
  CHECK(air.Line() ==
        "pgr4-metal: screen 1440x900 scale 2 drawable 2880x1800 picture 2880x1620 rendered 1280x720");
  ScreenShape points = air;  // a drawable that missed a change of the window
  points.drawable_w = 1440, points.drawable_h = 900;
  CHECK(!points.FullPixels() && points.Line().find("does not fit") != std::string::npos);

  ScreenLog log;
  CHECK(log.Due() && log.Changed(air) && !log.Changed(air));
  int looks = 0;
  for (int i = 0; i < 60; ++i) looks += log.Due();
  CHECK(looks == 2);
  CHECK(log.Changed(points) && !log.Changed(points) && log.Changed(air));
}

}  // namespace

int main() {
  TestScreen();
  TestScalingAndMsaaRules();
  TestAnisotropyOverride();
  TestPipelineMsaaPrewarmAndPruning();
  Test1000RandomSwitches();
  if (g_fails != 0) {
    std::fprintf(stderr, "GRAPHICS SETTINGS TEST FAILED (%d/%d checks failed)\n", g_fails,
                 g_checks);
    return 1;
  }
  std::printf("ALL PASSED (%d checks)\n", g_checks);
  return 0;
}
