// The terrain mega buffers' fixed slots (rendering/terrain_mega_slots.hpp),
// driven the way TerrainRenderer drives them on a long multi-zone flight:
// tiles streamed in a few chunks a frame, unloaded behind the player, loaded
// again on the way back, a tile left while still loading, more chunks than
// slots (the rest fall back to buffers of their own), and every slot given
// back only once the frames in flight are done with it (deferAfterAllFrameFences).
#include <catch_amalgamated.hpp>

#include "rendering/terrain_mega_slots.hpp"

#include <cstdint>
#include <cstdlib>
#include <deque>
#include <map>
#include <utility>
#include <vector>

using wowee::rendering::TerrainMegaSlots;

namespace {

constexpr uint32_t kSlots = 8192;            // TerrainRenderer::kMegaSlots
constexpr int kChunksPerTile = 256;
constexpr uint64_t kFramesInFlight = 2;      // MAX_FRAMES_IN_FLIGHT
constexpr int kChunksPerFrame = 96;          // incremental upload per frame

struct Chunk {
    uint64_t id = 0;
    int32_t slot = -1;  // -1: buffers of its own
};

struct Tile {
    std::vector<Chunk> chunks;
    int next = 0;  // next chunk index to upload
};

struct PendingFree {
    uint64_t readyAt = 0;  // the frame from which no frame in flight reads it
    int32_t slot = -1;
};

class Flight {
public:
    TerrainMegaSlots slots{kSlots};
    std::map<std::pair<int, int>, Tile> tiles;
    std::deque<PendingFree> frees;
    std::vector<uint64_t> slotContent = std::vector<uint64_t>(kSlots, 0);  // what the GPU copy left there
    std::vector<uint64_t> lastRead = std::vector<uint64_t>(kSlots, 0);    // the last frame that drew it
    std::vector<bool> everRead = std::vector<bool>(kSlots, false);
    uint64_t frame = 1;
    uint64_t nextId = 1;
    uint64_t errors = 0;
    uint64_t fallbacks = 0;
    uint64_t reuses = 0;
    uint64_t stagingFailures = 0;

    void upload(Tile& tile) {
        for (int n = 0; n < kChunksPerFrame && tile.next < kChunksPerTile; ++n, ++tile.next) {
            Chunk c;
            c.id = nextId++;
            int32_t slot = slots.take();
            // Now and then the copy cannot be staged: the slot goes back at once.
            if (slot >= 0 && c.id % 97 == 0) {
                if (!slots.give(static_cast<uint32_t>(slot))) ++errors;
                ++stagingFailures;
                slot = -1;
            }
            if (slot >= 0) {
                // Not reused while a frame in flight may still draw from it.
                if (everRead[slot]) {
                    ++reuses;
                    if (frame < lastRead[slot] + kFramesInFlight) ++errors;
                }
                slotContent[slot] = c.id;
            } else {
                ++fallbacks;
            }
            c.slot = slot;
            tile.chunks.push_back(c);
        }
    }

    void destroy(Tile& tile) {
        for (const Chunk& c : tile.chunks) {
            if (c.slot >= 0) frees.push_back({frame + kFramesInFlight, c.slot});
        }
        tile.chunks.clear();
    }

    void beginFrame() {
        // The deferred frees whose frames in flight have all been fenced.
        while (!frees.empty() && frees.front().readyAt <= frame) {
            if (!slots.give(static_cast<uint32_t>(frees.front().slot))) ++errors;
            frees.pop_front();
        }
    }

    void draw() {
        std::vector<bool> used(kSlots, false);
        uint32_t inSlots = 0;
        for (auto& [coord, tile] : tiles) {
            for (const Chunk& c : tile.chunks) {
                if (c.slot < 0) continue;
                ++inSlots;
                const auto s = static_cast<uint32_t>(c.slot);
                if (used[s]) ++errors;                    // two live chunks in one slot
                if (slotContent[s] != c.id) ++errors;     // another chunk's mesh in its slot
                if (!slots.isHeld(s)) ++errors;
                used[s] = true;
                lastRead[s] = frame;
                everRead[s] = true;
            }
        }
        if (slots.heldCount() != inSlots + frees.size()) ++errors;
        ++frame;
    }

    /// One frame at (px, py) in tiles: load within `load`, unload beyond `keep`.
    void step(double px, double py, int load, int keep) {
        beginFrame();
        const int cx = static_cast<int>(px);
        const int cy = static_cast<int>(py);
        for (auto it = tiles.begin(); it != tiles.end();) {
            if (std::abs(it->first.first - cx) > keep || std::abs(it->first.second - cy) > keep) {
                destroy(it->second);  // also a tile left while still loading
                it = tiles.erase(it);
            } else {
                ++it;
            }
        }
        // Nearest unfinished tile first, a frame's worth of chunks.
        for (int r = 0; r <= load; ++r) {
            bool uploaded = false;
            for (int dy = -r; dy <= r && !uploaded; ++dy) {
                for (int dx = -r; dx <= r && !uploaded; ++dx) {
                    if (std::abs(dx) != r && std::abs(dy) != r) continue;
                    Tile& t = tiles[{cx + dx, cy + dy}];
                    if (t.next < kChunksPerTile) {
                        upload(t);
                        uploaded = true;
                    }
                }
            }
            if (uploaded) break;
        }
        draw();
    }
};

}  // namespace

TEST_CASE("a slot given back twice or never taken is refused", "[terrain_mega_slots]") {
    TerrainMegaSlots slots(4);
    const int32_t a = slots.take();
    const int32_t b = slots.take();
    REQUIRE(a == 0);
    REQUIRE(b == 1);
    CHECK(slots.heldCount() == 2);
    CHECK(slots.give(static_cast<uint32_t>(a)));
    CHECK_FALSE(slots.give(static_cast<uint32_t>(a)));  // double free
    CHECK_FALSE(slots.give(3));                        // never taken
    CHECK_FALSE(slots.give(99));                       // out of range
    CHECK(slots.refusals() == 3);
    CHECK(slots.heldCount() == 1);
    CHECK(slots.freeCount() == 3);

    // The slot given back once comes back once.
    CHECK(slots.take() == a);
    CHECK(slots.take() == 2);
    CHECK(slots.take() == 3);
    CHECK(slots.take() == -1);  // all held: the chunk gets buffers of its own
    CHECK(slots.heldCount() == 4);
    CHECK(slots.isHeld(static_cast<uint32_t>(b)));
}

TEST_CASE("a long multi-zone flight never puts two live chunks in one slot", "[terrain_mega_slots]") {
    Flight f;
    // Out across ~70 tiles with a weave, so tiles enter and leave on both
    // axes; 7 x 7 = 49 tiles are loaded (12544 chunks), more than the 8192
    // slots, so chunks fall back too.
    const int load = 3;
    const int keep = 4;
    double x = 2.0;
    double y = 30.0;
    for (int i = 0; i < 2800; ++i) {
        x += 0.025;
        y = 30.0 + 2.5 * ((i / 400) % 2 ? 1.0 : -1.0) * ((i % 400) / 400.0);
        f.step(x, y, load, keep);
    }
    // And back over the same tiles: unloaded ones are loaded again.
    for (int i = 0; i < 2800; ++i) {
        x -= 0.025;
        f.step(x, y, load, keep);
    }
    // A far port: everything goes, a new place comes in.
    for (int i = 0; i < 400; ++i) f.step(10.5, 10.5, load, keep);
    // Turning back and forth on a tile border: the same tiles leave and return.
    for (int i = 0; i < 1200; ++i) f.step(20.0 + ((i / 37) % 2 ? 0.6 : -0.6), 20.5, load, 1);

    CHECK(f.errors == 0);
    CHECK(f.slots.refusals() == 0);
    CHECK(f.reuses > 10000);       // slots really were used again
    CHECK(f.fallbacks > 0);        // and ran out at times
    CHECK(f.stagingFailures > 0);

    // Everything unloaded: once the frames in flight pass, every slot is free.
    for (auto& [coord, tile] : f.tiles) f.destroy(tile);
    f.tiles.clear();
    for (uint64_t i = 0; i <= kFramesInFlight; ++i) {
        f.beginFrame();
        f.draw();
    }
    CHECK(f.errors == 0);
    CHECK(f.slots.heldCount() == 0);
    CHECK(f.slots.freeCount() == kSlots);
}
