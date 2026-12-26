#include "overlay_convert.h"

#include <imgui.h>

#include <atomic>
#include <cstring>

namespace pgr4 {

static_assert(sizeof(ImDrawIdx) == sizeof(uint16_t));
static_assert(sizeof(ImDrawVert) == sizeof(gfx::OverlayFrame::Vertex));
static_assert(IM_COL32(1, 0, 0, 0) == 1);  // red in the lowest byte

namespace {

std::vector<uint8_t> Rgba(const ImTextureData& t) {
  const size_t texels = size_t(t.Width) * t.Height;
  if (t.Format == ImTextureFormat_RGBA32) return {t.Pixels, t.Pixels + texels * 4};
  std::vector<uint8_t> out(texels * 4, 0xFF);
  for (size_t i = 0; i < texels; ++i) out[i * 4 + 3] = t.Pixels[i];
  return out;
}

}  // namespace

void OverlayConverter::RenderOverlays(ImDrawData& data) {
  static std::atomic<uint64_t> last_id{0};
  if (!frame_) frame_ = std::make_shared<gfx::OverlayFrame>();
  gfx::OverlayFrame& out = *frame_;
  if (data.Textures) {
    for (ImTextureData* t : *data.Textures) {
      const bool known = textures_.contains(t->TexID);
      if (t->Status == ImTextureStatus_WantDestroy) {
        if (known) {
          out.textures.push_back({t->TexID, 0, 0, {}});
          textures_.erase(t->TexID);
        }
        t->SetTexID(ImTextureID_Invalid);
        t->SetStatus(ImTextureStatus_Destroyed);
      } else if (t->Status != ImTextureStatus_Destroyed && t->Pixels &&
                 (t->Status != ImTextureStatus_OK || !known)) {
        const uint64_t id = known ? t->TexID : ++last_id;
        out.textures.push_back({id, uint32_t(t->Width), uint32_t(t->Height), Rgba(*t)});
        textures_.insert(id);
        t->SetTexID(id);
        t->SetStatus(ImTextureStatus_OK);
      }
    }
  }
  out.display_width = data.DisplaySize.x, out.display_height = data.DisplaySize.y;
  out.vertices.clear(), out.indices.clear(), out.commands.clear();
  for (const ImDrawList* list : data.CmdLists) {
    const uint32_t first_vertex = uint32_t(out.vertices.size());
    const uint32_t first_index = uint32_t(out.indices.size());
    for (const ImDrawVert& v : list->VtxBuffer)
      out.vertices.push_back({v.pos.x - data.DisplayPos.x, v.pos.y - data.DisplayPos.y, v.uv.x, v.uv.y, v.col});
    out.indices.insert(out.indices.end(), list->IdxBuffer.begin(), list->IdxBuffer.end());
    for (const ImDrawCmd& c : list->CmdBuffer) {
      if (c.UserCallback || !c.ElemCount) continue;
      const uint64_t id = c.TexRef._TexData ? c.TexRef._TexData->TexID : c.TexRef._TexID;
      if (!textures_.contains(id)) continue;
      out.commands.push_back({id, first_index + c.IdxOffset, c.ElemCount, first_vertex + c.VtxOffset,
                              {c.ClipRect.x - data.DisplayPos.x, c.ClipRect.y - data.DisplayPos.y,
                               c.ClipRect.z - data.DisplayPos.x, c.ClipRect.w - data.DisplayPos.y}});
    }
  }
}

}  // namespace pgr4
