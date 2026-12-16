// The minimap's blips are recorded into a list of their own and put after the
// map at the Minimap frame's place in the interface's list (T603).
#include <catch_amalgamated.hpp>

#include <imgui.h>

#include "ui/draw_list_append.hpp"

namespace {

void begin(ImDrawList& list, ImTextureID tex) {
    list._ResetForNewFrame();
    list.PushTexture(ImTextureRef(tex));
    list.PushClipRect(ImVec2(0, 0), ImVec2(800, 600), false);
}

int drawnElements(const ImDrawList& list) {
    int n = 0;
    for (const ImDrawCmd& c : list.CmdBuffer) n += static_cast<int>(c.ElemCount);
    return n;
}

}  // namespace

TEST_CASE("A draw list's triangles go to the end of another with clip and texture", "[ui][drawlist]") {
    ImGui::CreateContext();
    {
        ImDrawList dst(ImGui::GetDrawListSharedData());
        ImDrawList src(ImGui::GetDrawListSharedData());
        begin(dst, static_cast<ImTextureID>(1));
        begin(src, static_cast<ImTextureID>(1));

        dst.AddRectFilled(ImVec2(0, 0), ImVec2(10, 10), IM_COL32(255, 0, 0, 255));
        const int before = drawnElements(dst);

        // Two blips: one clipped to the disc's square with another texture.
        src.AddRectFilled(ImVec2(100, 100), ImVec2(104, 104), IM_COL32(0, 255, 0, 255));
        src.PushClipRect(ImVec2(50, 60), ImVec2(250, 260), false);
        src.PushTexture(ImTextureRef(static_cast<ImTextureID>(7)));
        src.AddRectFilled(ImVec2(120, 120), ImVec2(130, 125), IM_COL32(0, 0, 255, 255));
        src.PopTexture();
        src.PopClipRect();

        wowee::ui::appendDrawList(dst, src);

        CHECK(drawnElements(dst) == before + drawnElements(src));
        // The last drawn command is the clipped, textured blip.
        const ImDrawCmd* last = nullptr;
        for (const ImDrawCmd& c : dst.CmdBuffer)
            if (c.ElemCount > 0) last = &c;
        REQUIRE(last != nullptr);
        CHECK(last->ClipRect.x == 50.0f);
        CHECK(last->ClipRect.w == 260.0f);
        CHECK(last->GetTexID() == static_cast<ImTextureID>(7));
        // Its corners where they were drawn, in its colour.
        const ImDrawVert& v = dst.VtxBuffer[static_cast<int>(last->VtxOffset +
                                            dst.IdxBuffer[static_cast<int>(last->IdxOffset)])];
        CHECK(v.pos.x == 120.0f);
        CHECK(v.pos.y == 120.0f);
        CHECK(v.col == IM_COL32(0, 0, 255, 255));
        // And the destination's own state is back as it was.
        dst.AddRectFilled(ImVec2(0, 0), ImVec2(1, 1), IM_COL32_WHITE);
        CHECK(dst.CmdBuffer.back().ClipRect.z == 800.0f);
        CHECK(dst.CmdBuffer.back().GetTexID() == static_cast<ImTextureID>(1));
    }
    ImGui::DestroyContext();
}
