// The contract between the three parts of the native Metal renderer.
//
//   game hooks --DrawCall/ClearCall/ResolveCall/SwapCall--> IBackend
//   IBackend     --ucode + ShaderOptions--------------------> TranslateShader
//
// Plain C++20, no platform headers. All values are host-endian unless a comment says otherwise.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace pgr4::gfx {

// ---------------------------------------------------------------- guest side

// The console's 512 MB of physical memory. Contents are big-endian, as the game wrote them.
// Every address below is a physical byte offset into it, also inside the fetch constants of
// ResolveCall and SwapCall (the hooks translate them; mask the low bits that hold other fields).
//
// LIFETIME: the game may overwrite vertices, indices, constants and shader code as soon as the
// call returns, long before the GPU runs. So Draw() must copy the vertex and index ranges it uses
// (into a ring buffer, reused while a range is unchanged) and must not let the GPU read `physical`
// directly. Bind the ring as kBufferMemory and patch the address in the uploaded copy of the vertex
// fetch constant; the shaders notice no difference. Textures may be read later, on another thread,
// but before the frame is submitted, and Invalidate() marks them stale.
struct GuestMemory {
  uint8_t* physical = nullptr;
  uint64_t size = 512ull << 20;
};

// Data that rarely changes between draws. Same version = same contents, so uploads can be reused.
struct ConstantBlock {
  const uint32_t* data = nullptr;  // valid only during the call
  uint64_t version = 0;
};

struct ShaderRef {
  uint64_t hash = 0;  // opaque and stable; 0 = no shader
  const uint32_t* ucode = nullptr;
  uint32_t dwords = 0;
};

// GPU registers 0x2000..0x2FFF: read register r as regs.data[r - 0x2000].
// Names and bit fields: the toolkit's rex/xenos/register_table.inc and register.h.
struct GuestState {
  ConstantBlock regs;
  ConstantBlock vs_float;     // 256 float4 (registers 0x4000..0x43FF)
  ConstantBlock ps_float;     // 256 float4 (registers 0x4400..0x47FF)
  ConstantBlock bool_loop;    // 8 bool dwords, then 32 loop dwords (registers 0x4900..0x4927)
  ConstantBlock fetch;        // 192 dwords (registers 0x4800..0x48BF): 32 texture or 96 vertex slots
};

enum class IndexFormat : uint8_t { kNone, k16, k32 };

struct DrawCall {
  GuestState state;
  ShaderRef vs;
  ShaderRef ps;               // hash 0 for depth-only draws
  uint32_t primitive = 0;     // xenos::PrimitiveType value
  uint32_t count = 0;         // indices, or vertices when index_format is kNone
  IndexFormat index_format = IndexFormat::kNone;
  uint32_t index_address = 0;
  uint32_t index_endian = 0;  // xenos::Endian value
  int32_t base_vertex = 0;     // added to every index; the first vertex when not indexed
};

// The game draws in EDRAM tiles; the hooks undo that. Each draw arrives once, for the full surface.
// One call per rectangle; width 0 = the whole surface.
struct ClearCall {
  GuestState state;
  uint32_t color_mask = 0;    // bit n = colour target n
  bool depth = false, stencil = false;
  float rgba[4] = {};
  float depth_value = 0;
  uint32_t stencil_value = 0;
  int32_t x = 0, y = 0, width = 0, height = 0;
};

// Copy a render target into guest texture memory (EDRAM resolve).
struct ResolveCall {
  GuestState state;
  uint32_t source = 0;        // 0..3 colour target, 4 depth
  uint32_t sample_select = 0; // xenos::CopySampleSelect: 0..3 one sample, 4..5 average 2, 6 average all
  int32_t exp_bias = 0;       // colour only: values are multiplied by 2^exp_bias
  int32_t src_x = 0, src_y = 0, width = 0, height = 0;
  uint32_t dest_base = 0;     // physical address of the destination level and slice
  uint32_t dest_fetch[6] = {};  // texture fetch constant of the destination
  int32_t dst_x = 0, dst_y = 0;
  uint32_t dst_level = 0, dst_slice = 0;
  bool clear_color = false, clear_depth = false;  // after the copy; depth includes stencil
  float rgba[4] = {};
  float depth_value = 0;
  uint32_t stencil_value = 0;
};

struct SwapCall {
  uint32_t front_fetch[6] = {};  // texture fetch constant of the front buffer
  uint32_t width = 1280, height = 720;
  uint32_t interval = 1;         // 60ths of a second the frame should stay: 1 = 60 fps, 2 = 30 fps
  float seconds = 0;             // above 60 fps: the time a frame should stay instead, 1/120 = 120 fps. 0 = `interval`
};

// ---------------------------------------------------------------- Metal backend

// What the player chose. The defaults give the game's own picture.
struct GraphicsSettings {
  enum class Upscaler : uint8_t { kBilinear, kMetalFXSpatial };
  float render_scale = 1;        // 0.5..3 times the game's 1280x720
  uint8_t msaa = 0;              // samples of the main scene: 0 = the game's, 1, 2, 4
  uint8_t anisotropy = 0;        // 0 = the game's, 1..16
  Upscaler upscaler = Upscaler::kBilinear;
  bool hd_textures = true;       // use BackendConfig::hd_pack, when there is one
};

// One frame of the settings menu, drawn over the picture in the drawable's own pixels. Plain data:
// the backend does not know ImGui.
struct OverlayFrame {
  struct Vertex { float x, y, u, v; uint32_t rgba; };   // rgba: R in the lowest byte, not premultiplied
  struct Command {
    uint64_t texture;                                   // an id of `textures`, now or in an earlier frame
    uint32_t first_index, index_count, base_vertex;
    float clip[4];                                      // left, top, right, bottom, in display units
  };
  struct Texture {                                      // creates or replaces the whole texture; no pixels = delete it
    uint64_t id;
    uint32_t width, height;
    std::vector<uint8_t> rgba;
  };
  float display_width = 0, display_height = 0;          // the units of positions and clips
  std::vector<Vertex> vertices;
  std::vector<uint16_t> indices;
  std::vector<Command> commands;
  std::vector<Texture> textures;
};

struct BackendConfig {
  void* metal_layer = nullptr;   // CAMetalLayer*, null = off screen
  GuestMemory memory;
  uint32_t render_width = 1280, render_height = 720;
  bool pace = false;             // Swap() returns when the display is ready for the next frame. The game
                                 // must not wait for vblanks as well. Needs metal_layer
  std::string pipeline_cache_dir;  // the player's own cache, read and written
  std::string hd_pack;             // the player's HD texture pack (textures_hd.pak). Empty or missing = none
  std::string shader_list;         // read only, comes with the app: which shader variants and pipelines the
                                   // game needs (hashes and state, no code). Empty or missing = none
};

struct BackendStats {
  double gpu_ms = 0;
  uint32_t draws = 0, passes = 0, pipelines_built = 0, textures_loaded = 0;
  uint32_t shaders_translated = 0;  // since Init, and the time they took
  double translate_ms = 0;
  uint32_t skipped_draws = 0;    // must be 0 for a correct frame; log the reason once per cause
  uint64_t shown = 0, late = 0;  // since Init: frames on the display, and those half an interval late
  double pace_wait_ms = 0;       // since Init: time Swap() waited for the display
  // Since Init, to tell slow frames apart. The first two are inside Swap(), the others on the encode thread.
  double untile_ms = 0, submit_wait_ms = 0;  // unpacking textures; waiting for the encode thread
  double encode_ms = 0, gpu_wait_ms = 0, drawable_wait_ms = 0;  // own work; waiting for the GPU, for the screen
};

class IBackend {
 public:
  virtual ~IBackend() = default;
  // All calls come from one render thread, in guest order.
  virtual bool Init(const BackendConfig&) = 0;
  virtual void Draw(const DrawCall&) = 0;
  virtual void Clear(const ClearCall&) = 0;
  virtual void Resolve(const ResolveCall&) = 0;
  virtual void Swap(const SwapCall&) = 0;
  // A shader the game has loaded and may draw with later; ucode is only valid during the call. Starts
  // translating and compiling in the background. Render thread, returns quickly, repeats are harmless.
  virtual void PrepareShader(const ShaderRef&, bool /*pixel*/) {}
  // Render thread, at any time; used from the next Swap on.
  virtual void SetGraphics(const GraphicsSettings&) {}
  // Render thread: drawn over the frame of the next Swap only. Null = nothing. Texture changes always count.
  virtual void SetOverlay(std::shared_ptr<const OverlayFrame>) {}
  // The CPU wrote this physical range: cached textures and buffers from it are stale.
  virtual void Invalidate(uint32_t address, uint32_t size) = 0;
  // Frames started, and finished by the GPU. The hooks use them to pace the game.
  virtual uint64_t SubmittedFrame() const = 0;
  virtual uint64_t CompletedFrame() const = 0;
  // Last presented image as tightly packed RGBA8, for comparing with the reference renderer.
  virtual bool ReadFrame(std::vector<uint8_t>& rgba, uint32_t& width, uint32_t& height) = 0;
  virtual BackendStats Stats() const = 0;
};

std::unique_ptr<IBackend> CreateMetalBackend();

// ---------------------------------------------------------------- shader translator

enum class ShaderStage : uint8_t { kVertex, kPixel };
enum class TextureKind : uint8_t { k2D, k2DArray, k3D, kCube };

// Everything that changes the generated code. Part of the cache key with the ucode hash.
struct ShaderOptions {
  ShaderStage stage = ShaderStage::kVertex;
  uint32_t program_cntl = 0;       // SQ_PROGRAM_CNTL
  uint32_t interpolator_count = 16;
  bool rect_list = false;          // vertex: emit 4 strip corners per 3 guest vertices
  bool point_sprite = false;       // vertex: emit 4 strip corners per guest point
                                   // pixel: also set it when points are drawn and param_gen_pos is used
  uint8_t clip_planes = 0;         // vertex: bit n = write [[clip_distance]] for clip_plane[n]
  uint8_t param_gen_pos = 0xFF;    // pixel: register that receives the pixel parameters, 0xFF = none
                                   // (SQ_CONTEXT_MISC.param_gen_pos if SQ_PROGRAM_CNTL.param_gen)
  uint16_t centroid_mask = 0;      // pixel: bit n = interpolator n is sampled at the centroid
  uint8_t alpha_func = 7;          // pixel: xenos::CompareFunction, 7 = always (no test)
  uint8_t color_targets = 1;       // pixel: bit n = target n is bound
  uint8_t float10_targets = 0;     // pixel: bit n = target n is 2_10_10_10 float. Clamp what is returned for it,
                                   // after color_scale: rgb to 0..31.875, alpha to 0..1, NaN to 0
  TextureKind texture_kind[32] = {};
  uint8_t texture_signs[32] = {};  // 2 bits per component, xenos::TextureSign. The backend returns signed
                                   // components as signed; the shader handles biased and gamma
};

struct TextureBinding {
  uint8_t fetch_slot = 0;          // 0..31
  uint8_t metal_index = 0;         // [[texture(n)]] and [[sampler(n)]]
  TextureKind kind = TextureKind::k2D;
  // Sampler overrides of the instruction, raw values; the defaults mean "from the fetch constant".
  // One slot fetched with two different overrides gets two bindings.
  uint8_t mag_filter = 3, min_filter = 3, mip_filter = 3;  // xenos::TextureFilter
  uint8_t aniso_filter = 7;                                // xenos::AnisoFilter
};

struct ShaderResult {
  bool ok = false;
  std::string error;               // names the instruction that could not be translated
  std::string msl;                 // complete source, entry point "vs_main" or "ps_main"
  std::vector<TextureBinding> textures;
  uint32_t vertex_fetch_slots[3] = {};  // bit mask over the 96 vertex slots
  uint32_t color_exports = 0;      // bit n = writes target n
  bool writes_depth = false, kills = false, uses_memexport = false;
  uint32_t interpolators_used = 0; // bit mask
  // The float constants the shader reads, packed: entry n of kBufferFloat is guest constant
  // float_constant_map[n]. An empty map = guest order (all 256, needed for relative addressing).
  uint32_t float_constants = 256;  // float4 entries to upload, may be 0
  std::vector<uint8_t> float_constant_map;
};

ShaderResult TranslateShader(const uint32_t* ucode, uint32_t dwords, const ShaderOptions&);

// Buffer slots, the same in both stages.
inline constexpr uint32_t kBufferSystem = 0;     // SystemConstants
inline constexpr uint32_t kBufferFloat = 1;      // float4[float_constants] of this stage
inline constexpr uint32_t kBufferBoolLoop = 2;   // uint[40]
inline constexpr uint32_t kBufferFetch = 3;      // uint[192]
inline constexpr uint32_t kBufferMemory = 4;     // guest physical memory, bytes, big-endian

// Vertices are pulled: the vertex shader reads the fetch constant and guest memory itself, using
// [[vertex_id]] as the guest index (the backend supplies host-endian index buffers; Metal's
// vertex_id already includes base_vertex). There is no MTLVertexDescriptor.
// Filled by the backend from the registers. Layout is identical in C++ and MSL.
struct SystemConstants {
  float ndc_scale[4];              // clip.xyz = pos.xyz * scale.xyz + offset.xyz * pos.w
  float ndc_offset[4];
  uint32_t vte_flags;              // bit 0: xy already divided by w, 1: z already divided, 2: w is 1/w
  float alpha_ref;
  float point_size[2];             // default full width and height in guest pixels
  float color_scale[4];            // 2^exponent bias of targets 0..3
  float texture_scale[2];          // host render size / guest size, for pixel positions
  float point_ndc_per_pixel[2];    // 2 / viewport size; corner offset = +-0.5 * size * this * pos.w
  float clip_plane[6][4];          // distance n = dot(position exported by the guest, clip_plane[n]),
                                   // before vte_flags and ndc_scale; registers 0x2388..0x239F
};
static_assert(sizeof(SystemConstants) == 176);

}  // namespace pgr4::gfx
