#include "ui/draw_list_append.hpp"

#include <imgui.h>

namespace wowee::ui {

void appendDrawList(ImDrawList& dst, const ImDrawList& src) {
    // Whole triangles per reservation, well under the 16-bit index's reach
    // (PrimReserve moves the vertex offset on when a list grows past it).
    constexpr unsigned kChunk = 3u * 8000u;
    for (const ImDrawCmd& cmd : src.CmdBuffer) {
        if (cmd.UserCallback != nullptr || cmd.ElemCount == 0) continue;
        dst.PushClipRect(ImVec2(cmd.ClipRect.x, cmd.ClipRect.y), ImVec2(cmd.ClipRect.z, cmd.ClipRect.w), false);
        dst.PushTexture(cmd.TexRef);
        // Each index becomes its own vertex: the source's indices point into
        // its own vertex buffer, which the destination does not share.
        for (unsigned done = 0; done < cmd.ElemCount; done += kChunk) {
            const unsigned n = (cmd.ElemCount - done < kChunk) ? cmd.ElemCount - done : kChunk;
            dst.PrimReserve(static_cast<int>(n), static_cast<int>(n));
            for (unsigned i = 0; i < n; ++i) {
                const ImDrawIdx idx = src.IdxBuffer[static_cast<int>(cmd.IdxOffset + done + i)];
                const ImDrawVert& v = src.VtxBuffer[static_cast<int>(cmd.VtxOffset + idx)];
                dst.PrimWriteIdx(static_cast<ImDrawIdx>(dst._VtxCurrentIdx));
                dst.PrimWriteVtx(v.pos, v.uv, v.col);
            }
        }
        dst.PopTexture();
        dst.PopClipRect();
    }
}

}  // namespace wowee::ui
