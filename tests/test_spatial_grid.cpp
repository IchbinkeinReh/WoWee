// The uniform grid that narrows a collision query.
//
// This was two copies, one in the M2 renderer and one in the WMO renderer,
// both private and both reachable only through a Vulkan context, so neither
// had ever been tested. Its failure mode is not a crash: hand back too few
// candidates and the caller finds no floor and no wall, which reads as falling
// through the world rather than as a bug in a hash table.
//
// The values below are worked out by hand from the cell size, not recorded
// from the implementation.
#include <catch_amalgamated.hpp>
#include <utility>
#include <limits>

#include <algorithm>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

#include "rendering/spatial_grid.hpp"
#include "rendering/collision_cell_lists.hpp"
#include "test_support.hpp"

using namespace wowee::rendering;

namespace {

/// Every id the grid offers for a query box.
std::vector<uint32_t> query(const SpatialGrid& grid, const glm::vec3& lo,
                            const glm::vec3& hi) {
    std::unordered_set<uint32_t> seen;
    std::vector<uint32_t> out;
    gatherIds(grid, lo, hi, seen, [&](uint32_t id) { out.push_back(id); });
    std::sort(out.begin(), out.end());
    return out;
}

}  // namespace

TEST_CASE("a position maps to the cell that contains it", "[spatialgrid]") {
    // Cells are 64 wide, so 0..63.99 is cell 0 and 64 begins cell 1.
    CHECK(toSpatialCell({0.0f, 0.0f, 0.0f}) == GridCell{0, 0, 0});
    CHECK(toSpatialCell({63.9f, 0.0f, 0.0f}) == GridCell{0, 0, 0});
    CHECK(toSpatialCell({64.0f, 0.0f, 0.0f}) == GridCell{1, 0, 0});
    CHECK(toSpatialCell({130.0f, 200.0f, 5.0f}) == GridCell{2, 3, 0});
}

TEST_CASE("negative positions floor rather than truncate", "[spatialgrid]") {
    // The trap. A cast to int truncates towards zero, which would put -0.5 and
    // +0.5 in the same cell and make cell 0 twice as wide as every other. Half
    // of every map is at negative coordinates, so this is not an edge case.
    CHECK(toSpatialCell({-0.5f, 0.0f, 0.0f}) == GridCell{-1, 0, 0});
    CHECK(toSpatialCell({-63.9f, 0.0f, 0.0f}) == GridCell{-1, 0, 0});
    CHECK(toSpatialCell({-64.0f, 0.0f, 0.0f}) == GridCell{-1, 0, 0});
    CHECK(toSpatialCell({-64.1f, 0.0f, 0.0f}) == GridCell{-2, 0, 0});
    CHECK(toSpatialCell({-1.0f, -1.0f, -1.0f}) == GridCell{-1, -1, -1});
}

TEST_CASE("an instance is filed under every cell its bounds reach", "[spatialgrid]") {
    SpatialGrid grid;
    // Spans two cells in x and two in y, one in z: four cells.
    insertBounds(grid, {10.0f, 10.0f, 10.0f}, {70.0f, 70.0f, 20.0f}, 7);

    CHECK(grid.size() == 4);
    for (int y = 0; y <= 1; ++y) {
        for (int x = 0; x <= 1; ++x) {
            INFO("cell " << x << "," << y);
            auto it = grid.find(GridCell{x, y, 0});
            REQUIRE(it != grid.end());
            CHECK(it->second == std::vector<uint32_t>{7});
        }
    }
}

TEST_CASE("a query finds what overlaps it and nothing else", "[spatialgrid]") {
    SpatialGrid grid;
    insertBounds(grid, {0.0f, 0.0f, 0.0f}, {10.0f, 10.0f, 10.0f}, 1);       // cell 0,0,0
    insertBounds(grid, {200.0f, 0.0f, 0.0f}, {210.0f, 10.0f, 10.0f}, 2);    // cell 3,0,0
    insertBounds(grid, {-10.0f, 0.0f, 0.0f}, {-5.0f, 10.0f, 10.0f}, 3);     // cell -1,0,0

    CHECK(query(grid, {1.0f, 1.0f, 1.0f}, {2.0f, 2.0f, 2.0f}) == std::vector<uint32_t>{1});
    CHECK(query(grid, {-8.0f, 1.0f, 1.0f}, {-7.0f, 2.0f, 2.0f}) == std::vector<uint32_t>{3});
    // A box wide enough to touch the first and last cells picks up all three,
    // including the one in the empty cell between them, which is skipped.
    CHECK(query(grid, {-10.0f, 1.0f, 1.0f}, {205.0f, 2.0f, 2.0f}) ==
          std::vector<uint32_t>{1, 2, 3});
    CHECK(query(grid, {1000.0f, 1000.0f, 1000.0f}, {1001.0f, 1001.0f, 1001.0f}).empty());
}

TEST_CASE("an instance spanning several cells is offered once", "[spatialgrid]") {
    // Without the seen set the caller would test the same wall four times, and
    // a raycast that counts hits would count each of them.
    SpatialGrid grid;
    insertBounds(grid, {10.0f, 10.0f, 0.0f}, {70.0f, 70.0f, 0.0f}, 9);
    CHECK(query(grid, {0.0f, 0.0f, 0.0f}, {128.0f, 128.0f, 0.0f}) ==
          std::vector<uint32_t>{9});
}

TEST_CASE("a query box crossing the origin covers both sides", "[spatialgrid]") {
    // Cell -1 and cell 0 are different cells, so a box straddling zero has to
    // walk both. If toSpatialCell truncated, minCell and maxCell would both be
    // 0 and everything to the west would be invisible.
    SpatialGrid grid;
    insertBounds(grid, {-20.0f, 0.0f, 0.0f}, {-20.0f, 0.0f, 0.0f}, 1);
    insertBounds(grid, {20.0f, 0.0f, 0.0f}, {20.0f, 0.0f, 0.0f}, 2);
    CHECK(query(grid, {-5.0f, 0.0f, 0.0f}, {5.0f, 0.0f, 0.0f}) ==
          std::vector<uint32_t>{1, 2});
}

TEST_CASE("the scratch set is cleared by the query, not by the caller",
          "[spatialgrid]") {
    // Both callers hold one thread_local set and reuse it for every query. If
    // it kept its contents, the second query on a thread would drop every id
    // the first one saw.
    SpatialGrid grid;
    insertBounds(grid, {0.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 1.0f}, 5);

    std::unordered_set<uint32_t> seen{5, 6, 7};
    std::vector<uint32_t> out;
    gatherIds(grid, {0.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 1.0f}, seen,
              [&](uint32_t id) { out.push_back(id); });
    CHECK(out == std::vector<uint32_t>{5});
}

TEST_CASE("inverted bounds file nothing rather than looping backwards",
          "[spatialgrid]") {
    SpatialGrid grid;
    insertBounds(grid, {100.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f}, 1);
    CHECK(grid.empty());
    CHECK(query(grid, {100.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f}).empty());
}

TEST_CASE("erasing takes an instance out of every cell it was in", "[spatialgrid]") {
    SpatialGrid grid;
    insertBounds(grid, {10.0f, 10.0f, 0.0f}, {70.0f, 70.0f, 0.0f}, 1);
    insertBounds(grid, {10.0f, 10.0f, 0.0f}, {70.0f, 70.0f, 0.0f}, 2);
    eraseBounds(grid, {10.0f, 10.0f, 0.0f}, {70.0f, 70.0f, 0.0f}, 1);

    CHECK(query(grid, {0.0f, 0.0f, 0.0f}, {128.0f, 128.0f, 0.0f}) ==
          std::vector<uint32_t>{2});
    // The cells stay, because the zone will fill them again.
    CHECK(grid.size() == 4);
}

TEST_CASE("erasing with the bounds an instance has moved to strands it",
          "[spatialgrid]") {
    // The reason erase takes bounds rather than reading the instance: file at
    // A, move to B, then erase with B, and the entry at A is still there. Both
    // callers erase with the old box for exactly this reason, and this pins
    // what goes wrong if one stops.
    SpatialGrid grid;
    insertBounds(grid, {10.0f, 0.0f, 0.0f}, {10.0f, 0.0f, 0.0f}, 1);   // cell 0
    eraseBounds(grid, {200.0f, 0.0f, 0.0f}, {200.0f, 0.0f, 0.0f}, 1);  // cell 3
    CHECK(query(grid, {10.0f, 0.0f, 0.0f}, {10.0f, 0.0f, 0.0f}) ==
          std::vector<uint32_t>{1});

    eraseBounds(grid, {10.0f, 0.0f, 0.0f}, {10.0f, 0.0f, 0.0f}, 1);
    CHECK(query(grid, {10.0f, 0.0f, 0.0f}, {10.0f, 0.0f, 0.0f}).empty());
}

TEST_CASE("erasing an id that was never filed changes nothing", "[spatialgrid]") {
    SpatialGrid grid;
    insertBounds(grid, {10.0f, 0.0f, 0.0f}, {10.0f, 0.0f, 0.0f}, 1);
    eraseBounds(grid, {10.0f, 0.0f, 0.0f}, {10.0f, 0.0f, 0.0f}, 99);
    eraseBounds(grid, {5000.0f, 0.0f, 0.0f}, {5000.0f, 0.0f, 0.0f}, 1);
    CHECK(query(grid, {10.0f, 0.0f, 0.0f}, {10.0f, 0.0f, 0.0f}) ==
          std::vector<uint32_t>{1});
}

TEST_CASE("a move inside one cell refiles nothing", "[spatialgrid]") {
    SpatialGrid grid;
    insertBounds(grid, {10.0f, 0.0f, 0.0f}, {20.0f, 0.0f, 0.0f}, 1);
    refileBounds(grid, {10.0f, 0.0f, 0.0f}, {20.0f, 0.0f, 0.0f},
                 {11.0f, 0.0f, 0.0f}, {21.0f, 0.0f, 0.0f}, 1);
    // Listed once, not twice: refiling without the check would insert a second
    // entry in the cell it never left.
    auto it = grid.find(GridCell{0, 0, 0});
    REQUIRE(it != grid.end());
    CHECK(it->second == std::vector<uint32_t>{1});
}

TEST_CASE("a move across a cell boundary refiles", "[spatialgrid]") {
    SpatialGrid grid;
    insertBounds(grid, {10.0f, 0.0f, 0.0f}, {10.0f, 0.0f, 0.0f}, 1);
    refileBounds(grid, {10.0f, 0.0f, 0.0f}, {10.0f, 0.0f, 0.0f},
                 {100.0f, 0.0f, 0.0f}, {100.0f, 0.0f, 0.0f}, 1);

    CHECK(query(grid, {10.0f, 0.0f, 0.0f}, {10.0f, 0.0f, 0.0f}).empty());
    CHECK(query(grid, {100.0f, 0.0f, 0.0f}, {100.0f, 0.0f, 0.0f}) ==
          std::vector<uint32_t>{1});
}

TEST_CASE("growing within the same min cell still refiles", "[spatialgrid]") {
    // The max corner crossing a boundary is enough on its own: the instance
    // now reaches a cell it is not filed under.
    SpatialGrid grid;
    insertBounds(grid, {10.0f, 0.0f, 0.0f}, {20.0f, 0.0f, 0.0f}, 1);
    refileBounds(grid, {10.0f, 0.0f, 0.0f}, {20.0f, 0.0f, 0.0f},
                 {10.0f, 0.0f, 0.0f}, {100.0f, 0.0f, 0.0f}, 1);
    CHECK(query(grid, {70.0f, 0.0f, 0.0f}, {70.0f, 0.0f, 0.0f}) ==
          std::vector<uint32_t>{1});
}

// ---- the dense per-group grid a WMO carries for its own triangles ----

TEST_CASE("a box covering the whole group covers every cell", "[spatialgrid]") {
    // Ten cells across an extent of 100, so each cell is 10 wide.
    const auto range = cellRangeCovering(10, 10, 100.0f, 100.0f, {0.0f, 0.0f},
                                         0.0f, 0.0f, 100.0f, 100.0f);
    REQUIRE(range.has_value());
    CHECK(range->minX == 0);
    CHECK(range->minY == 0);
    CHECK(range->maxX == 9);
    CHECK(range->maxY == 9);
    CHECK(range->count() == 100u);
}

TEST_CASE("a small box covers the cells it actually touches", "[spatialgrid]") {
    const auto range = cellRangeCovering(10, 10, 100.0f, 100.0f, {0.0f, 0.0f},
                                         25.0f, 35.0f, 26.0f, 36.0f);
    REQUIRE(range.has_value());
    CHECK(range->minX == 2);
    CHECK(range->maxX == 2);
    CHECK(range->minY == 3);
    CHECK(range->maxY == 3);
    CHECK(range->count() == 1u);
}

TEST_CASE("a box straddling a cell edge covers both", "[spatialgrid]") {
    // The case a collision query depends on: a capsule sitting on the line
    // between two cells has to test the triangles of both, or it falls
    // through wherever the floor triangle happens to be filed.
    const auto range = cellRangeCovering(10, 10, 100.0f, 100.0f, {0.0f, 0.0f},
                                         19.0f, 5.0f, 21.0f, 5.0f);
    REQUIRE(range.has_value());
    CHECK(range->minX == 1);
    CHECK(range->maxX == 2);
}

TEST_CASE("the grid origin shifts the query", "[spatialgrid]") {
    // A group's grid starts at its own bounding box, not at the world origin.
    const auto range = cellRangeCovering(10, 10, 100.0f, 100.0f, {1000.0f, -500.0f},
                                         1025.0f, -465.0f, 1026.0f, -464.0f);
    REQUIRE(range.has_value());
    CHECK(range->minX == 2);
    CHECK(range->minY == 3);
}

TEST_CASE("a box past the far edge is clamped, not extended", "[spatialgrid]") {
    const auto range = cellRangeCovering(10, 10, 100.0f, 100.0f, {0.0f, 0.0f},
                                         50.0f, 50.0f, 5000.0f, 5000.0f);
    REQUIRE(range.has_value());
    CHECK(range->maxX == 9);
    CHECK(range->maxY == 9);
}

TEST_CASE("a box entirely past the grid covers nothing", "[spatialgrid]") {
    // Clamping min to 0 and max to cells-1 can leave min above max, which is
    // the only signal that the box missed: iterating anyway walks backwards
    // over the whole grid.
    CHECK_FALSE(cellRangeCovering(10, 10, 100.0f, 100.0f, {0.0f, 0.0f},
                                  -50.0f, 5.0f, -10.0f, 6.0f).has_value());
    CHECK_FALSE(cellRangeCovering(10, 10, 100.0f, 100.0f, {0.0f, 0.0f},
                                  5.0f, 500.0f, 6.0f, 600.0f).has_value());
}

// Shadowfang Keep's entrance hall: group 38's wall lies flat on the group's
// largest x, -15.488 with the box starting at -75.0405, fifteen 4-yard cells.
// Its offset times cells over extent is the cell count itself, one past the
// last cell, and clamped only from below the face's cell range started past
// its end and the face was filed under no cell: walked through.
TEST_CASE("a face on the grid's far side is filed in the last cell", "[spatialgrid]") {
    const float minX = -75.0405349731f, maxX = -15.4883928299f;
    const int cells = 15;
    const float inv = static_cast<float>(cells) / (maxX - minX);
    CHECK(static_cast<int>((maxX - minX) * inv) == cells);  // the trap itself
    CHECK(gridCellIndex(maxX - minX, inv, cells) == cells - 1);
    CHECK(gridCellIndex(0.0f, inv, cells) == 0);
    CHECK(gridCellIndex(-3.0f, inv, cells) == 0);
    CHECK(gridCellIndex(1e6f, inv, cells) == cells - 1);
    // Ten cells over 100: exactly 100 is cell 9, 99.9 too, 90 is cell 9.
    CHECK(gridCellIndex(100.0f, 0.1f, 10) == 9);
    CHECK(gridCellIndex(99.9f, 0.1f, 10) == 9);
    CHECK(gridCellIndex(89.9f, 0.1f, 10) == 8);
}

TEST_CASE("a box touching the far side reaches the last cell", "[spatialgrid]") {
    // Its near edge exactly on the side: the faces lying there are in reach.
    const auto range = cellRangeCovering(10, 10, 100.0f, 100.0f, {0.0f, 0.0f},
                                         100.0f, 100.0f, 104.0f, 104.0f);
    REQUIRE(range.has_value());
    CHECK(range->minX == 9);
    CHECK(range->maxX == 9);
    CHECK(range->minY == 9);
    CHECK(range->maxY == 9);
    // A hair beyond it reaches nothing, as before.
    CHECK_FALSE(cellRangeCovering(10, 10, 100.0f, 100.0f, {0.0f, 0.0f},
                                  100.01f, 5.0f, 104.0f, 6.0f).has_value());
    CHECK_FALSE(cellRangeCovering(10, 10, 100.0f, 100.0f, {0.0f, 0.0f},
                                  5.0f, 100.01f, 6.0f, 104.0f).has_value());
    // The group's own numbers, the query box at the wall.
    const float minX = -75.0405349731f, maxX = -15.4883928299f;
    const auto wall = cellRangeCovering(15, 14, maxX - minX, 52.1f, {minX, -35.7335f},
                                        maxX, 5.0f, maxX + 1.0f, 7.0f);
    REQUIRE(wall.has_value());
    CHECK(wall->minX == 14);
    CHECK(wall->maxX == 14);
}

namespace {

/// A building group's grid as WMORenderer::GroupResources builds and asks
/// it: faces filed by faceCellRange into a floor and a wall list per cell,
/// queries answered from the cells cellRangeCovering names.
struct EdgeGroup {
    static constexpr float kCell = 4.0f;  // COLLISION_CELL_SIZE
    glm::vec2 origin{0.0f, 0.0f};
    glm::vec2 extent{100.0f, 80.0f};
    int cellsX = 25, cellsY = 20;
    wowee::rendering::CollisionCellLists floors, walls;

    struct Face {
        glm::vec2 lo, hi;
        bool floor;
    };
    void build(const std::vector<Face>& faces) {
        const float invW = static_cast<float>(cellsX) / extent.x;
        const float invH = static_cast<float>(cellsY) / extent.y;
        const size_t cells = static_cast<size_t>(cellsX * cellsY);
        floors.begin(cells);
        walls.begin(cells);
        std::vector<CellRange> ranges;
        for (const Face& f : faces) {
            ranges.push_back(faceCellRange(cellsX, cellsY, invW, invH, origin, f.lo.x, f.lo.y, f.hi.x, f.hi.y));
            for (int y = ranges.back().minY; y <= ranges.back().maxY; ++y)
                for (int x = ranges.back().minX; x <= ranges.back().maxX; ++x)
                    (f.floor ? floors : walls).count(static_cast<size_t>(y * cellsX + x));
        }
        floors.allocate();
        walls.allocate();
        for (size_t i = 0; i < faces.size(); ++i)
            for (int y = ranges[i].minY; y <= ranges[i].maxY; ++y)
                for (int x = ranges[i].minX; x <= ranges[i].maxX; ++x)
                    (faces[i].floor ? floors : walls).add(static_cast<size_t>(y * cellsX + x), static_cast<uint32_t>(i));
        floors.end();
        walls.end();
    }
    enum class Kind { Floor, Wall, All };
    std::set<uint32_t> query(Kind kind, glm::vec2 lo, glm::vec2 hi) const {
        std::set<uint32_t> out;
        const auto range = cellRangeCovering(cellsX, cellsY, extent.x, extent.y, origin, lo.x, lo.y, hi.x, hi.y);
        if (!range) return out;
        for (int y = range->minY; y <= range->maxY; ++y) {
            for (int x = range->minX; x <= range->maxX; ++x) {
                const size_t c = static_cast<size_t>(y * cellsX + x);
                if (kind != Kind::Wall) for (uint32_t f : floors.cell(c)) out.insert(f);
                if (kind != Kind::Floor) for (uint32_t f : walls.cell(c)) out.insert(f);
            }
        }
        return out;
    }
};

}  // namespace

// The faces on a group's far sides, where its doorways and outer walls are:
// one flat on the largest x, one on the largest y, one in that corner, and a
// floor reaching the corner. Each is found by every kind of query the
// building's grid answers. Before, the three walls were filed under no cell
// at all, and a query starting exactly on the far side found nothing.
TEST_CASE("faces on a group's far sides are found by every query", "[spatialgrid]") {
    EdgeGroup g;
    enum : uint32_t { WallMaxX, WallMaxY, WallCorner, FloorCorner };
    g.build({{{100.0f, 30.0f}, {100.0f, 40.0f}, false},
             {{50.0f, 80.0f}, {60.0f, 80.0f}, false},
             {{100.0f, 70.0f}, {100.0f, 80.0f}, false},
             {{90.0f, 70.0f}, {100.0f, 80.0f}, true}});
    using K = EdgeGroup::Kind;
    // The floor ray: a point query, here exactly on the far side.
    CHECK(g.query(K::Floor, {100.0f, 75.0f}, {100.0f, 75.0f}).count(FloorCorner) == 1);
    // The walk's gather: a box round a character just outside the wall.
    CHECK(g.query(K::All, {99.9f, 34.4f}, {101.1f, 35.6f}).count(WallMaxX) == 1);
    CHECK(g.query(K::All, {54.4f, 79.9f}, {55.6f, 81.1f}).count(WallMaxY) == 1);
    CHECK(g.query(K::All, {99.4f, 79.4f}, {100.6f, 80.6f}) ==
          std::set<uint32_t>{WallCorner, FloorCorner});
    // The wall checks ask the wall lists alone.
    CHECK(g.query(K::Wall, {99.9f, 34.4f}, {101.1f, 35.6f}) == std::set<uint32_t>{WallMaxX});
    // The camera: a box round the eye at the corner.
    CHECK(g.query(K::All, {55.0f, 75.0f}, {105.0f, 85.0f}) ==
          std::set<uint32_t>{WallMaxY, WallCorner, FloorCorner});
    // Line of sight: a ray from outside across the wall, its box clipped to
    // the group's and grown by a yard (trianglesAlongRay).
    CHECK(g.query(K::All, {89.0f, 34.0f}, {101.0f, 36.0f}).count(WallMaxX) == 1);
    // A query wholly beyond the far sides still finds nothing.
    CHECK(g.query(K::All, {100.5f, 30.0f}, {105.0f, 40.0f}).empty());
    CHECK(g.query(K::All, {50.0f, 80.5f}, {60.0f, 90.0f}).empty());
    CHECK(g.query(K::All, {-9.0f, 30.0f}, {-0.5f, 40.0f}).empty());

    // What the build did before: the near end clamped from below only, so a
    // face flat on the far side started one past the last cell.
    const float invW = static_cast<float>(g.cellsX) / g.extent.x;
    const int oldX0 = std::max(0, static_cast<int>((100.0f - g.origin.x) * invW));
    const int oldX1 = std::min(g.cellsX - 1, static_cast<int>((100.0f - g.origin.x) * invW));
    CHECK(oldX0 > oldX1);  // no cell
}

TEST_CASE("a building group files its faces by the clamped cell range", "[spatialgrid]") {
    const std::string wmo = wowee::test::slurp("src/rendering/wmo_renderer.cpp");
    CHECK(wmo.find("faceCellRange(gridCellsX, gridCellsY, invCellW, invCellH, gridOrigin,") != std::string::npos);
    CHECK(wmo.find("c.x0 = std::max(0,") == std::string::npos);
    // Every query of the group's grid - floor rays, wall checks, the walk's
    // gather, the camera, line of sight - goes through the one cell range.
    CHECK(wmo.find("const auto range = cellRangeCovering(") != std::string::npos);
}

TEST_CASE("a group with no grid answers nothing", "[spatialgrid]") {
    CHECK_FALSE(cellRangeCovering(0, 10, 100.0f, 100.0f, {0.0f, 0.0f},
                                  0.0f, 0.0f, 1.0f, 1.0f).has_value());
    CHECK_FALSE(cellRangeCovering(10, 0, 100.0f, 100.0f, {0.0f, 0.0f},
                                  0.0f, 0.0f, 1.0f, 1.0f).has_value());
}

TEST_CASE("a flat group does not divide by zero", "[spatialgrid]") {
    // A doorway or a railing can be modelled as a single plane, so one extent
    // is genuinely zero. The guard keeps the cell size finite; what matters is
    // that an answer comes back at all.
    const auto range = cellRangeCovering(4, 4, 100.0f, 0.0f, {0.0f, 0.0f},
                                         0.0f, 0.0f, 100.0f, 0.0f);
    REQUIRE(range.has_value());
    CHECK(range->minY == 0);
}

// An addon's model a million times as large, or of no size at all, hung the client in filing it.
TEST_CASE("a box without end is filed once and found by every query", "[spatial]") {
    using namespace wowee::rendering;
    const float inf = std::numeric_limits<float>::infinity(), nan = std::numeric_limits<float>::quiet_NaN();
    const std::vector<std::pair<glm::vec3, glm::vec3>> boxes = {
        {glm::vec3(-1e9f), glm::vec3(1e9f)}, {glm::vec3(-inf), glm::vec3(inf)}, {glm::vec3(-1e6f), glm::vec3(1e6f)}};
    for (const auto& [lo, hi] : boxes) {
        SpatialGrid grid;
        insertBounds(grid, glm::vec3(0.0f), glm::vec3(10.0f), 1);
        insertBounds(grid, lo, hi, 2);
        CHECK(grid.size() == 2);
        std::unordered_set<uint32_t> seen;
        std::vector<uint32_t> found;
        const auto query = [&](const glm::vec3& a, const glm::vec3& b) {
            found.clear();
            gatherIds(grid, a, b, seen, [&](uint32_t id) { found.push_back(id); });
            std::sort(found.begin(), found.end());
            return found;
        };
        CHECK(query(glm::vec3(1.0f), glm::vec3(2.0f)) == std::vector<uint32_t>{1, 2});
        CHECK(query(glm::vec3(500.0f), glm::vec3(501.0f)) == std::vector<uint32_t>{2});
        CHECK(query(glm::vec3(-200.0f), glm::vec3(200.0f)) == std::vector<uint32_t>{1, 2});
        CHECK(query(glm::vec3(-1e8f), glm::vec3(1e8f)) == std::vector<uint32_t>{1, 2});
        refileBounds(grid, lo, hi, glm::vec3(500.0f), glm::vec3(501.0f), 2);
        CHECK(query(glm::vec3(1.0f), glm::vec3(2.0f)) == std::vector<uint32_t>{1});
        CHECK(query(glm::vec3(500.0f), glm::vec3(501.0f)) == std::vector<uint32_t>{2});
        // What is no number, somewhere and out again.
        refileBounds(grid, glm::vec3(500.0f), glm::vec3(501.0f), glm::vec3(nan), glm::vec3(nan), 2);
        eraseBounds(grid, glm::vec3(nan), glm::vec3(nan), 2);
        CHECK(query(glm::vec3(-1e8f), glm::vec3(1e8f)) == std::vector<uint32_t>{1});
    }
    // As large as anything in the world, in its cells.
    SpatialGrid grid;
    insertBounds(grid, glm::vec3(-1000.0f), glm::vec3(1000.0f), 3);
    CHECK(grid.count(kEverywhere) == 0);
}
