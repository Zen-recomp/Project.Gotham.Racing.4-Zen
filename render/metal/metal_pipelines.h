// Metal shader translator cache, async pipeline compiler, saved pipeline list,
// MTLDepthStencilState cache, and built-in present / partial-clear utility pipelines (macOS 14+).
#pragma once

#import <Metal/Metal.h>

#include <memory>
#include <pthread/qos.h>
#include "core/pipeline_queue.h"
#include "core/rt_tracker.h"

namespace pgr4::metal {

struct DepthStencilStateDescHasher {
  size_t operator()(const DepthStencilStateDesc& d) const {
    return static_cast<size_t>(d.Hash());
  }
};

struct PresentUniforms {
  float scale[2];
  float offset[2];
  float gamma;
  float exp_scale;  // 1.0f normally; exp2(exp_bias) when folding final resolve into present
  uint32_t flags;   // bit 0: swap_rb, bit 1: clamp_unorm (NaN -> 0, [0, 1]), bit 2: `edge` on all sides
  float edge;       // pixels at the left and top (1 at the right and bottom) that repeat their neighbour, 0 = none
};
static_assert(sizeof(PresentUniforms) == 32);

struct PartialClearUniforms {
  float color[4];
  float rect_ndc[4];  // min_x, min_y, max_x, max_y in NDC [-1, 1]
  float depth;
  float pad[3];
};
static_assert(sizeof(PartialClearUniforms) == 48);

class MetalPipelineCache {
 public:
  MetalPipelineCache() = default;
  ~MetalPipelineCache();

  bool Init(id<MTLDevice> device, const std::string& cache_dir, bool sync_mode);
  void Shutdown();

  // THREADS. Game thread: Translate, Prepare, SetSceneMsaa. Encode thread: RequestPipeline,
  // GetPipeline, GetOrWaitPipeline, PruneUnusedMsaaPipelines, the depth-stencil, present and clear
  // getters. Init before both, Shutdown after both have stopped. Counters: any thread. A returned
  // TranslatedShader stays valid until Shutdown.

  // BackendConfig::shader_list. Call before Init.
  void SetShaderList(const std::string& path) { shader_list_path_ = path; }
  // IBackend::PrepareShader.
  void Prepare(const pgr4::gfx::ShaderRef& ref, bool pixel) { queue_->Prepare(ref, pixel); }
  // Game thread: prewarm listed main-scene pipelines for `msaa` (0 = 2x default, else 1, 2, 4)
  // in the background so switching MSAA does not freeze the race.
  void SetSceneMsaa(uint8_t msaa) {
    if (queue_) queue_->SetSceneMsaa(msaa);
  }
  // Encode thread: release PSOs for main-scene MSAA sample counts that no longer match `keep_msaa`
  // (call after the GPU has completed frames using the previous sample count).
  void PruneUnusedMsaaPipelines(uint8_t keep_msaa);
  // Progress counts terminal pipeline jobs (including failures) in the union
  // of the app list and saved cache. Missing inputs remain outstanding.
  void PrepareProgress(uint32_t* done, uint32_t* total) const {
    if (queue_) return queue_->PrepareProgress(done, total);
    if (done) *done = 0;
    if (total) *total = 0;
  }

  // Translates (or retrieves cached translation of) a guest shader on the render thread.
  // Safe to call only while ShaderRef::ucode is valid (inside Draw()).
  // Optional precomputed_opts_hash avoids re-hashing ShaderOptions when DrawStateCache already did.
  const TranslatedShader* Translate(const pgr4::gfx::ShaderRef& ref,
                                    const pgr4::gfx::ShaderOptions& opts,
                                    uint64_t precomputed_opts_hash = 0);

  // Requests compilation of a pipeline state object (warms it on background workers).
  // In sync_mode, compiles synchronously and returns the PSO.
  // In async mode, returns cached PSO if ready or enqueues on worker pool and returns nil.
  id<MTLRenderPipelineState> RequestPipeline(const PipelineStateDesc& desc,
                                             const TranslatedShader& vs,
                                             const TranslatedShader* ps);

  // Fast lookup of an already-compiled PSO (returns nil if still compiling or failed).
  id<MTLRenderPipelineState> GetPipeline(const PipelineStateDesc& desc);

  // Guaranteed pipeline retrieval for draw encoding: returns cached PSO immediately if ready,
  // waits for any in-flight async build of `desc` to finish, or compiles synchronously on miss.
  // Returns nil ONLY if shader/PSO compilation genuinely failed (never skips for still-compiling).
  id<MTLRenderPipelineState> GetOrWaitPipeline(const PipelineStateDesc& desc,
                                               const TranslatedShader& vs,
                                               const TranslatedShader* ps);

  // Blocks until all queued async pipeline builds complete.
  void WaitForPending();

  // Cached depth-stencil state (built synchronously; creation takes microseconds).
  id<MTLDepthStencilState> GetDepthStencilState(const DepthStencilStateDesc& desc);

  // Utility pipelines for Swap() presentation and in-pass partial clears.
  id<MTLRenderPipelineState> GetPresentPipeline(MTLPixelFormat out_format);
  id<MTLSamplerState> PresentSampler() const { return present_sampler_; }

  id<MTLRenderPipelineState> GetPartialClearPipeline(const MTLPixelFormat color_formats[4],
                                                     MTLPixelFormat depth_format,
                                                     MTLPixelFormat stencil_format,
                                                     uint32_t sample_count,
                                                     uint8_t color_write_mask);
  id<MTLDepthStencilState> GetPartialClearDepthStencil(bool clear_depth, bool clear_stencil);

  uint32_t ShadersTranslated() const { return queue_ ? queue_->ShadersTranslated() : 0; }
  double TranslateMs() const { return queue_ ? queue_->TranslateMs() : 0; }
  uint32_t PipelinesBuilt() const { return queue_ ? queue_->PipelinesBuilt() : 0; }

 private:
  struct Compiler {
    using Function = id<MTLFunction>;
    using Pipeline = id<MTLRenderPipelineState>;
    struct Priority {
      pthread_override_t token;
      ~Priority();
    };
    void Background();
    Priority Boost(pthread_t worker);
    gfx::ShaderResult Translate(const uint32_t* words, uint32_t count, const gfx::ShaderOptions& options);
    Function Compile(const TranslatedShader& shader, gfx::ShaderStage stage);
    Pipeline Build(const PipelineStateDesc& desc, Function vs, Function ps);
    id<MTLDevice> device = nil;
    bool one_test_product = true;
  };
  Compiler compiler_;
  std::unique_ptr<PipelineQueue<Compiler>> queue_;
  std::string shader_list_path_;
  // Finished work, looked up per draw without the queue's lock. Game thread only, encode thread only.
  std::unordered_map<ShaderCacheKey, const TranslatedShader*, ShaderCacheKeyHasher> known_shaders_;
  std::unordered_map<PipelineStateDesc, id<MTLRenderPipelineState>, PipelineStateDescHasher>
      known_pipelines_;
  id<MTLDevice> device_ = nil;

  // Encode-thread-only DSS and utility caches.
  std::unordered_map<DepthStencilStateDesc, id<MTLDepthStencilState>, DepthStencilStateDescHasher>
      dss_cache_;
  id<MTLLibrary> util_lib_ = nil;
  id<MTLSamplerState> present_sampler_ = nil;
  std::unordered_map<uint64_t, id<MTLRenderPipelineState>> present_psos_;
  std::unordered_map<uint64_t, id<MTLRenderPipelineState>> clear_psos_;
  id<MTLDepthStencilState> clear_dss_[4] = {nil, nil, nil, nil};
};

}  // namespace pgr4::metal
