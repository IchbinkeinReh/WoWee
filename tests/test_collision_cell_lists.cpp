// A building group's collision cells in one array each (rendering/
// collision_cell_lists.hpp): built the way WMORenderer::GroupResources::
// buildCollisionGrid builds them, every cell gives the same triangles in the
// same order a vector per cell gave, and a cell's floors and walls merged are
// exactly the one list it used to keep for "any triangle".
#include <catch_amalgamated.hpp>

#include "rendering/collision_cell_lists.hpp"

#include <algorithm>
#include <cstdint>
#include <random>
#include <vector>

using wowee::rendering::CollisionCellLists;
using wowee::rendering::forEachMerged;

namespace {

struct Tri {
    int x0, y0, x1, y1;
    bool floor;
};

std::vector<uint32_t> listOf(CollisionCellLists::Range r) { return {r.begin(), r.end()}; }

}  // namespace

TEST_CASE("Collision cell lists keep each cell's triangles in order", "[collision_cell_lists]") {
    const int gx = 13, gy = 7;
    const size_t cells = static_cast<size_t>(gx * gy);
    std::mt19937 rng(12340);
    std::uniform_int_distribution<int> px(0, gx - 1), py(0, gy - 1), span(0, 3), coin(0, 1);
    std::vector<Tri> tris(2000);
    for (Tri& t : tris) {
        t.x0 = px(rng);
        t.y0 = py(rng);
        t.x1 = std::min(gx - 1, t.x0 + span(rng));
        t.y1 = std::min(gy - 1, t.y0 + span(rng));
        t.floor = coin(rng) != 0;
    }

    // What the grid kept before: a vector per cell, three times over.
    std::vector<std::vector<uint32_t>> all(cells), floors(cells), walls(cells);
    CollisionCellLists floorLists, wallLists;
    floorLists.begin(cells);
    wallLists.begin(cells);
    for (const Tri& t : tris) {
        for (int y = t.y0; y <= t.y1; ++y)
            for (int x = t.x0; x <= t.x1; ++x) (t.floor ? floorLists : wallLists).count(static_cast<size_t>(y * gx + x));
    }
    floorLists.allocate();
    wallLists.allocate();
    for (size_t i = 0; i < tris.size(); ++i) {
        const Tri& t = tris[i];
        const uint32_t start = static_cast<uint32_t>(i * 3);
        for (int y = t.y0; y <= t.y1; ++y) {
            for (int x = t.x0; x <= t.x1; ++x) {
                const size_t c = static_cast<size_t>(y * gx + x);
                all[c].push_back(start);
                (t.floor ? floors : walls)[c].push_back(start);
                (t.floor ? floorLists : wallLists).add(c, start);
            }
        }
    }
    floorLists.end();
    wallLists.end();

    REQUIRE(floorLists.cellCount() == cells);
    REQUIRE(wallLists.cellCount() == cells);
    for (size_t c = 0; c < cells; ++c) {
        CHECK(listOf(floorLists.cell(c)) == floors[c]);
        CHECK(listOf(wallLists.cell(c)) == walls[c]);
        std::vector<uint32_t> merged;
        forEachMerged(floorLists.cell(c), wallLists.cell(c), [&](uint32_t t) { merged.push_back(t); });
        CHECK(merged == all[c]);
    }
}

TEST_CASE("Collision cell lists: empty cells and out of range", "[collision_cell_lists]") {
    CollisionCellLists lists;
    CHECK(lists.cellCount() == 0);
    CHECK(lists.cell(0).empty());
    lists.begin(4);
    lists.count(2);
    lists.allocate();
    lists.add(2, 9);
    lists.end();
    CHECK(lists.cellCount() == 4);
    CHECK(lists.cell(0).empty());
    CHECK(listOf(lists.cell(2)) == std::vector<uint32_t>{9});
    CHECK(lists.cell(4).empty());
    lists.clear();
    CHECK(lists.cellCount() == 0);
}
