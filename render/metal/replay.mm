// Plays a recorded frame through the Metal backend, off screen, and reports times and the picture.
//   replay <capture> <out.ppm> [frames] [frames per second, 0 = as fast as possible] [cache folder]
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "../capture.h"

using namespace pgr4::gfx;
using Clock = std::chrono::steady_clock;

namespace {
double Ms(Clock::time_point a) {
  return std::chrono::duration<double, std::milli>(Clock::now() - a).count();
}

// Passes every call on and adds up the time spent inside the backend.
struct Timed final : IBackend {
  IBackend& b;
  double record = 0, invalidate = 0, swap = 0;
  uint32_t invalidations = 0;
  explicit Timed(IBackend& backend) : b(backend) {}
  template <class F>
  void Time(double& sum, F&& f) {
    const auto t = Clock::now();
    f();
    sum += Ms(t);
  }
  bool Init(const BackendConfig& c) override { return b.Init(c); }
  void Draw(const DrawCall& c) override { Time(record, [&] { b.Draw(c); }); }
  void Clear(const ClearCall& c) override { Time(record, [&] { b.Clear(c); }); }
  void Resolve(const ResolveCall& c) override { Time(record, [&] { b.Resolve(c); }); }
  void Swap(const SwapCall& c) override { Time(swap, [&] { b.Swap(c); }); }
  void Invalidate(uint32_t a, uint32_t n) override {
    ++invalidations;
    Time(invalidate, [&] { b.Invalidate(a, n); });
  }
  uint64_t SubmittedFrame() const override { return b.SubmittedFrame(); }
  uint64_t CompletedFrame() const override { return b.CompletedFrame(); }
  bool ReadFrame(std::vector<uint8_t>& p, uint32_t& w, uint32_t& h) override {
    return b.ReadFrame(p, w, h);
  }
  BackendStats Stats() const override { return b.Stats(); }
};

void Print(const char* name, std::vector<double> v) {
  if (v.empty()) return;
  std::sort(v.begin(), v.end());
  std::printf("%-22s median %6.2f  95%% %6.2f  worst %6.2f ms\n", name, v[v.size() / 2],
              v[v.size() * 95 / 100], v.back());
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) return 1;
  const int frames = argc > 3 ? std::atoi(argv[3]) : 60;
  const double fps = argc > 4 ? std::atof(argv[4]) : 0;
  FrameCapture cap;
  std::string error;
  if (!cap.Load(argv[1], &error)) return std::printf("%s\n", error.c_str()), 1;
  const size_t bytes = 512u << 20;
  void* memory = nullptr;
  if (posix_memalign(&memory, size_t(getpagesize()), bytes)) return 1;
  std::fill_n(static_cast<uint8_t*>(memory), bytes, uint8_t(0));

  auto backend = CreateMetalBackend();
  BackendConfig cfg;
  cfg.memory = {static_cast<uint8_t*>(memory), bytes};
  if (argc > 5) cfg.pipeline_cache_dir = argv[5];
  auto t = Clock::now();
  if (!backend || !backend->Init(cfg)) return std::printf("Init failed\n"), 1;
  std::printf("start %.0f ms\n", Ms(t));
  if (const char* scale = std::getenv("PGR4_REPLAY_SCALE")) {
    GraphicsSettings graphics;
    graphics.render_scale = float(std::atof(scale));
    if (const char* msaa = std::getenv("PGR4_REPLAY_MSAA")) graphics.msaa = std::atoi(msaa);
    backend->SetGraphics(graphics);
  }

  Timed timed(*backend);
  std::vector<double> record, swap, gpu;
  const auto begin = Clock::now();
  auto measured = begin;
  constexpr int kWarm = 10;
  for (int i = 0; i < frames + kWarm; ++i) {
    if (i == kWarm) measured = Clock::now();
    timed.record = timed.swap = timed.invalidate = 0, timed.invalidations = 0;
    cap.Replay(timed, static_cast<uint8_t*>(memory));
    const BackendStats s = timed.Stats();
    if (i == 0)
      std::printf("first frame: record %.0f, swap %.0f ms, %u pipelines, %u textures\n",
                  timed.record, timed.swap, s.pipelines_built, s.textures_loaded);
    if (i >= kWarm) {
      record.push_back(timed.record), swap.push_back(timed.swap), gpu.push_back(s.gpu_ms);
    }
    if (i == frames + kWarm - 1)
      std::printf("%u draws, %u passes, %u skipped, %u pipelines, %u textures, %u invalidations "
                  "(%.2f ms)\n", s.draws, s.passes, s.skipped_draws, s.pipelines_built,
                  s.textures_loaded, timed.invalidations, timed.invalidate);
    if (fps > 0) {
      const double wait = (i + 1) * 1000.0 / fps - Ms(begin);
      if (wait > 0) usleep(useconds_t(wait * 1000));
    }
  }
  std::vector<uint8_t> rgba;
  uint32_t w = 0, h = 0;
  const bool read = backend->ReadFrame(rgba, w, h);
  std::printf("%.1f frames per second with the player's own work\n", frames * 1000.0 / Ms(measured));
  Print("CPU draws", record);
  Print("CPU encode (and wait)", swap);
  Print("GPU", gpu);
  if (!read) return std::printf("no picture\n"), 1;

  if (std::FILE* f = std::fopen(argv[2], "wb")) {
    std::fprintf(f, "P6\n%u %u\n255\n", w, h);
    for (size_t i = 0; i < size_t(w) * h; ++i) std::fwrite(&rgba[i * 4], 1, 3, f);
    std::fclose(f);
  }
  const CaptureImage& ref = cap.reference();
  double sum = 0;
  uint64_t near = 0, n = 0;
  for (uint32_t y = 0; y < std::min(h, ref.height); ++y)
    for (uint32_t x = 0; x < std::min(w, ref.width); ++x)
      for (int c = 0; c < 3; ++c, ++n) {
        const double e = double(rgba[(size_t(y) * w + x) * 4 + c]) -
                         ref.rgba[(size_t(y) * ref.width + x) * 4 + c];
        sum += e * e, near += std::fabs(e) <= 8;
      }
  std::printf("%ux%u, reference %ux%u: PSNR %.1f dB, %.1f%% of values within 8\n", w, h, ref.width,
              ref.height, 10 * std::log10(255 * 255 / (sum / n)), 100.0 * near / n);
  return 0;
}
