#include "live.h"

#ifdef PGR4_METAL
#include "../../render/metal/core/frame_pacer.h"
#include "guest_state.h"
#include "settings.h"

#include <rex/kernel/heap.h>

#include <mach-o/dyld.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>

namespace pgr4::gfx {
namespace {

constexpr uint32_t kPhysicalSize = 512u << 20;

double NowMs() {
  return std::chrono::duration<double, std::milli>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

struct Timer {
  double& sum;
  double begin = NowMs();
  explicit Timer(double& s) : sum(s) {}
  ~Timer() { sum += NowMs() - begin; }
};

double TargetSeconds() {
  return metal::FrameSeconds(StartRate().fps, metal::display_rate.load(std::memory_order_relaxed));
}

std::atomic<Live*> g_live{nullptr};  // never freed: a game thread may be inside it at exit

}  // namespace

Live* LiveRenderer() { return g_live.load(std::memory_order_acquire); }

bool StartLive(rex::kernel::GuestAddressSpace& space, void* layer, uint32_t width, uint32_t height,
               const std::string& cache_dir) {
  if (const char* e = std::getenv("PGR4_LIVE"); e && *e == '0') return false;
  auto live = std::make_unique<Live>();
  if (!live->Start(space, layer, width, height, cache_dir)) return false;
  g_live.store(live.release(), std::memory_order_release);
  return true;
}

void StopLive(bool title_loaded) {
  if (Live* live = g_live.exchange(nullptr)) live->Stop(title_loaded);
}

void Live::Stop(bool title_loaded) {
  std::lock_guard<std::mutex> lock(calls_);
  if (!backend_) return;
  backend_.reset();
  if (watch_ && title_loaded) space_->UnregisterPhysicalMemoryInvalidationCallback(watch_);
  if (log_) std::fclose(log_);
  watch_ = nullptr, log_ = nullptr;
}

bool Live::Start(rex::kernel::GuestAddressSpace& space, void* layer, uint32_t width,
                 uint32_t height, const std::string& cache_dir) {
  space_ = &space;
  physical_ = space.GetPhysicalMembase();
  page_ = std::max(4096u, uint32_t(getpagesize()));
  pages_ = kPhysicalSize / page_;
  armed_ = std::make_unique<std::atomic<uint8_t>[]>(pages_);
  known_.assign(4096, {});
  BackendConfig config;
  config.metal_layer = layer;
  config.memory = {physical_, kPhysicalSize};
  config.render_width = width, config.render_height = height;
  config.pipeline_cache_dir = cache_dir;
  const char* pacer = std::getenv("PGR4_PACER");
  config.pace = pace_ = layer && !(pacer && *pacer == '0');
  char program[4096];
  uint32_t room = sizeof program;
  if (!_NSGetExecutablePath(program, &room)) {
    const std::filesystem::path folder = std::filesystem::path(program).parent_path();
    config.shader_list = (folder / "shader_list.bin").string();
    std::error_code ec;
    std::filesystem::create_directories(cache_dir, ec);
    UseVertexLayouts((folder / "vertex_layouts.txt").string(),
                     (std::filesystem::path(cache_dir) / "vertex_layouts.txt").string());
  }
  const Settings settings = LoadSettings(SettingsPath());
  const std::filesystem::path pack = HdPackPath(settings, SettingsPath());
  if (std::error_code ec; std::filesystem::is_regular_file(pack, ec)) config.hd_pack = pack.string();
  backend_ = CreateMetalBackend();
  if (!backend_ || !backend_->Init(config)) {
    std::fprintf(stderr, "PGR4 live: the Metal renderer did not start\n");
    return false;
  }
  backend_->SetGraphics(settings.graphics);
  watch_ = space.RegisterPhysicalMemoryInvalidationCallback(OnWrite, this);
  if (const char* path = std::getenv("PGR4_LIVE_LOG")) log_ = std::fopen(path, "w");
  start_ = second_ = last_swap_ = NowMs();
  std::fprintf(stderr, "PGR4 live: Metal renderer, %ux%u, pages of %u\n", width, height, page_);
  return true;
}

// Any thread, inside the fault of the write. Only notes the pages.
std::pair<uint32_t, uint32_t> Live::OnWrite(void* self, uint32_t start, uint32_t length, bool) {
  Live& live = *static_cast<Live*>(self);
  if (!length || start >= kPhysicalSize) return {start, length};
  const uint32_t end = start + std::min(length, kPhysicalSize - start);
  const uint32_t first = start / live.page_, last = (end - 1) / live.page_ + 1;
  bool any = false;
  for (uint32_t p = first; p < last; ++p) any |= live.armed_[p].exchange(0) != 0;
  if (any) {
    std::lock_guard<std::mutex> lock(live.written_mutex_);
    live.written_.push_back({first, last});
    live.generation_.fetch_add(1);
    live.any_written_.store(true, std::memory_order_release);
  }
  return {first * live.page_, (last - first) * live.page_};
}

void Live::Drain() {
  if (!any_written_.load(std::memory_order_acquire)) return;
  {
    std::lock_guard<std::mutex> lock(written_mutex_);
    draining_.clear();
    draining_.swap(written_);
    any_written_.store(false, std::memory_order_release);
  }
  std::sort(draining_.begin(), draining_.end());
  for (size_t i = 0; i < draining_.size();) {
    uint32_t first = draining_[i].first, last = draining_[i].second;
    for (++i; i < draining_.size() && draining_[i].first <= last; ++i)
      last = std::max(last, draining_[i].second);
    faulted_ += last - first;
    // A page also covers its neighbours. A rendered image stays unless a page inside it was written.
    uint32_t begin = first * page_;
    const uint32_t end = last * page_;
    std::vector<std::pair<uint32_t, uint32_t>> keep;
    for (const auto& [address, bytes] : resolved_) {
      const uint32_t stop = address + bytes;
      if (address >= end || stop <= begin) continue;
      const uint32_t inner = (address + page_ - 1) / page_, outer = stop / page_;
      if (std::max(inner, first) >= std::min(outer, last)) keep.push_back({address, stop});
    }
    std::sort(keep.begin(), keep.end());
    for (const auto& [a, b] : keep) {
      if (a > begin) Invalidate(begin, a - begin);
      begin = std::max(begin, b);
    }
    if (end > begin) Invalidate(begin, end - begin);
  }
}

void Live::Invalidate(uint32_t address, uint32_t size) {
  ++invalidations_;
  backend_->Invalidate(address, size);
}

// Before the backend reads a range: from here on every change to it is noticed. The game keeps
// writing to pages that earlier draws of the same frame used, so checking once a frame is not enough.
void Live::Ensure(const MemoryRange& r) {
  if (!r.size || r.address >= kPhysicalSize) return;
  const uint32_t size = std::min(r.size, kPhysicalSize - r.address);
  const uint64_t key = uint64_t(r.address) << 32 | size;
  Known& known = known_[(key * 0x9E3779B97F4A7C15ull) >> 52];
  const uint32_t generation = generation_.load(std::memory_order_acquire);
  if (known.key == key && known.generation == generation) return;
  const uint32_t last = (r.address + size - 1) / page_ + 1;
  for (uint32_t p = r.address / page_; p < last;) {
    if (armed_[p].load(std::memory_order_relaxed)) {
      ++p;
      continue;
    }
    uint32_t q = p;
    for (; q < last && !armed_[q].load(std::memory_order_relaxed); ++q) armed_[q].store(1);
    space_->EnablePhysicalMemoryAccessCallbacks(p * page_, (q - p) * page_, true, false);
    p = q;
  }
  known = {key, generation};
}

void Live::EnsureGen(const MemoryRange& r, uint32_t generation) {
  if (!r.size || r.address >= kPhysicalSize) return;
  const uint32_t size = std::min(r.size, kPhysicalSize - r.address);
  const uint64_t key = uint64_t(r.address) << 32 | size;
  Known& known = known_[(key * 0x9E3779B97F4A7C15ull) >> 52];
  if (known.key == key && known.generation == generation) return;
  const uint32_t last = (r.address + size - 1) / page_ + 1;
  for (uint32_t p = r.address / page_; p < last;) {
    if (armed_[p].load(std::memory_order_relaxed)) {
      ++p;
      continue;
    }
    uint32_t q = p;
    for (; q < last && !armed_[q].load(std::memory_order_relaxed); ++q) armed_[q].store(1);
    space_->EnablePhysicalMemoryAccessCallbacks(p * page_, (q - p) * page_, true, false);
    p = q;
  }
  known = {key, generation};
}

void Live::Draw(const DrawCall& call, const std::vector<MemoryRange>& reads) {
  static const bool opt_hooks = [] {
    const char* e = std::getenv("PGR4_OPT_HOOKS");
    return !(e && *e == '0');
  }();
  std::lock_guard<std::mutex> lock(calls_);
  if (!backend_) return;
  if (opt_hooks && !log_) {
    // Skip ~19,000 steady_clock::now() calls/frame when PGR4_LIVE_LOG is off, and load
    // `generation_` once per draw instead of once per memory range.
    Drain();
    const uint32_t gen = generation_.load(std::memory_order_acquire);
    for (const MemoryRange& r : reads) EnsureGen(r, gen);
    backend_->Draw(call);
    return;
  }
  {
    Timer t(watch_ms_);
    Drain();
    for (const MemoryRange& r : reads) Ensure(r);
  }
  Timer t(draw_ms_);
  backend_->Draw(call);
}

void Live::Clear(const ClearCall& call) {
  std::lock_guard<std::mutex> lock(calls_);
  if (!backend_) return;
  backend_->Clear(call);
}

void Live::Resolve(const ResolveCall& call, uint32_t dest_bytes) {
  std::lock_guard<std::mutex> lock(calls_);
  if (!backend_) return;
  Drain();
  const uint32_t a = call.dest_base, b = a + dest_bytes;
  std::erase_if(resolved_, [&](const auto& r) {
    return r.first != a && r.first < b && a < r.first + r.second;
  });
  resolved_[a] = dest_bytes;
  backend_->Resolve(call);
}

void Live::Prepare(std::vector<uint32_t> ucode, uint64_t hash, bool pixel) {
  std::lock_guard<std::mutex> lock(new_shaders_mutex_);
  new_shaders_.push_back({std::move(ucode), hash, pixel});
}

uint32_t Live::PresentInterval(uint32_t guest) {
  constexpr uint32_t kImmediate = 0x80000000;  // D3DPRESENT_INTERVAL_IMMEDIATE
  interval_.store(guest == 4 ? 3 : guest == 2 ? 2 : 1, std::memory_order_relaxed);
  return pace_ ? kImmediate : guest;
}

void Live::SetGraphics(const GraphicsSettings& graphics) {
  std::lock_guard<std::mutex> lock(graphics_mutex_);
  new_graphics_ = graphics;
  graphics_changed_.store(true, std::memory_order_release);
}

void Live::Swap(SwapCall call) {
  call.interval = interval_.load(std::memory_order_relaxed);
  call.seconds = call.interval == 1 ? float(TargetSeconds()) : 0;
  std::lock_guard<std::mutex> lock(calls_);
  if (!backend_) return;
  if (graphics_changed_.load(std::memory_order_acquire)) {
    std::lock_guard<std::mutex> graphics_lock(graphics_mutex_);
    graphics_changed_.store(false, std::memory_order_relaxed);
    backend_->SetGraphics(new_graphics_);
  }
  if (auto overlay = overlays_.Next()) backend_->SetOverlay(std::move(overlay));
  std::vector<NewShader> shaders;
  {
    std::lock_guard<std::mutex> shader_lock(new_shaders_mutex_);
    shaders.swap(new_shaders_);
  }
  for (const NewShader& s : shaders)
    backend_->PrepareShader({s.hash, s.ucode.data(), uint32_t(s.ucode.size())}, s.pixel);
  {
    Timer t(watch_ms_);
    Drain();
  }
  {
    Timer t(swap_ms_);
    backend_->Swap(call);
  }
  ++frame_, ++frames_;
  Report();
}

void Live::Report() {
  const double now = NowMs();
  const double took = now - last_swap_;
  worst_ms_ = std::max(worst_ms_, took);
  last_swap_ = now;
  const BackendStats s = backend_->Stats();
  const bool sixty = interval_.load(std::memory_order_relaxed) == 1;
  const double target = TargetSeconds();
  if (log_ && took > (!sixty ? 42 : target > 0 ? 1500 * target : 25)) {
    std::fprintf(log_, "SLOW %.2f s frame %llu: %.1f ms | draw %.1f (translate %.1f, %u new) watch %.1f swap %.1f "
                 "| new pso %u tex %u | untile %.1f submit %.1f pace %.1f | encode %.1f gpu-wait %.1f screen-wait %.1f "
                 "gpu %.1f\n", (now - start_) / 1000, (unsigned long long)frame_, took,
                 draw_ms_ - before_[0], s.translate_ms - last_stats_.translate_ms,
                 s.shaders_translated - last_stats_.shaders_translated, watch_ms_ - before_[1],
                 swap_ms_ - before_[2], s.pipelines_built - last_stats_.pipelines_built,
                 s.textures_loaded - last_stats_.textures_loaded, s.untile_ms - last_stats_.untile_ms,
                 s.submit_wait_ms - last_stats_.submit_wait_ms, s.pace_wait_ms - last_stats_.pace_wait_ms,
                 s.encode_ms - last_stats_.encode_ms, s.gpu_wait_ms - last_stats_.gpu_wait_ms,
                 s.drawable_wait_ms - last_stats_.drawable_wait_ms, s.gpu_ms);
  }
  last_stats_ = s;
  before_[0] = draw_ms_, before_[1] = watch_ms_, before_[2] = swap_ms_;
  skipped_ += s.skipped_draws;
  static const char* shots = std::getenv("PGR4_SHOT_DIR");
  if (shots && frame_ % 10 == 0) {
    const std::filesystem::path want = std::filesystem::path(shots) / "want";
    std::error_code ec;
    if (std::filesystem::exists(want, ec)) {
      std::string name;
      { std::ifstream(want) >> name; }
      std::filesystem::remove(want, ec);
      std::vector<uint8_t> rgba;
      uint32_t w = 0, h = 0;
      if (!name.empty() && backend_->ReadFrame(rgba, w, h)) {
        if (std::FILE* f = std::fopen((std::filesystem::path(shots) / (name + ".ppm")).c_str(), "wb")) {
          std::fprintf(f, "P6\n%u %u\n255\n", w, h);
          for (size_t i = 0; i + 3 < rgba.size(); i += 4) std::fwrite(&rgba[i], 1, 3, f);
          std::fclose(f);
        }
      }
    }
  }
  if (now - second_ < 1000) return;
  if (log_) {
    const double n = frames_;
    std::fprintf(log_,
                 "%.0f s  %u fps  worst %.1f  draws %u passes %u skipped %u | draw %.2f watch %.2f "
                 "swap %.2f gpu %.2f ms | pages %.0f inval %.0f | pso %u tex %u "
                 "| shown %llu late %llu pace %.2f | submit %.2f encode %.2f gpu-wait %.2f screen-wait %.2f\n",
                 (now - start_) / 1000, frames_, worst_ms_, s.draws, s.passes, skipped_,
                 draw_ms_ / n, watch_ms_ / n, swap_ms_ / n, s.gpu_ms, faulted_ / n,
                 invalidations_ / n, s.pipelines_built,
                 s.textures_loaded, (unsigned long long)(s.shown - second_stats_.shown),
                 (unsigned long long)(s.late - second_stats_.late),
                 (s.pace_wait_ms - second_stats_.pace_wait_ms) / n,
                 (s.submit_wait_ms - second_stats_.submit_wait_ms) / n,
                 (s.encode_ms - second_stats_.encode_ms) / n, (s.gpu_wait_ms - second_stats_.gpu_wait_ms) / n,
                 (s.drawable_wait_ms - second_stats_.drawable_wait_ms) / n);
    if (time::checkGame) {
      const time::GameTime game = time::ReadGame();
      const double wall = (now - second_) / 1000;
      std::fprintf(log_, "TIME wall %.3f s  game %.3f s  ratio %.3f | race steps %llu = %.3f s  ratio %.3f "
                   "| clock updates %llu | asked %g display %u shown %.1f fps\n",
                   wall, game.seconds - game_.seconds, (game.seconds - game_.seconds) / wall,
                   (unsigned long long)(game.steps - game_.steps), (game.steps - game_.steps) / 60.0,
                   (game.steps - game_.steps) / 60.0 / wall,
                   (unsigned long long)(game.updates - game_.updates), StartRate().fps,
                   metal::display_rate.load(), (s.shown - second_stats_.shown) / wall);
      game_ = game;
    }
    std::fflush(log_);
    second_stats_ = s;
  }
  before_[0] = before_[1] = before_[2] = 0;
  second_ = now, frames_ = 0, worst_ms_ = draw_ms_ = swap_ms_ = watch_ms_ = 0;
  faulted_ = invalidations_ = skipped_ = 0;
}

}  // namespace pgr4::gfx

#else

namespace pgr4::gfx {
Live* LiveRenderer() { return nullptr; }
}  // namespace pgr4::gfx

#endif
