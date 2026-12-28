// Decodes every song given and checks length, loudness and sample rate.  usage: songs_test <file.wma>...
#include "../src/song_decoder.h"

#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>

int main(int argc, char** argv) {
  int bad = 0;
  double all = 0;
  for (int i = 1; i < argc; ++i) {
    std::ifstream f(argv[i], std::ios::binary);
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)), {});
    const double expected = double(bytes.size()) * 8 / 160000;  // the disc's songs have 160 kbit/s
    auto song = pgr4::SongDecoder::Open(std::move(bytes));
    size_t total = 0, n = 0;
    double sum = 0, peak = 0;
    bool finite = true;
    float l[256], r[256];
    while (song && (n = song->Read(l, r, 256))) {
      for (size_t k = 0; k < n; ++k) {
        finite = finite && std::isfinite(l[k]) && std::isfinite(r[k]);
        sum += l[k] * l[k] + r[k] * r[k], peak = std::fmax(peak, std::fmax(std::fabs(l[k]), std::fabs(r[k])));
      }
      total += n;
    }
    const double seconds = double(total) / pgr4::SongDecoder::kRate, rms = total ? std::sqrt(sum / double(2 * total)) : 0;
    const bool ok = song && finite && std::fabs(seconds - expected) < 1 + expected / 100 && rms > 0.005 && peak < 2;
    if (!ok) std::printf("BAD "), ++bad;
    if (!ok || argc < 10) std::printf("%s: %.1f s (expected about %.1f), rms %.3f, peak %.3f\n", argv[i], seconds, expected, rms, peak);
    all += seconds;
  }
  std::printf("%d songs, %d bad, %.0f minutes\n", argc - 1, bad, all / 60);
  return bad != 0;
}
