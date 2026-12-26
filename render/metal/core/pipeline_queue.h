// Shared by the Metal adapter and CPU tests. Template handles let ARC own
// actual Metal objects without casts, platform headers or another link target.
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>

#include "hd_shader.h"
#include "pipeline_cache_io.h"

namespace pgr4::metal {
struct TranslatedShader {
  ShaderCacheKey key{};
  gfx::ShaderResult result{};
  uint32_t fixed_size_textures = 0;  // bit n = [[texture(n)]] cannot be an HD one (hd_shader.h)
};

// Compiler supplies Function and Pipeline handles (empty = failure), Translate,
// Compile, Build and two thread hooks, Background and scoped Boost.
template <class Compiler>
class PipelineQueue {
  using Function = typename Compiler::Function;
  using Pipeline = typename Compiler::Pipeline;
  using Clock = std::chrono::steady_clock;
  using Save = std::function<bool(const PipelineCacheManifest&)>;
  using Lock = std::unique_lock<std::mutex>;
  using Priority = decltype(std::declval<Compiler&>().Boost(std::declval<std::thread::native_handle_type>()));
  struct Variant;
  struct State;
  struct Source {
    std::vector<uint32_t> words;
    std::vector<Variant*> variants;
  };
  // Workers never wait on other workers. Only ready nodes enter the queue.
  // Translation -> function -> every dependent pipeline, including depth-only.
  struct Job {
    enum Phase { Dormant, Queued, Running, Finished } phase = Dormant;
    Variant* variant = nullptr;
    State* state = nullptr;
    std::list<Job*>::iterator place;
    uint32_t owner = UINT32_MAX;  // UINT32_MAX for work claimed by a caller
    bool urgent = false;
  };
  struct Variant {
    TranslatedShader shader;
    gfx::ShaderOptions options;
    Source* source = nullptr;
    Job translate, compile;
    Function function{};
    // Options cover all 32 texture slots, also those the shader never samples, so several variants can
    // have the same source. The first one owns the only compile job and the function.
    Variant* owner = this;
    std::vector<Variant*> same{this};  // of an owner: all variants with its source
    std::vector<State*> users;
    uint32_t saved = UINT32_MAX;
  };
  struct State {
    PipelineStateDesc desc;
    Variant* vs = nullptr;
    Variant* ps = nullptr;
    Job build;
    Pipeline pipeline{};
    bool listed = false, saved = false, msaa_clone = false;
  };

 public:
  explicit PipelineQueue(Compiler& compiler) : compiler_(compiler) {}
  ~PipelineQueue() { Shutdown(); }
  PipelineQueue(const PipelineQueue&) = delete;
  PipelineQueue& operator=(const PipelineQueue&) = delete;

  // Before Start: one compiled function for all variants with the same source.
  void SetShareFunctions(bool on) { share_ = on; }

  // Before Start: work that a frame waits for never runs at background priority, and a shader is
  // compiled from its first draw on instead of from the end of that frame.
  void SetUrgentBoost(bool on) { urgent_boost_ = on; }

  void StartFiles(const std::string& dir, const std::string& list_path, bool sync,
                  Clock::time_point deadline) {
    PipelineCacheManifest saved, list;
    auto load = [](const std::string& path, PipelineCacheManifest& m, bool app) {
      std::error_code ec;
      if (path.empty() || (!std::filesystem::exists(path, ec) && !ec)) return;
      if (!LoadPipelineCacheManifest(path, m, app) || !cache_io::Valid(m, app)) {
        m = {};
        std::fprintf(stderr, "pgr4-metal: ignoring invalid or outdated %s\n",
                     app ? "shader list" : "pipeline cache");
      }
    };
    load(list_path, list, true);
    Save save;
    if (!dir.empty()) {
      std::error_code ec;
      std::filesystem::create_directories(dir, ec);
      auto path = (std::filesystem::path(dir) / "pgr4_pipelines.bin").string();
      load(path, saved, false);
      save = [path](const auto& m) { return SavePipelineCacheManifest(path, m); };
    }
    Start(std::move(saved), list, std::move(save), sync,
          std::clamp(std::thread::hardware_concurrency() / 2u, 2u, 4u), deadline);
  }

  // Start once before publication. In-memory entry point for tests and tools.
  void Start(PipelineCacheManifest saved, const PipelineCacheManifest& list, Save save = {},
             bool sync = false, unsigned count = 2,
             Clock::time_point deadline = Clock::time_point::min()) {
    Lock lock(mutex_);
    sync_ = sync;
    save_ = std::move(save);
    variants_.reserve(saved.shaders.size() + list.shaders.size() + 128);
    states_.reserve(saved.pipelines.size() + list.pipelines.size() + 128);
    for (auto& s : saved.shaders) {
      Variant& v = Ensure(s.Key(), s.options);
      v.shader.result = std::move(static_cast<gfx::ShaderResult&>(s));
      v.translate.phase = Job::Finished;
      Publish(v);
    }
    for (auto& s : list.shaders) Ensure(s.Key(), s.options);
    for (auto* m : {static_cast<const PipelineCacheManifest*>(&saved), &list}) {
      for (auto& p : m->pipelines) {
        auto& d = p.desc;
        State& s = Link(d, variants_.at({d.vs_hash, d.vs_options_hash}),
                        d.ps_hash ? &variants_.at({d.ps_hash, d.ps_options_hash}) : nullptr);
        if (!s.listed) {
          s.listed = true;
          ++total_;
        }
        if (m == &saved) {
          s.saved = true;
          completed_.push_back(&s);
        }
      }
    }
    raised_.resize(std::max(1u, count));
    for (unsigned i = 0; i < std::max(1u, count); ++i)
      workers_.emplace_back([this, i] { Worker(i); });
    if (save_) writer_ = std::thread([this] { Writer(); });
    if (!saved.pipelines.empty()) changed_.wait_until(lock, deadline, [&] { return Idle(); });
  }

  void Prepare(const gfx::ShaderRef& ref, bool pixel) {
    if (!ref.hash || !ref.ucode || !ref.dwords) return;
    Lock lock(mutex_);
    if (!closing_) Supply(sources_[pixel][ref.hash], ref);
  }

  const TranslatedShader* Translate(const gfx::ShaderRef& ref, const gfx::ShaderOptions& o,
                                    uint64_t hash = 0) {
    if (!ref.hash) return nullptr;
    ShaderCacheKey key{ref.hash, hash ? hash : HashShaderOptions(o)};
    Lock lock(mutex_);
    if (closing_) return nullptr;
    Variant& v = Ensure(key, o);
    if (v.translate.phase == Job::Dormant && v.source->words.empty()) {
      if (!ref.ucode || !ref.dwords) return nullptr;
      Supply(*v.source, ref);
    }
    Finish(v.translate, lock);
    // Drawn, but no pipeline uses it yet: the encode thread will ask for one when the frame is recorded.
    if (urgent_boost_ && !sync_ && !closing_ && v.shader.result.ok && v.users.empty()) {
      Promote(v.owner->compile);
      Schedule(v.owner->compile);
    }
    return &v.shader;
  }

  Pipeline GetPipeline(const PipelineStateDesc& d) {
    Lock lock(mutex_);
    auto it = states_.find(d);
    return it == states_.end() ? Pipeline{} : it->second.pipeline;
  }
  Pipeline RequestPipeline(const PipelineStateDesc& d, const TranslatedShader& vs,
                           const TranslatedShader* ps) {
    return Request(d, vs, ps, sync_);
  }
  Pipeline GetOrWaitPipeline(const PipelineStateDesc& d, const TranslatedShader& vs,
                             const TranslatedShader* ps) {
    return Request(d, vs, ps, true);
  }
  void WaitForPending() {
    Lock lock(mutex_);
    changed_.wait(lock, [&] { return Idle(); });
  }
  void PrepareProgress(uint32_t* done, uint32_t* total) const {
    Lock lock(mutex_);
    if (done) *done = done_;
    if (total) *total = total_;
  }
  uint32_t ShadersTranslated() const { return translations_.load(std::memory_order_relaxed); }
  double TranslateMs() const { return translate_ns_.load(std::memory_order_relaxed) / 1e6; }
  uint32_t PipelinesBuilt() const { return built_.load(std::memory_order_relaxed); }
  uint32_t Failures() const { return failed_.load(std::memory_order_relaxed); }

  // Requirement 6: prewarm main-scene pipelines for `msaa` (0 = game default 2x, else 1, 2, 4)
  // in the background by cloning the listed/default 2x PipelineStateDescs and sharing their
  // already-compiled shader Variant functions. Safe from any thread.
  void SetSceneMsaa(uint8_t msaa) {
    if (msaa != 0u && msaa != 1u && msaa != 2u && msaa != 4u) {
      msaa = (msaa >= 4u) ? 4u : (msaa >= 2u ? 2u : 1u);
    }
    Lock lock(mutex_);
    if (closing_) return;
    active_scene_msaa_ = msaa;
    const uint8_t target = (msaa == 0u) ? 2u : msaa;

    // Collect source 2x non-clone pipelines first so Link() insertions cannot invalidate iteration.
    std::vector<State*> sources;
    sources.reserve(states_.size());
    for (auto& [d, s] : states_) {
      if (!s.msaa_clone && d.sample_count == 2u) {
        sources.push_back(&s);
      }
    }
    for (State* src : sources) {
      if (target == 2u) {
        if (src->build.phase == Job::Dormant) {
          for (Variant* v : {src->vs, src->ps}) {
            if (v && v->translate.phase == Job::Finished && v->shader.result.ok) {
              Schedule(v->owner->compile);
            }
          }
          Check(*src);
        }
      } else {
        PipelineStateDesc cloned = src->desc;
        cloned.sample_count = target;
        State& dst = Link(cloned, *src->vs, src->ps, true);
        if (dst.build.phase == Job::Dormant) {
          Check(dst);
        }
      }
    }
  }

  // Requirement 5: releases Pipeline handles for main-scene MSAA sample counts that no longer
  // match `keep_msaa` (0 = 2x, else 1, 2, 4). Call after the GPU is done with frames using the
  // old sample count. Returns the PipelineStateDescs whose handles were released so callers can
  // evict them from thread-local fast lookup maps.
  std::vector<PipelineStateDesc> PruneUnusedMsaaPipelines(uint8_t keep_msaa) {
    const uint8_t keep = (keep_msaa == 0u) ? 2u : keep_msaa;
    std::vector<PipelineStateDesc> pruned;
    Lock lock(mutex_);
    for (auto& [d, s] : states_) {
      const bool stale_clone = s.msaa_clone && d.sample_count != keep;
      const bool stale_default_2x = !s.msaa_clone && d.sample_count == 2u && keep != 2u;
      if (!stale_clone && !stale_default_2x) continue;
      if (s.build.phase == Job::Queued) {
        ready_.erase(s.build.place);
        s.build.phase = Job::Dormant;
        s.build.urgent = false;
      } else if (s.build.phase == Job::Finished) {
        if (s.pipeline) {
          s.pipeline = Pipeline{};
          pruned.push_back(d);
        }
        s.build.phase = Job::Dormant;
        s.build.urgent = false;
      }
    }
    return pruned;
  }

  size_t LivePipelineCount() const {
    Lock lock(mutex_);
    size_t n = 0;
    for (const auto& [d, s] : states_) {
      if (s.pipeline) ++n;
    }
    return n;
  }

  void Shutdown() {
    // Seal admission, drain already admitted work (including dependencies
    // discovered during drain), then flush on the writer. Missing inputs never
    // count as outstanding jobs. Storage lives until destruction.
    std::call_once(shutdown_, [&] {
      {
        Lock lock(mutex_);
        closing_ = true;
        wake_.notify_all();
        changed_.wait(lock, [&] { return Idle(); });
        wake_.notify_all();
        flush_.notify_one();
      }
      for (auto& t : workers_) t.join();
      if (writer_.joinable()) writer_.join();
    });
  }

 private:
  bool Idle() const { return ready_.empty() && !running_; }
  Variant& Ensure(ShaderCacheKey key, const gfx::ShaderOptions& o) {
    auto [it, fresh] = variants_.try_emplace(key);
    Variant& v = it->second;
    if (fresh) {
      v.shader.key = key;
      v.options = o;
      v.translate.variant = v.compile.variant = &v;
      v.source = &sources_[o.stage == gfx::ShaderStage::kPixel][key.ucode_hash];
      v.source->variants.push_back(&v);
      if (!v.source->words.empty()) Schedule(v.translate);
    }
    return v;
  }
  void Supply(Source& source, const gfx::ShaderRef& ref) {
    if (!source.words.empty()) return;
    source.words.assign(ref.ucode, ref.ucode + ref.dwords);
    for (auto v : source.variants) Schedule(v->translate);
  }
  State& Link(const PipelineStateDesc& desc, Variant& vs, Variant* ps, bool msaa_clone = false) {
    auto [it, fresh] = states_.try_emplace(desc);
    State& s = it->second;
    if (fresh) {
      s.desc = desc;
      s.vs = &vs;
      s.ps = ps;
      s.msaa_clone = msaa_clone;
      s.build.state = &s;
      for (Variant* v : {&vs, ps})
        if (v) {
          v->users.push_back(&s);
          if (v->translate.phase == Job::Finished && v->shader.result.ok) Schedule(v->owner->compile);
        }
      const uint8_t target = (active_scene_msaa_ == 0u) ? 2u : active_scene_msaa_;
      const bool skip_build = !msaa_clone && desc.sample_count == 2u && target != 2u;
      if (!skip_build) {
        Check(s);
      }
      // If a default 2x listed/native pipeline is linked while another scene MSAA is active,
      // automatically prewarm the matching active_scene_msaa_ clone too.
      if (skip_build) {
        PipelineStateDesc cloned = desc;
        cloned.sample_count = target;
        Link(cloned, vs, ps, true);
      }
    }
    return s;
  }

  void Schedule(Job& j) {
    if (j.phase != Job::Dormant) return;
    j.phase = Job::Queued;
    j.place = ready_.insert(j.urgent ? ready_.begin() : ready_.end(), &j);
    wake_.notify_one();
  }
  void Promote(Job& j) {
    if (j.urgent) return;
    j.urgent = true;
    if (j.phase == Job::Queued) ready_.splice(ready_.begin(), ready_, j.place);
    if (j.phase == Job::Running) Raise(j);
  }
  // The worker that runs `j` keeps the higher priority until the job is done.
  void Raise(const Job& j) {
    if (!urgent_boost_ || j.owner == UINT32_MAX || raised_[j.owner]) return;
    raised_[j.owner].reset(new Priority(compiler_.Boost(workers_[j.owner].native_handle())));
  }
  void Check(State& s) {
    if (s.build.phase != Job::Dormant) return;
    const uint8_t keep = (active_scene_msaa_ == 0u) ? 2u : active_scene_msaa_;
    const bool stale_msaa =
        (s.msaa_clone && s.desc.sample_count != keep) ||
        (!s.msaa_clone && s.desc.sample_count == 2u && keep != 2u);
    if (stale_msaa && !s.build.urgent) return;
    bool ready = true;
    for (Variant* v : {s.vs, s.ps})
      if (v) {
        if ((v->translate.phase == Job::Finished && !v->shader.result.ok) ||
            (v->owner->compile.phase == Job::Finished && !v->owner->function)) {
          s.build.phase = Job::Finished;
          if (s.listed) ++done_;
          ++failed_;
          return;
        }
        ready &= v->translate.phase == Job::Finished && v->owner->compile.phase == Job::Finished;
      }
    if (ready) Schedule(s.build);
  }

  Pipeline Request(const PipelineStateDesc& d, const TranslatedShader& vs,
                   const TranslatedShader* ps, bool wait) {
    Lock lock(mutex_);
    if (closing_) return {};
    auto it = states_.find(d);
    if (it != states_.end() && it->second.build.phase == Job::Finished) return it->second.pipeline;
    if (vs.key != ShaderCacheKey{d.vs_hash, d.vs_options_hash} || bool(ps) != bool(d.ps_hash) ||
        (ps && ps->key != ShaderCacheKey{d.ps_hash, d.ps_options_hash})) {
      ++failed_;
      return {};
    }
    State& s = it != states_.end()
                   ? it->second
                   : Link(d, variants_.at(vs.key), ps ? &variants_.at(ps->key) : nullptr);
    if (s.build.phase == Job::Dormant) {
      for (Variant* v : {s.vs, s.ps}) {
        if (v && v->translate.phase == Job::Finished && v->shader.result.ok) Schedule(v->owner->compile);
      }
      Check(s);
    }
    for (Variant* v : {s.vs, s.ps})
      if (v) Promote(v->owner->compile);
    Promote(s.build);
    if (wait) {
      // Claim queued work directly. A worker that already owns it is boosted
      // until completion. No worker blocks on another worker's function.
      for (Variant* v : {s.vs, s.ps})
        if (v && s.build.phase != Job::Finished) Finish(v->owner->compile, lock);
      Finish(s.build, lock);
    }
    return s.pipeline;
  }

  void Finish(Job& j, Lock& lock) {
    if (j.phase == Job::Queued) Run(j, UINT32_MAX, lock);
    if (j.phase == Job::Running) {
      auto done = [&] { return j.phase == Job::Finished; };
      if (j.owner != UINT32_MAX) {
        [[maybe_unused]] auto override = compiler_.Boost(workers_[j.owner].native_handle());
        changed_.wait(lock, done);
      } else {
        changed_.wait(lock, done);
      }
    }
  }
  void Worker(unsigned i) {
    compiler_.Background();
    Lock lock(mutex_);
    for (;;) {
      wake_.wait(lock, [&] { return !ready_.empty() || (closing_ && Idle()); });
      if (ready_.empty()) return;
      Run(*ready_.front(), i, lock);
    }
  }

  void Run(Job& j, unsigned owner, Lock& lock) {
    ready_.erase(j.place);
    ++running_;
    j.owner = owner;
    j.phase = Job::Running;
    if (j.urgent) Raise(j);
    Variant* v = j.variant;
    State* s = j.state;
    const bool translate = v && &j == &v->translate;
    lock.unlock();
    Function function{};
    Pipeline pipeline{};
    gfx::ShaderResult result;
    auto begin = Clock::now();
    try {
      if (translate) {
        auto& words = v->source->words;
        result = compiler_.Translate(words.data(), uint32_t(words.size()), v->options);
      } else if (v) {
        function = compiler_.Compile(v->shader, v->options.stage);
      } else {
        pipeline = compiler_.Build(s->desc, s->vs->owner->function,
                                   s->ps ? s->ps->owner->function : Function{});
      }
    } catch (const std::exception& e) {
      std::fprintf(stderr, "pgr4-metal: shader job failed: %s\n", e.what());
    } catch (...) {
      std::fprintf(stderr, "pgr4-metal: shader job failed\n");
    }
    if (translate) {
      translate_ns_ +=
          std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - begin).count();
      ++translations_;
    }
    lock.lock();
    j.phase = Job::Finished;
    if (owner != UINT32_MAX) raised_[owner].reset();
    --running_;
    if (translate) {
      v->shader.result = std::move(result);
      if (v->shader.result.ok) {
        Publish(*v);
        Dirty();
        if (!v->users.empty()) Schedule(v->owner->compile);
      } else
        ++failed_;
    } else if (v) {
      v->function = std::move(function);
      if (!v->function) ++failed_;
    } else {
      const uint8_t keep = (active_scene_msaa_ == 0u) ? 2u : active_scene_msaa_;
      const bool stale_msaa =
          (s->msaa_clone && s->desc.sample_count != keep) ||
          (!s->msaa_clone && s->desc.sample_count == 2u && keep != 2u);
      if (stale_msaa && owner != UINT32_MAX) {
        // Discarded in-flight background build from a previous MSAA setting (never leaks).
        s->pipeline = Pipeline{};
        s->build.phase = Job::Dormant;
        s->build.urgent = false;
      } else {
        s->pipeline = std::move(pipeline);
        if (s->listed) ++done_;
        if (s->pipeline) {
          ++built_;
          if (!s->saved && !s->msaa_clone) {
            s->saved = true;  // once, also when an anti-aliasing switch builds it again
            completed_.push_back(s);
            Dirty();
          }
        } else {
          ++failed_;
        }
      }
    }
    // A new variant whose source is compiled already has nothing left to wait for.
    if (translate && (!v->shader.result.ok || v->owner->compile.phase == Job::Finished))
      for (State* dependent : v->users) Check(*dependent);
    if (v && !translate)
      for (Variant* twin : v->same)
        for (State* dependent : twin->users) Check(*dependent);
    changed_.notify_all();
    if (closing_ && Idle()) wake_.notify_all();
  }

  void Publish(Variant& v) {
    v.shader.fixed_size_textures = FixedSizeTextures(v.shader.result.msl);
    if (share_) {
      const bool pixel = v.options.stage == gfx::ShaderStage::kPixel;
      Variant* first = by_source_[pixel].try_emplace(v.shader.result.msl, &v).first->second;
      if (first != &v) {
        v.owner = first;
        first->same.push_back(&v);
      }
    }
    v.saved = uint32_t(published_.size());
    published_.push_back(&v);
  }
  void Dirty() {
    if (save_ && !dirty_) {
      dirty_ = true;
      flush_.notify_one();
    }
  }
  void Writer() {
    compiler_.Background();
    Lock lock(mutex_);
    for (;;) {
      auto drained = [&] { return closing_ && Idle(); };
      flush_.wait(lock, [&] { return dirty_ || drained(); });
      if (!dirty_) return;
      // Coalesce bursts, but keep taking checkpoints during a long warm-up.
      flush_.wait_for(lock, std::chrono::seconds(1), drained);
      dirty_ = false;
      auto shaders = published_;
      auto pipelines = completed_;
      lock.unlock();
      PipelineCacheManifest m;
      m.shaders.reserve(shaders.size());
      for (auto v : shaders)
        m.shaders.emplace_back(v->shader.key.ucode_hash, v->options, v->shader.result);
      for (auto s : pipelines)
        m.pipelines.push_back({s->desc, s->vs->saved, s->ps ? s->ps->saved : UINT32_MAX});
      if (!save_(m)) std::fprintf(stderr, "pgr4-metal: pipeline cache save failed\n");
      lock.lock();
    }
  }

  Compiler& compiler_;
  mutable std::mutex mutex_;
  std::condition_variable wake_, changed_, flush_;
  std::once_flag shutdown_;
  bool sync_ = false, closing_ = false, dirty_ = false, share_ = false, urgent_boost_ = false;
  uint8_t active_scene_msaa_ = 0;
  uint32_t running_ = 0, total_ = 0, done_ = 0;
  std::atomic<uint32_t> translations_{0}, built_{0}, failed_{0};
  std::atomic<int64_t> translate_ns_{0};
  // unordered_map retains addresses on rehash. Entries are never erased.
  std::unordered_map<uint64_t, Source> sources_[2];
  std::unordered_map<ShaderCacheKey, Variant, ShaderCacheKeyHasher> variants_;
  std::unordered_map<std::string_view, Variant*> by_source_[2];  // views of finished translations
  std::unordered_map<PipelineStateDesc, State, PipelineStateDescHasher> states_;
  std::list<Job*> ready_;
  std::vector<std::thread> workers_;
  std::vector<std::unique_ptr<Priority>> raised_;  // by worker
  Save save_;
  std::thread writer_;
  std::vector<Variant*> published_;
  std::vector<State*> completed_;
};
}  // namespace pgr4::metal
