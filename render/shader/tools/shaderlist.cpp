// Build with pipeline_state.cpp, primitive_conv.cpp and texture_layout.cpp.
// shaderlist make <player-cache> <output-list>
// shaderlist merge <output-list> <list> [<list> ...]
// shaderlist print <list>
#include <iomanip>
#include <iostream>

#include "../../metal/core/pipeline_cache_io.h"

using namespace pgr4::metal;
using namespace pgr4::gfx;

namespace {
struct Builder {
  PipelineCacheManifest result;
  std::unordered_map<ShaderCacheKey, uint32_t, ShaderCacheKeyHasher> variants;
  std::unordered_set<PipelineStateDesc, PipelineStateDescHasher> states;

  void Merge(const PipelineCacheManifest& input) {
    std::vector<uint32_t> remap;
    for (const auto& s : input.shaders) {
      auto [it, added] = variants.try_emplace(s.Key(), uint32_t(result.shaders.size()));
      if (added) result.shaders.emplace_back(s.ucode_hash, s.options);
      remap.push_back(it->second);
    }
    for (auto p : input.pipelines)
      if (states.insert(p.desc).second) {
        p.vs_index = remap.at(p.vs_index);
        if (p.ps_index != UINT32_MAX) p.ps_index = remap.at(p.ps_index);
        result.pipelines.push_back(p);
      }
  }
};
void Summary(const PipelineCacheManifest& m) {
  std::cout << m.shaders.size() << " variants, " << m.pipelines.size() << " pipelines\n";
}
void Print(const PipelineCacheManifest& m) {
  Summary(m);
  size_t n = 0;
  for (const auto& s : m.shaders) {
    const auto& o = s.options;
    std::cout << "variant " << n++ << (o.stage == ShaderStage::kPixel ? " PS " : " VS ")
              << "ucode=0x" << std::hex << s.ucode_hash << " options=0x" << s.Key().options_hash
              << " program=0x" << o.program_cntl << " centroid=0x" << o.centroid_mask << std::dec
              << " interpolators=" << o.interpolator_count << " rect=" << o.rect_list
              << " sprite=" << o.point_sprite << " clip=" << +o.clip_planes
              << " param=" << +o.param_gen_pos << " alpha=" << +o.alpha_func
              << " targets=" << +o.color_targets << " float10=" << +o.float10_targets;
    constexpr const char* kinds[] = {"2d", "array", "3d", "cube"};
    for (int i = 0; i < 32; ++i)
      if (o.texture_kind[i] != TextureKind::k2D || o.texture_signs[i])
        std::cout << " tex" << i << "=" << kinds[unsigned(o.texture_kind[i])]
                  << "/signs=" << +o.texture_signs[i];
    std::cout << '\n';
  }
  n = 0;
  for (const auto& p : m.pipelines) {
    const auto& d = p.desc;
    std::cout << "pipeline " << n++ << " VS=" << p.vs_index
              << " PS=" << (p.ps_index == UINT32_MAX ? "none" : std::to_string(p.ps_index))
              << " samples=" << +d.sample_count << " raster=" << +d.rasterization_enabled
              << " alpha_to_coverage=" << +d.alpha_to_coverage
              << " depth=" << unsigned(d.depth_format) << " stencil=" << unsigned(d.stencil_format)
              << " targets=" << +d.color_target_mask << " float10=" << +d.rt_7e3_mask;
    for (int i = 0; i < 4; ++i)
      if (d.color_target_mask & (1u << i)) {
        auto& c = d.color[i];
        std::cout << " rt" << i << "=" << unsigned(c.format) << "/mask=" << +c.write_mask;
        if (c.blend_enable)
          std::cout << "/rgb=" << unsigned(c.src_rgb) << ',' << unsigned(c.dst_rgb) << ','
                    << unsigned(c.op_rgb) << "/alpha=" << unsigned(c.src_alpha) << ','
                    << unsigned(c.dst_alpha) << ',' << unsigned(c.op_alpha);
      }
    std::cout << '\n';
  }
}
}  // namespace

int main(int argc, char** argv) try {
  std::string mode = argc > 1 ? argv[1] : "";
  bool make = mode == "make";
  if (!((make && argc == 4) || (mode == "merge" && argc >= 4) || (mode == "print" && argc == 3))) {
    std::cerr << "shaderlist make CACHE OUT\nshaderlist merge OUT LIST [LIST ...]\nshaderlist "
                 "print LIST\n";
    return 2;
  }
  Builder builder;
  for (int i = mode == "merge" ? 3 : 2; i < (make ? 3 : argc); ++i) {
    PipelineCacheManifest input;
    if (!LoadPipelineCacheManifest(argv[i], input, !make) || !cache_io::Valid(input, !make)) {
      std::cerr << "invalid or outdated input " << argv[i] << '\n';
      return 1;
    }
    if (mode == "print") {
      Print(input);
      return 0;
    }
    builder.Merge(input);
  }
  const char* output = make ? argv[3] : argv[2];
  if (make &&
      std::filesystem::weakly_canonical(output) == std::filesystem::weakly_canonical(argv[2]))
    throw std::runtime_error("output would overwrite the player cache");
  if (!SavePipelineCacheManifest(output, builder.result, true))
    throw std::runtime_error("could not save shader list");
  Summary(builder.result);
  return 0;
} catch (const std::exception& e) {
  std::cerr << e.what() << '\n';
  return 1;
}
