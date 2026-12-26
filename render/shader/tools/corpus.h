#pragma once
#include <filesystem>
#include <fstream>

#include "../decode.h"
namespace corpus {
using namespace pgr4::gfx::xenos;
namespace fs = std::filesystem;
inline std::vector<fs::path> paths(const fs::path& dir) {
  std::vector<fs::path> result;
  for (auto& entry : fs::directory_iterator(dir)) {
    string name = entry.path().filename().string();
    if (name.ends_with(".ucode.bin.vert") || name.ends_with(".ucode.bin.frag"))
      result.push_back(entry.path());
  }
  std::sort(result.begin(), result.end());
  if (result.empty()) fail("no microcode binaries");
  return result;
}
inline std::vector<U> read(const fs::path& path) {
  std::ifstream f(path, std::ios::binary | std::ios::ate);
  auto size = f.tellg();
  if (size <= 0 || size % 4 || size > 50000) fail("invalid file size");
  f.seekg(0);
  std::vector<U> w(size / 4);
  for (U& d : w) {
    unsigned char bytes[4];
    if (!f.read(reinterpret_cast<char*>(bytes), 4)) fail("short read");
    d = bytes[0] | U(bytes[1]) << 8 | U(bytes[2]) << 16 | U(bytes[3]) << 24;
  }
  return w;
}
}  // namespace corpus
