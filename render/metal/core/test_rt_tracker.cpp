// Unit tests for Milestone 2: RenderTargetTracker (pure portable C++20, no Metal).
// Tests: surface reuse, format change & aliasing, blending-precision variant sharing,
// EDRAM clear fill propagation, clear merging, partial clears, MSAA tile-resolve folding,
// 7e3 compute resolve, depth resolve, backward liveness kDontCare & memoryless eligibility,
// and realistic PGR4 multi-pass frame merging.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "resolved_registry.h"
#include "rt_tracker.h"

using namespace pgr4::metal;
using namespace pgr4::metal::xenos;

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond, ...)                                                       \
  do {                                                                         \
    ++g_checks;                                                                \
    if (!(cond)) {                                                             \
      ++g_failures;                                                            \
      std::fprintf(stderr, "FAIL [%s:%d]: %s -- ", __FILE__, __LINE__, #cond); \
      std::fprintf(stderr, __VA_ARGS__);                                       \
      std::fprintf(stderr, "\n");                                              \
    }                                                                          \
  } while (0)

struct RegBuilder {
  std::vector<uint32_t> regs;
  uint32_t fetch[192]{};

  RegBuilder() : regs(kRegWindowCount, 0) {}

  void Set(uint32_t r, uint32_t v) { regs[r - kRegWindowBase] = v; }
  void SetF(uint32_t r, float f) {
    uint32_t v;
    std::memcpy(&v, &f, 4);
    regs[r - kRegWindowBase] = v;
  }

  void SetupSurface(uint32_t w, uint32_t h, MSAASamples msaa, uint32_t color0_base,
                    ColorRenderTargetFormat color0_fmt, uint32_t depth_base = 512,
                    DepthRenderTargetFormat depth_fmt = DepthRenderTargetFormat::kD24FS8,
                    bool depth_enable = true, bool depth_write = true,
                    EDRAMMode mode = EDRAMMode::kColorDepth) {
    RB_SURFACE_INFO si{};
    si.surface_pitch = w;
    si.msaa_samples = static_cast<uint32_t>(msaa);
    Set(reg_idx::kRB_SURFACE_INFO, si.value);

    RB_MODECONTROL mc{};
    mc.edram_mode = static_cast<uint32_t>(mode);
    Set(reg_idx::kRB_MODECONTROL, mc.value);

    RB_COLOR_INFO ci{};
    ci.color_base = color0_base & 0x7FFu;
    ci.color_base_bit_11 = (color0_base >> 11) & 1u;
    ci.color_format = static_cast<uint32_t>(color0_fmt);
    Set(reg_idx::kRB_COLOR_INFO, ci.value);

    RB_DEPTH_INFO di{};
    di.depth_base = depth_base & 0x7FFu;
    di.depth_base_bit_11 = (depth_base >> 11) & 1u;
    di.depth_format = static_cast<uint32_t>(depth_fmt);
    Set(reg_idx::kRB_DEPTH_INFO, di.value);

    Set(reg_idx::kRB_COLOR_MASK, mode == EDRAMMode::kDepthOnly ? 0u : 0xFu);

    RB_DEPTHCONTROL dc{};
    dc.z_enable = depth_enable ? 1u : 0u;
    dc.z_write_enable = depth_write ? 1u : 0u;
    dc.zfunc = static_cast<uint32_t>(CompareFunction::kLessEqual);
    Set(reg_idx::kRB_DEPTHCONTROL, dc.value);

    PA_SC_WINDOW_SCISSOR_TL wtl{};
    wtl.window_offset_disable = 1;
    Set(reg_idx::kPA_SC_WINDOW_SCISSOR_TL, wtl.value);

    PA_SC_WINDOW_SCISSOR_BR wbr{};
    wbr.br_x = w;
    wbr.br_y = h;
    Set(reg_idx::kPA_SC_WINDOW_SCISSOR_BR, wbr.value);

    PA_SC_SCREEN_SCISSOR_BR sbr{};
    sbr.br_x = w;
    sbr.br_y = h;
    Set(reg_idx::kPA_SC_SCREEN_SCISSOR_BR, sbr.value);

    SetF(reg_idx::kPA_CL_VPORT_YSCALE, -float(h) * 0.5f);
    SetF(reg_idx::kPA_CL_VPORT_YOFFSET, float(h) * 0.5f);
  }

  pgr4::gfx::GuestState State() const {
    pgr4::gfx::GuestState gs{};
    gs.regs.data = regs.data();
    gs.regs.version = 1;
    gs.fetch.data = fetch;
    gs.fetch.version = 1;
    return gs;
  }

  pgr4::gfx::DrawCall MakeDraw(uint64_t vs = 1, uint64_t ps = 2) const {
    pgr4::gfx::DrawCall d{};
    d.state = State();
    d.vs.hash = vs;
    d.ps.hash = ps;
    d.primitive = static_cast<uint32_t>(PrimitiveType::kTriangleList);
    d.count = 36;
    return d;
  }

  pgr4::gfx::ClearCall MakeClear(bool color, bool depth, bool stencil, float r, float g, float b,
                                 float a, float z = 1.0f, uint32_t s = 0, int32_t x = 0,
                                 int32_t y = 0, int32_t w = 0, int32_t h = 0) const {
    pgr4::gfx::ClearCall c{};
    c.state = State();
    c.color_mask = color ? 1u : 0u;
    c.depth = depth;
    c.stencil = stencil;
    c.rgba[0] = r;
    c.rgba[1] = g;
    c.rgba[2] = b;
    c.rgba[3] = a;
    c.depth_value = z;
    c.stencil_value = s;
    c.x = x;
    c.y = y;
    c.width = w;
    c.height = h;
    return c;
  }

  static void MakeDestFetch(uint32_t out[6], uint32_t phys_addr, uint32_t w, uint32_t h,
                            TextureFormat fmt) {
    TextureFetch tf{};
    tf.type = static_cast<uint32_t>(FetchConstantType::kTexture);
    tf.base_address = (phys_addr >> 12) & 0x1FFFFu;
    tf.dimension = static_cast<uint32_t>(DataDimension::k2DOrStacked);
    tf.format = static_cast<uint32_t>(fmt);
    tf.size_2d.width = w - 1u;
    tf.size_2d.height = h - 1u;
    tf.pitch = (w + 31u) >> 5;
    tf.tiled = 1;
    tf.swizzle = kSwizzleRGBA;
    std::memcpy(out, tf.dwords, 24);
  }
};

// 1. Clear merging + pass merging + memoryless depth.
void TestClearMergingAndMemoryless() {
  RenderTargetTracker tracker;
  tracker.BeginFrame();

  RegBuilder rb;
  rb.SetupSurface(1280, 720, MSAASamples::k1X, 0, ColorRenderTargetFormat::k_8_8_8_8, 512,
                  DepthRenderTargetFormat::kD24S8, true, true);

  // Two consecutive full clears before any draw: first is overwritten, second merges into load.
  tracker.RecordClear(rb.MakeClear(true, true, true, 0.1f, 0.2f, 0.3f, 1.0f, 1.0f, 0));
  tracker.RecordClear(rb.MakeClear(true, true, true, 0.5f, 0.6f, 0.7f, 1.0f, 0.0f, 7));

  // 10 draws into the same targets -> must merge into 1 single render pass.
  for (uint32_t i = 0; i < 10u; ++i) {
    tracker.RecordDraw(rb.MakeDraw(), i);
  }

  // Partial clear inside the pass -> must NOT split the render pass!
  tracker.RecordClear(rb.MakeClear(true, false, false, 1, 0, 0, 1, 0, 0, 10, 10, 100, 100));
  tracker.RecordDraw(rb.MakeDraw(), 10);

  // Resolve color RT0 -> 1x RGBA8 blit copy; depth is NEVER resolved.
  pgr4::gfx::ResolveCall res{};
  res.state = rb.State();
  res.source = 0;
  res.width = 1280;
  res.height = 720;
  RegBuilder::MakeDestFetch(res.dest_fetch, 0x01000000u, 1280, 720, TextureFormat::k_8_8_8_8);
  tracker.RecordResolve(res, 0);

  FramePlan plan = tracker.FinalizeFrame();
  CHECK(plan.passes.size() == 1u, "expected 1 merged render pass, got %zu", plan.passes.size());
  CHECK(plan.stats.clears_dropped_overwritten == 3u, "color+depth+stencil first clear dropped (%u)",
        plan.stats.clears_dropped_overwritten);
  CHECK(plan.stats.clears_merged_into_load == 3u, "second clear merged into load (%u)",
        plan.stats.clears_merged_into_load);
  CHECK(plan.passes[0].color[0].load_action == LoadAction::kClear, "color load == kClear");
  CHECK(plan.passes[0].color[0].clear_color[0] == 0.5f, "second clear color won");
  CHECK(plan.passes[0].color[0].store_action == StoreAction::kStore,
        "color stored for blit resolve");
  CHECK(plan.passes[0].depth.depth_load_action == LoadAction::kClear &&
            plan.passes[0].depth.clear_depth == 0.0f &&
            plan.passes[0].depth.clear_stencil == 7u,
        "depth/stencil clear merged");
  CHECK(plan.passes[0].depth.depth_store_action == StoreAction::kDontCare &&
            plan.passes[0].depth.stencil_store_action == StoreAction::kDontCare,
        "unused depth downgraded to kDontCare");
  CHECK(plan.passes[0].commands.size() == 12u &&
            plan.passes[0].commands[10].kind == PassCommand::Kind::kPartialClear,
        "partial clear stayed in pass");
  CHECK(plan.resolves.size() == 1u && plan.resolves[0].kind == ResolveKind::kDirectRender &&
            plan.passes[0].color[0].has_direct_resolve,
        "1x RGBA8->RGBA8 uses zero-copy direct render");
  const SurfaceDesc* depth_surf = tracker.GetSurface(plan.passes[0].depth.surface);
  CHECK(depth_surf && depth_surf->memoryless_eligible, "depth buffer is memoryless-eligible");
}

// 2. Surface reuse, blending precision sharing, and format changes on same EDRAM base.
void TestSurfaceReuseAndFormatChange() {
  RenderTargetTracker tracker;
  tracker.BeginFrame();

  RegBuilder rb;
  // Pass 1: EDRAM base 0 as 2_10_10_10_FLOAT, then flip to 2_10_10_10_FLOAT_AS_16_16_16_16.
  rb.SetupSurface(1280, 720, MSAASamples::k1X, 0, ColorRenderTargetFormat::k_2_10_10_10_FLOAT, 512,
                  DepthRenderTargetFormat::kD24FS8, false, false);
  tracker.RecordClear(rb.MakeClear(true, false, false, 0, 0, 0, 1));
  tracker.RecordDraw(rb.MakeDraw(), 0);

  rb.SetupSurface(1280, 720, MSAASamples::k1X, 0,
                  ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16, 512,
                  DepthRenderTargetFormat::kD24FS8, false, false);
  tracker.RecordDraw(rb.MakeDraw(), 1);

  // Pass 2: Reuse EDRAM base 0 with a DIFFERENT format: k_8_8_8_8 (must create new surface & pass).
  rb.SetupSurface(1280, 720, MSAASamples::k1X, 0, ColorRenderTargetFormat::k_8_8_8_8, 512,
                  DepthRenderTargetFormat::kD24FS8, false, false);
  tracker.RecordClear(rb.MakeClear(true, false, false, 0.2f, 0.2f, 0.2f, 1.0f));
  tracker.RecordDraw(rb.MakeDraw(), 2);

  // Pass 3: Reuse EDRAM base 0 as k_32_FLOAT (luminance / shadow reduction).
  rb.SetupSurface(1280, 720, MSAASamples::k1X, 0, ColorRenderTargetFormat::k_32_FLOAT, 512,
                  DepthRenderTargetFormat::kD24FS8, false, false);
  tracker.RecordClear(rb.MakeClear(true, false, false, 1.0f, 0, 0, 0));
  tracker.RecordDraw(rb.MakeDraw(), 3);

  FramePlan plan = tracker.FinalizeFrame();
  CHECK(plan.passes.size() == 3u, "7e3+7e3_AS merged into 1, then 8888, then 32F -> 3 passes (%zu)",
        plan.passes.size());
  CHECK(plan.passes[0].commands.size() == 2u, "7e3 and 7e3_AS_16_16_16_16 merged into same pass");
  CHECK(plan.passes[0].color[0].surface != plan.passes[1].color[0].surface &&
            plan.passes[1].color[0].surface != plan.passes[2].color[0].surface,
        "distinct surfaces created for distinct formats at same EDRAM base");
  CHECK(plan.stats.format_changes >= 2u, "format changes counted (%u)", plan.stats.format_changes);
}

// 3. MSAA tile-memory resolve folding + memoryless MSAA surface + post-resolve clear deferral.
void TestMSAATileResolveAndMemoryless() {
  RenderTargetTracker tracker;
  tracker.BeginFrame();

  RegBuilder rb;
  rb.SetupSurface(1280, 720, MSAASamples::k4X, 0, ColorRenderTargetFormat::k_8_8_8_8, 600,
                  DepthRenderTargetFormat::kD24S8, true, true);

  tracker.RecordClear(rb.MakeClear(true, true, true, 0, 0, 0, 1, 1.0f, 0));
  for (uint32_t i = 0; i < 5u; ++i) tracker.RecordDraw(rb.MakeDraw(), i);

  // Full-surface 4x MSAA average resolve to matching RGBA8 texture + post-resolve clear!
  pgr4::gfx::ResolveCall res{};
  res.state = rb.State();
  res.source = 0;
  res.sample_select = static_cast<uint32_t>(CopySampleSelect::k0123);
  res.exp_bias = 0;
  res.dest_base = 0x02000000u;
  res.width = 1280;
  res.height = 720;
  res.clear_color = true;
  res.clear_depth = true;
  res.rgba[0] = 0.0f;
  res.rgba[1] = 0.0f;
  res.rgba[2] = 0.0f;
  res.rgba[3] = 1.0f;
  res.depth_value = 1.0f;
  RegBuilder::MakeDestFetch(res.dest_fetch, 0x02000000u, 1280, 720, TextureFormat::k_8_8_8_8);
  tracker.RecordResolve(res, 0);

  // Second pass on same surface -> should inherit post-resolve clear as LoadAction::kClear!
  tracker.RecordDraw(rb.MakeDraw(), 5);

  FramePlan plan = tracker.FinalizeFrame();
  CHECK(plan.passes.size() == 2u, "expected 2 passes, got %zu", plan.passes.size());
  CHECK(plan.stats.resolves_tile_folded == 1u && plan.stats.resolves_compute == 0u,
        "4x RGBA8 resolve folded into tile store action (folded=%u compute=%u)",
        plan.stats.resolves_tile_folded, plan.stats.resolves_compute);
  CHECK(plan.passes[0].color[0].has_tile_resolve, "pass 0 has tile resolve target");
  CHECK(plan.passes[0].color[0].store_action == StoreAction::kMultisampleResolve,
        "pass 0 store downgraded from StoreAndResolve -> MultisampleResolve (got %u)",
        uint32_t(plan.passes[0].color[0].store_action));
  CHECK(plan.passes[1].color[0].load_action == LoadAction::kClear &&
            plan.passes[1].depth.depth_load_action == LoadAction::kClear,
        "post-resolve clears merged into pass 1 LoadAction::kClear");
  const SurfaceDesc* msaa_color = tracker.GetSurface(plan.passes[0].color[0].surface);
  CHECK(msaa_color && msaa_color->memoryless_eligible,
        "4x MSAA color surface is memoryless-eligible (0 RAM!)");
}

// 4. Depth resolve (D24FS8 2x MSAA -> k_24_8_FLOAT) + 7e3 MSAA resolve -> compute resolve.
void TestDepthAnd7e3Resolve() {
  RenderTargetTracker tracker;
  tracker.BeginFrame();

  RegBuilder rb;
  rb.SetupSurface(1280, 720, MSAASamples::k2X, 0, ColorRenderTargetFormat::k_2_10_10_10_FLOAT, 512,
                  DepthRenderTargetFormat::kD24FS8, true, true);
  tracker.RecordClear(rb.MakeClear(true, true, true, 0, 0, 0, 1, 1.0f, 0));
  tracker.RecordDraw(rb.MakeDraw(), 0);

  // Resolve 7e3 color -> k_16_16_16_16_FLOAT (must use compute for 7e3 clamping/quantization).
  pgr4::gfx::ResolveCall r_color{};
  r_color.state = rb.State();
  r_color.source = 0;
  r_color.width = 1280;
  r_color.height = 720;
  RegBuilder::MakeDestFetch(r_color.dest_fetch, 0x03000000u, 1280, 720,
                            TextureFormat::k_16_16_16_16_FLOAT);
  tracker.RecordResolve(r_color, 0);

  // Resolve depth (source = 4) -> k_24_8_FLOAT (must keep depth stored & use compute resolve).
  pgr4::gfx::ResolveCall r_depth{};
  r_depth.state = rb.State();
  r_depth.source = 4;
  r_depth.width = 1280;
  r_depth.height = 720;
  r_depth.clear_depth = true;
  r_depth.depth_value = 1.0f;
  RegBuilder::MakeDestFetch(r_depth.dest_fetch, 0x04000000u, 1280, 720,
                            TextureFormat::k_24_8_FLOAT);
  tracker.RecordResolve(r_depth, 1);

  FramePlan plan = tracker.FinalizeFrame();
  CHECK(plan.passes.size() == 1u, "1 render pass before both resolves");
  CHECK(plan.resolves.size() == 2u && plan.stats.resolves_compute == 2u,
        "both 7e3 and depth resolves use compute");
  CHECK(plan.passes[0].color[0].store_action == StoreAction::kStore,
        "7e3 color kept stored for compute resolve");
  CHECK(plan.passes[0].depth.depth_store_action == StoreAction::kStore,
        "MSAA depth kept stored for compute resolve");
  CHECK(plan.resolves[1].source_is_depth &&
            plan.resolves[1].dest.metal_format == MetalPixelFormat::kR32Float,
        "depth resolve targets R32Float");
}

// 5. EDRAM clear residue propagation across aliased surfaces (PGR4 post-chain alpha mask pattern).
void TestEdramFillPropagation() {
  RenderTargetTracker tracker;
  tracker.BeginFrame();

  RegBuilder rb;
  // 2x MSAA 8888 surface at EDRAM base 0 cleared to alpha = 0.0.
  rb.SetupSurface(1280, 720, MSAASamples::k2X, 0, ColorRenderTargetFormat::k_8_8_8_8, 600,
                  DepthRenderTargetFormat::kD24S8, false, false);
  tracker.RecordClear(rb.MakeClear(true, false, false, 0, 0, 0, 0.25f));

  // Subsequent 1x 8888 surface at the SAME EDRAM base 0 drawn WITHOUT its own clear:
  // must inherit the EDRAM fill over overlapping tiles!
  rb.SetupSurface(1280, 720, MSAASamples::k1X, 0, ColorRenderTargetFormat::k_8_8_8_8, 600,
                  DepthRenderTargetFormat::kD24S8, false, false);
  tracker.RecordDraw(rb.MakeDraw(), 0);

  FramePlan plan = tracker.FinalizeFrame();
  CHECK(plan.stats.edram_fills_propagated == 1u, "EDRAM clear fill propagated to 1x surface (%u)",
        plan.stats.edram_fills_propagated);
  CHECK(plan.passes.size() == 1u && plan.passes[0].color[0].load_action == LoadAction::kClear &&
            plan.passes[0].color[0].clear_color[3] == 0.25f,
        "1x surface inherited alpha=0.25 fill as LoadAction::kClear");
}

// 6. Realistic PGR4 mini-frame: shadow pass -> scene pass -> post pass -> UI/front buffer.
void TestPgr4MiniFrame() {
  RenderTargetTracker tracker;
  tracker.BeginFrame();
  uint32_t draw_id = 0;

  RegBuilder rb;
  // Pass 0: Shadow map (1024x1024 depth-only, 100 draws).
  rb.SetupSurface(1024, 1024, MSAASamples::k1X, 0, ColorRenderTargetFormat::k_8_8_8_8, 0,
                  DepthRenderTargetFormat::kD24FS8, true, true, EDRAMMode::kDepthOnly);
  tracker.RecordClear(rb.MakeClear(false, true, false, 0, 0, 0, 0, 1.0f));
  for (int i = 0; i < 100; ++i) tracker.RecordDraw(rb.MakeDraw(10, 0), draw_id++);
  pgr4::gfx::ResolveCall r_shadow{};
  r_shadow.state = rb.State();
  r_shadow.source = 4;
  r_shadow.width = 1024;
  r_shadow.height = 1024;
  RegBuilder::MakeDestFetch(r_shadow.dest_fetch, 0x05000000u, 1024, 1024,
                            TextureFormat::k_24_8_FLOAT);
  tracker.RecordResolve(r_shadow, 0);

  // Pass 1: Main 3D scene (1280x720 2x MSAA 7e3 at EDRAM base 0, depth at 512, 200 draws
  // flipping between 7e3 and 7e3_AS_16_16_16_16).
  rb.SetupSurface(1280, 720, MSAASamples::k2X, 0, ColorRenderTargetFormat::k_2_10_10_10_FLOAT, 512,
                  DepthRenderTargetFormat::kD24FS8, true, true);
  tracker.RecordClear(rb.MakeClear(true, true, true, 0.1f, 0.2f, 0.4f, 0.0f, 1.0f, 0));
  for (int i = 0; i < 200; ++i) {
    if (i == 120) {
      rb.SetupSurface(1280, 720, MSAASamples::k2X, 0,
                      ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16, 512,
                      DepthRenderTargetFormat::kD24FS8, true, false);
    }
    tracker.RecordDraw(rb.MakeDraw(20, 21), draw_id++);
  }
  pgr4::gfx::ResolveCall r_scene{};
  r_scene.state = rb.State();
  r_scene.source = 0;
  r_scene.width = 1280;
  r_scene.height = 720;
  r_scene.clear_color = true;
  r_scene.clear_depth = true;
  RegBuilder::MakeDestFetch(r_scene.dest_fetch, 0x06000000u, 1280, 720,
                            TextureFormat::k_16_16_16_16_FLOAT);
  tracker.RecordResolve(r_scene, 1);

  // Pass 2: Bloom downsample (320x180 1x RGBA16F at EDRAM base 0, 4 draws).
  rb.SetupSurface(320, 180, MSAASamples::k1X, 0, ColorRenderTargetFormat::k_16_16_16_16_FLOAT, 512,
                  DepthRenderTargetFormat::kD24FS8, false, false);
  tracker.RecordClear(rb.MakeClear(true, false, false, 0, 0, 0, 0));
  for (int i = 0; i < 4; ++i) tracker.RecordDraw(rb.MakeDraw(30, 31), draw_id++);
  pgr4::gfx::ResolveCall r_bloom{};
  r_bloom.state = rb.State();
  r_bloom.source = 0;
  r_bloom.width = 320;
  r_bloom.height = 180;
  RegBuilder::MakeDestFetch(r_bloom.dest_fetch, 0x07000000u, 320, 180,
                            TextureFormat::k_16_16_16_16_FLOAT);
  tracker.RecordResolve(r_bloom, 2);

  // Pass 3: Tone map + HUD (1280x720 1x 2_10_10_10 at EDRAM base 0, 50 draws) -> front buffer.
  rb.SetupSurface(1280, 720, MSAASamples::k1X, 0, ColorRenderTargetFormat::k_2_10_10_10, 512,
                  DepthRenderTargetFormat::kD24FS8, false, false);
  for (int i = 0; i < 50; ++i) tracker.RecordDraw(rb.MakeDraw(40, 41), draw_id++);
  pgr4::gfx::ResolveCall r_front{};
  r_front.state = rb.State();
  r_front.source = 0;
  r_front.width = 1280;
  r_front.height = 720;
  RegBuilder::MakeDestFetch(r_front.dest_fetch, 0x08000000u, 1280, 720,
                            TextureFormat::k_2_10_10_10);
  tracker.RecordResolve(r_front, 3);

  FramePlan plan = tracker.FinalizeFrame();
  CHECK(plan.stats.draws_recorded == 354u, "354 draws recorded");
  CHECK(plan.passes.size() == 4u, "354 draws collapsed into 4 render passes, got %zu",
        plan.passes.size());
  CHECK(plan.resolves.size() == 4u, "4 resolves");
  CHECK(plan.passes[1].depth.depth_store_action == StoreAction::kDontCare,
        "scene depth never resolved -> kDontCare");
  CHECK(plan.resolves[2].kind == ResolveKind::kDirectRender &&
            plan.resolves[3].kind == ResolveKind::kDirectRender,
        "bloom and front buffer 1x resolves use zero-copy direct render");
  std::printf("  PGR4 mini-frame: %u draws -> %u render passes, %u resolves "
              "(%u blit, %u compute, %u tile), %u memoryless surfaces\n",
              plan.stats.draws_recorded, plan.stats.render_passes, plan.stats.resolves_total,
              plan.stats.resolves_blit, plan.stats.resolves_compute,
              plan.stats.resolves_tile_folded, plan.stats.memoryless_surfaces);
}

// 7. Predicated-tile band clear coalescing, adjacent band resolve coalescing, and post-pass
//    tile MSAA resolve folding across an independent depth resolve (1280x720 2x MSAA pattern).
// What a pixel holds when the first draw of the pass runs: load action, then in-pass clears in order.
float ValueAt(const RenderPassPlan& p, bool depth, int x, int y, float loaded) {
  float v = loaded;
  if (depth && p.depth.depth_load_action == LoadAction::kClear) v = p.depth.clear_depth;
  if (!depth && p.color[0].load_action == LoadAction::kClear) v = p.color[0].clear_color[0];
  for (const PassCommand& c : p.commands) {
    if (c.kind != PassCommand::Kind::kPartialClear) break;
    const PartialClearOp& o = c.partial_clear;
    if (o.is_depth != depth || !(depth ? o.clear_depth : o.clear_color)) continue;
    if (x >= o.rect.x && y >= o.rect.y && x < o.rect.x + o.rect.width && y < o.rect.y + o.rect.height)
      v = depth ? o.depth_value : o.rgba[0];
  }
  return v;
}

// Merging and dropping clears must keep the result of doing them one by one.
void TestClearOrderIsKept() {
  uint32_t seed = 7;
  auto rnd = [&](uint32_t n) { return (seed = seed * 1664525u + 1013904223u) / 256u % n; };
  int wrong_color = 0, wrong_depth = 0;
  for (int run = 0; run < 4000; ++run) {
    RenderTargetTracker tracker;
    RegBuilder rb;
    rb.SetupSurface(64, 64, MSAASamples::k1X, 0, ColorRenderTargetFormat::k_8_8_8_8);
    tracker.BeginFrame();
    tracker.RecordClear(rb.MakeClear(true, true, true, 0, 0, 0, 1, 0.0f, 0));
    float color[4][4]{}, depth[4][4]{};
    const int n = 2 + int(rnd(6));
    for (int i = 0; i < n; ++i) {
      const bool whole = rnd(5) == 0, is_depth = rnd(2), stencil = rnd(2);
      const int x = whole ? 0 : int(rnd(4)), y = whole ? 0 : int(rnd(4));
      const int w = whole ? 4 : 1 + int(rnd(4 - x)), h = whole ? 4 : 1 + int(rnd(4 - y));
      const float v = float(rnd(3)) * 0.5f;
      tracker.RecordClear(rb.MakeClear(!is_depth, is_depth, is_depth && stencil, v, 0, 0, 1, v, 0,
                                       x * 16, y * 16, w * 16, h * 16));
      for (int yy = y; yy < y + h; ++yy)
        for (int xx = x; xx < x + w; ++xx) (is_depth ? depth : color)[yy][xx] = v;
    }
    tracker.RecordDraw(rb.MakeDraw(), 0);
    FramePlan plan = tracker.FinalizeFrame();
    for (int y = 0; y < 4; ++y)
      for (int x = 0; x < 4; ++x) {
        wrong_color += ValueAt(plan.passes.back(), false, x * 16 + 8, y * 16 + 8, -1) != color[y][x];
        wrong_depth += ValueAt(plan.passes.back(), true, x * 16 + 8, y * 16 + 8, -1) != depth[y][x];
      }
  }
  CHECK(wrong_color == 0, "%d wrong colour values", wrong_color);
  CHECK(wrong_depth == 0, "%d wrong depth values", wrong_depth);
}

// A whole clear of a depth surface larger than the open pass must reach all of it.
void TestMidPassClearOfLargerDepth() {
  RenderTargetTracker tracker;
  RegBuilder big, small;
  big.SetupSurface(64, 64, MSAASamples::k1X, 0, ColorRenderTargetFormat::k_8_8_8_8);
  small.SetupSurface(64, 32, MSAASamples::k1X, 256, ColorRenderTargetFormat::k_8_8_8_8);
  auto regs = [](pgr4::gfx::DrawCall d, uint64_t v) {
    d.state.regs.version = v;
    return d;
  };
  tracker.BeginFrame();
  tracker.RecordClear(big.MakeClear(true, true, true, 0, 0, 0, 1, 0.25f));
  tracker.RecordDraw(regs(big.MakeDraw(), 1), 0);
  tracker.RecordDraw(regs(small.MakeDraw(), 2), 1);
  tracker.RecordClear(big.MakeClear(false, true, true, 0, 0, 0, 0, 1.0f, 0, 0, 0, 64, 64));
  tracker.RecordDraw(regs(big.MakeDraw(), 1), 2);
  FramePlan plan = tracker.FinalizeFrame();
  const RenderPassPlan& last = plan.passes.back();
  CHECK(ValueAt(last, true, 8, 56, 0.25f) == 1.0f, "lower half keeps the old depth");
}

void TestPredicatedTileBandCoalescingAndTileFold() {
  RenderTargetTracker tracker;
  tracker.BeginFrame();
  RegBuilder rb;
  rb.SetupSurface(1280, 720, MSAASamples::k2X, 0, ColorRenderTargetFormat::k_2_10_10_10_FLOAT, 512,
                  DepthRenderTargetFormat::kD24FS8, true, true);

  // Two adjacent band clears: (0,0 1280x480) + (0,480 1280x240) -> coalesce into LoadAction::kClear!
  auto c_top = rb.MakeClear(true, true, true, 0.1f, 0.2f, 0.3f, 1.0f, 1.0f, 0);
  c_top.x = 0; c_top.y = 0; c_top.width = 1280; c_top.height = 480;
  auto c_bot = rb.MakeClear(true, true, true, 0.1f, 0.2f, 0.3f, 1.0f, 1.0f, 0);
  c_bot.x = 0; c_bot.y = 480; c_bot.width = 1280; c_bot.height = 240;
  tracker.RecordClear(c_top);
  tracker.RecordClear(c_bot);

  tracker.RecordDraw(rb.MakeDraw(1, 2), 0);

  // Depth resolve first, then two adjacent band color resolves (each with post-resolve clear).
  pgr4::gfx::ResolveCall rz{};
  rz.state = rb.State();
  rz.source = 4;
  rz.width = 1280;
  rz.height = 720;
  rz.dest_base = 0x11F68000u;
  RegBuilder::MakeDestFetch(rz.dest_fetch, 0x11F68000u, 1280, 720, TextureFormat::k_24_8_FLOAT);
  tracker.RecordResolve(rz, 0);

  pgr4::gfx::ResolveCall rc0{};
  rc0.state = rb.State();
  rc0.source = 0;
  rc0.src_x = 0; rc0.src_y = 0; rc0.width = 1280; rc0.height = 480;
  rc0.dst_x = 0; rc0.dst_y = 0;
  rc0.dest_base = 0x11838000u;
  rc0.sample_select = uint8_t(CopySampleSelect::k01);
  rc0.clear_color = true;
  rc0.clear_depth = true;
  RegBuilder::MakeDestFetch(rc0.dest_fetch, 0x11838000u, 1280, 720,
                            TextureFormat::k_16_16_16_16_FLOAT);
  tracker.RecordResolve(rc0, 1);

  pgr4::gfx::ResolveCall rc1 = rc0;
  rc1.src_y = 480; rc1.height = 240;
  rc1.dst_y = 480;
  tracker.RecordResolve(rc1, 2);

  FramePlan plan = tracker.FinalizeFrame();
  CHECK(plan.passes.size() == 1u,
        "non-overlapping post-resolve band clear must NOT insert bogus pass (got %zu passes)",
        plan.passes.size());
  CHECK(plan.passes[0].color[0].load_action == LoadAction::kClear &&
            plan.passes[0].depth.depth_load_action == LoadAction::kClear,
        "coalesced 480+240 band clears become LoadAction::kClear");
  CHECK(plan.passes[0].commands.size() == 1u &&
            plan.passes[0].commands[0].kind == PassCommand::Kind::kDraw,
        "zero partial-clear rectangles emitted");
  CHECK(plan.passes[0].color[0].has_tile_resolve &&
            plan.passes[0].color[0].store_action == StoreAction::kMultisampleResolve,
        "coalesced 1280x720 2x MSAA color resolve folded into hardware kMultisampleResolve");
  CHECK(tracker.GetSurface(plan.passes[0].color[0].surface)->memoryless_eligible,
        "1280x720 2x MSAA color surface becomes memoryless-eligible");
}

// 8. Mid-pass depth clear keeps color target in tile memory + prunes overwritten & dead trailing
//    depth clears, and provable_overwrite_mask downgrades kLoad -> kDontCare.
void TestMidPassDepthClear() {
  RenderTargetTracker tracker;
  tracker.BeginFrame();
  RegBuilder rb;
  rb.SetupSurface(1280, 720, MSAASamples::k1X, 0, ColorRenderTargetFormat::k_8_8_8_8, 600,
                  DepthRenderTargetFormat::kD24S8, true, true);
  tracker.RecordClear(rb.MakeClear(true, true, true, 0, 0, 0, 1, 1.0f, 0));
  tracker.RecordDraw(rb.MakeDraw(1, 2), 0);

  // Two consecutive full depth clears (first overwritten by second) + draw + dead trailing clear.
  tracker.RecordClear(rb.MakeClear(false, true, false, 0, 0, 0, 0, 0.0f, 0));
  tracker.RecordClear(rb.MakeClear(false, true, true, 0, 0, 0, 0, 1.0f, 0));
  tracker.RecordDraw(rb.MakeDraw(1, 2), 1);
  tracker.RecordClear(rb.MakeClear(false, true, true, 0, 0, 0, 0, 1.0f, 0));

  pgr4::gfx::ResolveCall r0{};
  r0.state = rb.State();
  r0.source = 0;
  r0.width = 1280;
  r0.height = 720;
  RegBuilder::MakeDestFetch(r0.dest_fetch, 0x09000000u, 1280, 720, TextureFormat::k_8_8_8_8);
  tracker.RecordResolve(r0, 0);

  // Next pass on same color surface keeps its contents.
  rb.SetupSurface(1280, 720, MSAASamples::k1X, 0, ColorRenderTargetFormat::k_8_8_8_8, 600,
                  DepthRenderTargetFormat::kD24S8, false, false);
  tracker.RecordDraw(rb.MakeDraw(3, 4), 2);
  tracker.RecordResolve(r0, 1);

  FramePlan plan = tracker.FinalizeFrame();
  CHECK(plan.passes.size() == 2u, "mid-pass depth clears did not split pass 0 (got %zu passes)",
        plan.passes.size());
  CHECK(plan.passes[0].commands.size() == 3u &&
            plan.passes[0].commands[0].kind == PassCommand::Kind::kDraw &&
            plan.passes[0].commands[1].kind == PassCommand::Kind::kPartialClear &&
            plan.passes[0].commands[2].kind == PassCommand::Kind::kDraw,
        "overwritten and dead trailing depth clears pruned cleanly (got %zu cmds)",
        plan.passes[0].commands.size());
  CHECK(plan.passes[1].color[0].load_action == LoadAction::kLoad, "old contents are loaded");
}

// A pass whose draws sample a texture must not have that texture as its resolve target.
void TestNoResolveIntoSampledTexture() {
  for (int mode = 0; mode < 3; ++mode) {  // 0 samples it, 1 samples another one, 2 slot unused
    RenderTargetTracker tracker;
    tracker.BeginFrame();
    RegBuilder rb;
    rb.SetupSurface(1280, 720, MSAASamples::k4X, 0, ColorRenderTargetFormat::k_8_8_8_8, 600,
                    DepthRenderTargetFormat::kD24S8, true, true);
    pgr4::gfx::ResolveCall res{};
    res.state = rb.State();
    res.sample_select = static_cast<uint32_t>(CopySampleSelect::k0123);
    res.dest_base = 0x02000000u;
    res.width = 1280;
    res.height = 720;
    RegBuilder::MakeDestFetch(res.dest_fetch, 0x02000000u, 1280, 720, TextureFormat::k_8_8_8_8);
    tracker.RecordDraw(rb.MakeDraw(), 0, 0xFu, 0u);
    RegBuilder::MakeDestFetch(rb.fetch + 3 * 6, mode == 1 ? 0x03000000u : 0x02000000u, 1280, 720,
                              TextureFormat::k_8_8_8_8);
    pgr4::gfx::DrawCall d = rb.MakeDraw();
    d.state.fetch.version = 2;
    tracker.RecordDraw(d, 1, 0xFu, mode == 2 ? 1u : 8u);
    tracker.RecordResolve(res, 0);
    FramePlan plan = tracker.FinalizeFrame();
    CHECK(plan.stats.resolves_tile_folded == (mode ? 1u : 0u), "mode %d folded %u", mode,
          plan.stats.resolves_tile_folded);
  }
}

void TestSwizzleResolveAndDirectResolve() {
  // 1. Hardware RB-swizzle resolve folding (PGR4_OPT_SWIZZLE_RESOLVE=1 vs =0):
  //    (a) 4x MSAA RGB10A2 with swap_rb=1 folds into kTileStoreAction (no compute pass!)
  //    (b) 1x RGBA8 with swap_rb=1 folds into kDirectRender (or kBlitCopy for mip levels)
  for (int enable = 0; enable <= 1; ++enable) {
    RenderTargetTracker tracker;
    tracker.SetSwizzleResolveEnabled(enable != 0);
    tracker.BeginFrame();
    RegBuilder rb;
    // Pass 0: 320x184 4x RGB10A2 -> swap_rb=1 average-all resolve (like P16/P17/P18 -> R16/R17/R18)
    rb.SetupSurface(320, 184, MSAASamples::k4X, 0, ColorRenderTargetFormat::k_2_10_10_10, 600,
                    DepthRenderTargetFormat::kD24FS8, true, true);
    tracker.RecordClear(rb.MakeClear(true, true, false, 0, 0, 0, 1));
    tracker.RecordDraw(rb.MakeDraw(), 0, 0x1u, 0u);
    pgr4::gfx::ResolveCall r_msaa{};
    r_msaa.state = rb.State();
    r_msaa.source = 0u;
    r_msaa.sample_select = static_cast<uint32_t>(CopySampleSelect::k0123);
    r_msaa.dest_base = 0x05000000u;
    r_msaa.width = 320;
    r_msaa.height = 184;
    RegBuilder::MakeDestFetch(r_msaa.dest_fetch, 0x05000000u, 320, 184,
                              TextureFormat::k_2_10_10_10);
    ResolveOverrides ov{};
    ov.valid = true;
    ov.sample_select = CopySampleSelect::k0123;
    ov.swap_rb = true;
    tracker.RecordResolve(r_msaa, 0, ov);

    // Pass 1: 200x200 1x RGBA8 -> swap_rb=1 full-level resolve (like P00 -> R00)
    rb.SetupSurface(200, 200, MSAASamples::k1X, 0, ColorRenderTargetFormat::k_8_8_8_8, 600,
                    DepthRenderTargetFormat::kD24FS8, false, false);
    tracker.RecordClear(rb.MakeClear(true, false, false, 0, 0, 0, 1));
    tracker.RecordDraw(rb.MakeDraw(), 1, 0x1u, 0u);
    pgr4::gfx::ResolveCall r_1x{};
    r_1x.state = rb.State();
    r_1x.source = 0u;
    r_1x.dest_base = 0x05100000u;
    r_1x.width = 200;
    r_1x.height = 200;
    RegBuilder::MakeDestFetch(r_1x.dest_fetch, 0x05100000u, 200, 200, TextureFormat::k_8_8_8_8);
    ResolveOverrides ov1{};
    ov1.valid = true;
    ov1.sample_select = CopySampleSelect::k0;
    ov1.swap_rb = true;
    tracker.RecordResolve(r_1x, 1, ov1);

    FramePlan plan = tracker.FinalizeFrame();
    CHECK((plan.resolves[0].kind == ResolveKind::kTileStoreAction) == (enable != 0),
          "4x swap_rb tile fold=%d matches switch=%d",
          int(plan.resolves[0].kind == ResolveKind::kTileStoreAction), enable);
    CHECK(plan.resolves[0].dest.rb_swapped == (enable != 0),
          "4x rb_swapped=%d matches switch=%d", int(plan.resolves[0].dest.rb_swapped), enable);
    CHECK((plan.resolves[1].kind == ResolveKind::kDirectRender) == (enable != 0),
          "1x swap_rb direct render=%d matches switch=%d",
          int(plan.resolves[1].kind == ResolveKind::kDirectRender), enable);
    CHECK(plan.resolves[1].dest.rb_swapped == (enable != 0),
          "1x rb_swapped=%d matches switch=%d", int(plan.resolves[1].dest.rb_swapped), enable);
  }

  // The front buffer and images with more levels keep the order the game asked for.
  for (int k = 0; k < 3; ++k) {
    RenderTargetTracker tracker;
    if (k == 0) tracker.BeginFrame(), tracker.FinalizeFrame(0x5200);  // known from the frame before
    tracker.BeginFrame();
    RegBuilder rb;
    rb.SetupSurface(256, 256, MSAASamples::k1X, 0, ColorRenderTargetFormat::k_8_8_8_8, 600,
                    DepthRenderTargetFormat::kD24FS8, false, false);
    tracker.RecordClear(rb.MakeClear(true, false, false, 0, 0, 0, 1));
    tracker.RecordDraw(rb.MakeDraw(), 0, 0x1u, 0u);
    pgr4::gfx::ResolveCall r{};
    r.state = rb.State();
    r.dest_base = 0x05200000u;
    r.width = r.height = 256;
    RegBuilder::MakeDestFetch(r.dest_fetch, 0x05200000u, 256, 256, TextureFormat::k_8_8_8_8);
    if (k == 2) {
      xenos::TextureFetch tf{};
      std::memcpy(&tf, r.dest_fetch, sizeof(tf));
      tf.mip_max_level = 3;
      tf.mip_address = 0x5300;
      std::memcpy(r.dest_fetch, &tf, sizeof(tf));
    }
    ResolveOverrides ov{};
    ov.valid = true;
    ov.sample_select = CopySampleSelect::k0;
    ov.swap_rb = true;
    tracker.RecordResolve(r, 0, ov);
    const FramePlan plan = tracker.FinalizeFrame(k == 2 ? 0u : 0x5200u);
    CHECK(!plan.resolves[0].dest.rb_swapped && plan.resolves[0].kind == ResolveKind::kComputeResolve,
          "case %d: red and blue exchanged by the copy", k);
  }

  // A partial copy follows the order of the image that is already there.
  {
    ResolvedImageRegistry reg;
    ResolveDestDesc d{};
    d.guest_address = 0x05400000u;
    d.width = d.height = d.host_width = d.host_height = 64;
    d.metal_format = MetalPixelFormat::kRGBA8Unorm;
    d.rb_swapped = true;
    bool made = false;
    reg.RegisterResolve(d, false, made);
    d.rb_swapped = false;
    reg.AdoptOrder(d, false);
    made = false;
    reg.RegisterResolve(d, false, made);
    CHECK(d.rb_swapped && !made, "a partial copy keeps the image");
  }

  // 2. Fullscreen RGB overwrite kDontCare (P39) + Direct-Render Zero-Copy 1x Resolve (P20 -> R22)
  for (int enable = 0; enable <= 1; ++enable) {
    RenderTargetTracker tracker;
    tracker.SetDirectResolveEnabled(enable != 0);
    tracker.BeginFrame();
    RegBuilder rb;
    rb.SetupSurface(1280, 720, MSAASamples::k1X, 0, ColorRenderTargetFormat::k_2_10_10_10_FLOAT,
                    600, DepthRenderTargetFormat::kD24FS8, true, false);
    // Pass 0 (like P20): clear s0, draw, resolve s0 -> 0x06000000 (RGBA16F)
    tracker.RecordClear(rb.MakeClear(true, false, false, 0, 0, 0, 1));
    tracker.RecordDraw(rb.MakeDraw(), 0, 0x1u, 0u);
    pgr4::gfx::ResolveCall r22{};
    r22.state = rb.State();
    r22.source = 0u;
    r22.dest_base = 0x06000000u;
    r22.width = 1280;
    r22.height = 720;
    RegBuilder::MakeDestFetch(r22.dest_fetch, 0x06000000u, 1280, 720,
                              TextureFormat::k_16_16_16_16_FLOAT);
    tracker.RecordResolve(r22, 0);

    // Pass 1 (like P39): reuse s0 with fullscreen opaque RGB overwrite -> resolve to front buffer 0x07000000
    DrawPassHints h{};
    h.valid = true;
    h.full_rgb_overwrite = true;
    h.reads_dst_alpha = false;
    tracker.RecordDraw(rb.MakeDraw(), 1, 0x1u, 0u, h);
    pgr4::gfx::ResolveCall r41{};
    r41.state = rb.State();
    r41.source = 0u;
    r41.dest_base = 0x07000000u;
    r41.width = 1280;
    r41.height = 720;
    RegBuilder::MakeDestFetch(r41.dest_fetch, 0x07000000u, 1280, 720, TextureFormat::k_2_10_10_10);
    tracker.RecordResolve(r41, 1);

    FramePlan plan = tracker.FinalizeFrame(0x07000000u >> 12);
    CHECK(plan.passes.size() == 2u, "2 passes");
    CHECK((plan.passes[1].color[0].load_action == LoadAction::kDontCare) == (enable != 0),
          "Pass 1 kDontCare=%d matches switch=%d",
          int(plan.passes[1].color[0].load_action == LoadAction::kDontCare), enable);
    CHECK(plan.passes[0].color[0].has_direct_resolve == (enable != 0),
          "Pass 0 direct resolve=%d matches switch=%d",
          int(plan.passes[0].color[0].has_direct_resolve), enable);
  }
}

}  // namespace

int main() {
  std::printf("Running render/metal/core Milestone 2 RT tracker tests...\n");
  TestClearMergingAndMemoryless();
  TestSurfaceReuseAndFormatChange();
  TestMSAATileResolveAndMemoryless();
  TestDepthAnd7e3Resolve();
  TestEdramFillPropagation();
  TestPgr4MiniFrame();
  TestClearOrderIsKept();
  TestMidPassClearOfLargerDepth();
  TestPredicatedTileBandCoalescingAndTileFold();
  TestMidPassDepthClear();
  TestNoResolveIntoSampledTexture();
  TestSwizzleResolveAndDirectResolve();
  if (g_failures == 0) {
    std::printf("ALL PASSED (%d checks)\n", g_checks);
    return 0;
  }
  std::fprintf(stderr, "FAILED: %d / %d checks failed\n", g_failures, g_checks);
  return 1;
}
