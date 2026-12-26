// The library patches the vertex fetches of a shader for the vertex layout it is first drawn with, so the
// code that is drawn is not the code that was loaded. This remembers the patched words per shader
// (positions and values, not the shader), to prepare the final versions as soon as a shader is loaded.
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pgr4::gfx {

class VertexLayouts {
 public:
  using Patch = std::vector<std::pair<uint32_t, uint32_t>>;  // dword, value (big-endian as stored)

  // Text: one patch a line, "<hash of the loaded code> <dword>:<value> ...". Damaged lines are left out.
  void Read(const std::string& path) {
    std::FILE* f = std::fopen(path.c_str(), "r");
    if (!f) return;
    std::string line;
    for (int c; (c = std::fgetc(f)) != EOF;) {
      if (c != '\n') {
        line.push_back(char(c));
        continue;  // a last line without its end was cut off
      }
      Patch patch;
      char* p = line.data();
      char* end = p;
      const uint64_t hash = std::strtoull(p, &end, 16);
      bool good = end != p && hash != 0;
      for (p = end; good && *p == ' '; p = end) {
        const unsigned long at = std::strtoul(p, &end, 16);
        good = end != p && *end == ':' && at < 0x4000;
        if (!good) break;
        p = end + 1;
        patch.push_back({uint32_t(at), uint32_t(std::strtoul(p, &end, 16))});
        good = end != p;
      }
      if (good && !*end && !patch.empty()) Insert(hash, patch);
      line.clear();
    }
    std::fclose(f);
  }
  // New patches are added to this file from now on.
  void WriteTo(const std::string& path) { path_ = path; }

  // `loaded` and `drawn`: the same shader before and after the library patched it.
  bool Learn(uint64_t hash, const std::vector<uint32_t>& loaded, const std::vector<uint32_t>& drawn) {
    if (loaded.size() != drawn.size()) return false;
    Patch patch;
    for (uint32_t i = 0; i < loaded.size(); ++i)
      if (loaded[i] != drawn[i]) patch.push_back({i, drawn[i]});
    std::lock_guard<std::mutex> lock(mutex_);
    if (patch.empty() || !Insert(hash, patch)) return false;
    if (path_.empty()) return true;
    if (std::FILE* f = std::fopen(path_.c_str(), "a")) {
      std::string line;
      char text[32];
      std::snprintf(text, sizeof text, "%016llx", (unsigned long long)hash), line += text;
      for (const auto& [at, value] : patch) std::snprintf(text, sizeof text, " %x:%08x", at, value), line += text;
      line += '\n';
      std::fwrite(line.data(), 1, line.size(), f);
      std::fclose(f);
    }
    return true;
  }

  // Every known final version of a loaded shader.
  std::vector<std::vector<uint32_t>> Versions(uint64_t hash, const std::vector<uint32_t>& loaded) {
    std::vector<std::vector<uint32_t>> out;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = patches_.find(hash);
    if (it == patches_.end()) return out;
    for (const Patch& patch : it->second) {
      std::vector<uint32_t> words = loaded;
      bool good = true;
      for (const auto& [at, value] : patch) {
        good = good && at < words.size();
        if (good) words[at] = value;
      }
      if (good) out.push_back(std::move(words));
    }
    return out;
  }

 private:
  bool Insert(uint64_t hash, const Patch& patch) {
    std::vector<Patch>& known = patches_[hash];
    for (const Patch& p : known)
      if (p == patch) return false;
    if (known.size() >= 64) return false;
    known.push_back(patch);
    return true;
  }

  std::mutex mutex_;
  std::unordered_map<uint64_t, std::vector<Patch>> patches_;
  std::string path_;
};

}  // namespace pgr4::gfx
