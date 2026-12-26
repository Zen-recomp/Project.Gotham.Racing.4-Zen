#include <charconv>
#include <chrono>
#include <future>
#include <iostream>

#include "../../frame_api.h"
#include "corpus.h"
using namespace pgr4::gfx;
using namespace corpus;

// Independently bound the emitted fc[] accesses, including dynamic indices.
U constantCount(const string& msl) {
  U count = 0;
  for (size_t p = 0; (p = msl.find("fc[", p)) != string::npos;) {
    p += 3;
    const auto end = msl.find(']', p);
    if (end == string::npos) fail("unterminated constant index");
    if (msl[p] == '(') return 256;
    U n;
    auto result = std::from_chars(msl.data() + p, msl.data() + end, n);
    if (result.ec != std::errc{} || result.ptr != msl.data() + end || n >= 256)
      fail("invalid constant index");
    count = std::max(count, n + 1);
  }
  return count;
}

int main(int argc, char** argv) try {
  if (argc != 2) fail("usage: translate <folder>");
  U ok = 0, mem = 0, errors = 0, depth = 0, bindings = 0;
  U constants = 0, empty = 0, full = 0;
  size_t bytes = 0;
  using Clock = std::chrono::steady_clock;
  double sum = 0, peak = 0;
  struct Repeat {
    std::vector<U> words;
    ShaderOptions opt;
    string source;
  };
  std::vector<Repeat> repeats;
  for (auto& file : paths(argv[1])) {
    auto w = read(file);
    ShaderOptions opt;
    if (file.extension() == ".frag") opt.stage = ShaderStage::kPixel;
    auto start = Clock::now();
    auto r = TranslateShader(w.data(), w.size(), opt);
    double us =
        std::chrono::duration<double, std::micro>(Clock::now() - start).count();
    sum += us;
    peak = std::max(peak, us);
    if (!r.ok) {
      std::cerr << file.filename().string() << " " << r.error << "\n";
      ++(r.uses_memexport ? mem : errors);
      continue;
    }
    ++ok;
    if (constantCount(r.msl) != r.float_constants)
      fail(file.filename().string() + " incorrect float_constants");
    constants += r.float_constants;
    empty += r.float_constants == 0;
    full += r.float_constants == 256;
    depth += r.writes_depth;
    bindings += r.textures.size();
    bytes += r.msl.size();
    repeats.push_back({std::move(w), opt, std::move(r.msl)});
  }
  // Keep worker scheduling and disk reads outside the timed section.
  std::vector<std::future<void>> jobs;
  for (int worker = 0; worker < 4; ++worker)
    jobs.push_back(std::async(std::launch::async, [&] {
      for (auto& item : repeats) {
        auto& w = item.words;
        auto r = TranslateShader(w.data(), w.size(), item.opt);
        if (!r.ok || r.msl != item.source) fail("non-deterministic output");
      }
    }));
  for (auto& job : jobs) job.get();
  std::cout << "concurrent repeats " << repeats.size() * jobs.size()
            << " matched\n";
  std::cout << "float constant counts matched " << ok << ", empty " << empty
            << ", full " << full << ", total " << constants << "/" << 256 * ok
            << "\n";
  std::cout << "translated " << ok << ", memexport " << mem << ", errors "
            << errors << ", depth " << depth << ", bindings " << bindings
            << "\n";
  std::cout << "MSL bytes " << bytes << ", mean " << sum / (ok + mem + errors)
            << " us, max " << peak << " us\n";
  return errors ? 1 : 0;
} catch (const std::exception& e) {
  std::cerr << e.what() << "\n";
  return 1;
}
