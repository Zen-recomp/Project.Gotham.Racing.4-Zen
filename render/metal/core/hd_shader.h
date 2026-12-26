// Which textures of a translated shader must keep the game's size: the shader asks for it (texel
// coordinates, texel offsets, filter weights) or samples a numbered mip level. A bigger replacement would
// change what those mean.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace pgr4::metal {

// Bit n = [[texture(n)]]. `msl` is the translator's output: textures are named tex<n>.
inline uint32_t FixedSizeTextures(const std::string& msl) {
  uint32_t mask = 0;
  for (size_t at = 0; (at = msl.find("tex", at)) != std::string::npos;) {
    at += 3;
    uint32_t n = 0;
    const size_t digits = at;
    while (at < msl.size() && msl[at] >= '0' && msl[at] <= '9' && at - digits < 3)
      n = n * 10 + uint32_t(msl[at++] - '0');
    if (at == digits || n >= 32 || at >= msl.size() || msl[at] != '.') continue;
    const std::string_view call = std::string_view(msl).substr(at, msl.find(';', at) - at);
    // Anything but a plain sample at the level the hardware chooses.
    if (call.substr(0, 8) != ".sample(" || call.find("level(") != std::string_view::npos)
      mask |= 1u << n;
  }
  return mask;
}

}  // namespace pgr4::metal
