// Decodes one song file of the disc (WMA in an ASF file) to 48 kHz stereo.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace pgr4 {

class SongDecoder {
 public:
  static constexpr int kRate = 48000;

  // `file`: the whole file. Null if it is no song this can play.
  static std::unique_ptr<SongDecoder> Open(std::vector<uint8_t> file);
  virtual ~SongDecoder() = default;

  // Writes up to `count` samples per side. Fewer only at the end of the song, 0 after it.
  virtual size_t Read(float* left, float* right, size_t count) = 0;
};

}  // namespace pgr4
