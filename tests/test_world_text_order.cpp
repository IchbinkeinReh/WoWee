// The names over heads drawn farthest first where nothing between them tells
// which is in front - over a temporal upscaler's output and frame
// generation's frame - each name whole (world_text_order.hpp).
#include <catch_amalgamated.hpp>

#include <string>
#include <vector>

#include "rendering/world_text_order.hpp"
#include "test_support.hpp"

namespace wto = wowee::rendering::world_text_order;

TEST_CASE("names laid out nearest first are drawn farthest first", "[world_text_order]") {
    // Three names as the layout gives them: nearest first, each its outline
    // and glyph passes in one block, the second with a guild line.
    const std::vector<wto::Block> laidOut = {{0, 30, 5.0f}, {30, 60, 12.0f}, {90, 30, 40.0f}};
    const auto order = wto::farthestFirst(laidOut);
    REQUIRE(order.size() == 3);
    CHECK(order[0].first == 90);
    CHECK(order[1].first == 30);
    CHECK(order[2].first == 0);
}

TEST_CASE("each name is copied whole, the half under the liquid left out", "[world_text_order]") {
    std::vector<int> src(126);
    for (size_t i = 0; i < src.size(); ++i) src[i] = static_cast<int>(i);
    // 6 vertices under the liquid's sheet ahead, then three names.
    const std::vector<wto::Block> laidOut = {{6, 30, 5.0f}, {36, 60, 12.0f}, {96, 30, 40.0f}};
    std::vector<int> out(120, -1);
    const size_t n = wto::copyInOrder(src.data(), 6, src.size(), wto::farthestFirst(laidOut), out.data(), out.size());
    CHECK(n == 120);
    CHECK(out[0] == 96);
    CHECK(out[29] == 125);
    CHECK(out[30] == 36);
    CHECK(out[89] == 95);
    CHECK(out[90] == 6);
    CHECK(out[119] == 35);
}

TEST_CASE("a name that does not fit is left out whole", "[world_text_order]") {
    std::vector<int> src(90, 1);
    const std::vector<wto::Block> blocks = {{0, 30, 50.0f}, {30, 60, 10.0f}};
    std::vector<int> out(60, 0);
    CHECK(wto::copyInOrder(src.data(), 0, src.size(), wto::farthestFirst(blocks), out.data(), out.size()) == 30);
}

TEST_CASE("the after-upscale region is staged in that order, the scene's as laid out", "[world_text_order]") {
    const std::string text = wowee::test::slurp("src/rendering/world_text_renderer.cpp");
    REQUIRE_FALSE(text.empty());
    CHECK(text.find("if (region == kAfterUpscaleRegion && !blocks_.empty()) {") != std::string::npos);
    CHECK(text.find("stageText(fontTexture, WorldTextWhen::AfterLayout, WorldTextSide::AfterLiquid, 1)") !=
          std::string::npos);
    CHECK(text.find("stageText(fontTexture, when, side, 0)") != std::string::npos);
    const std::string names = wowee::test::slurp("src/ui/game_screen_names.cpp");
    CHECK(names.find("worldText->swapText(nameTriangles, atlas->TexData, nameRuns, beforeLiquidVertices, &nameBlocks);") !=
          std::string::npos);
    CHECK(names.find(".distance = glm::distance(camPos, job.anchor)") != std::string::npos);
}
