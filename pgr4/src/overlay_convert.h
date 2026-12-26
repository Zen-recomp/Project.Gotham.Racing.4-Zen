// pgr4 - ImGui's draw data as an OverlayFrame, for a backend that does not know ImGui.
#pragma once

#include "../../render/frame_api.h"

#include <rex/overlay_renderer.h>

#include <memory>
#include <unordered_set>

namespace pgr4 {

// One per backend: it knows which textures that backend has. A texture made for an earlier backend
// (the title was restarted) is sent again.
class OverlayConverter final : public rex::IOverlayRenderer {
 public:
  void RenderOverlays(ImDrawData& data) override;
  // The frame made since the last call, or null.
  std::shared_ptr<gfx::OverlayFrame> Take() { return std::move(frame_); }

 private:
  std::shared_ptr<gfx::OverlayFrame> frame_;
  std::unordered_set<uint64_t> textures_;
};

}  // namespace pgr4
