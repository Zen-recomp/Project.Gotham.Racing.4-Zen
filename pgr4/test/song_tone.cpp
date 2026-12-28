// The Windows test build has no song decoder: every song is ten seconds of a quiet 440 Hz tone.
#include "../src/song_decoder.h"

#include <algorithm>
#include <cmath>

namespace pgr4 {
namespace {
class Tone final : public SongDecoder {
  size_t at_ = 0;
  size_t Read(float* left, float* right, size_t count) override {
    const size_t n = std::min(count, size_t(10 * kRate) - at_);
    for (size_t i = 0; i < n; ++i) left[i] = right[i] = 0.2f * float(std::sin(6.283185307 * 440 * double(at_ + i) / kRate));
    at_ += n;
    return n;
  }
};
}  // namespace
std::unique_ptr<SongDecoder> SongDecoder::Open(std::vector<uint8_t> file) {
  return file.empty() ? nullptr : std::make_unique<Tone>();
}
}  // namespace pgr4
