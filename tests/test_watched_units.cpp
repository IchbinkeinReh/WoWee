// WatchedUnits (game/watched_units.hpp): the channel, fishing-line and loot
// sparkle passes look at these units alone. One missed leaves a channel without
// its effect; one kept past its time holds an effect that has ended.
#include <catch_amalgamated.hpp>

#include "game/watched_units.hpp"

#include <map>
#include <memory>
#include <vector>

namespace {

struct Unit {
    uint32_t spell = 0;
};

struct World {
    std::map<uint64_t, std::shared_ptr<Unit>> units;
    wowee::game::WatchedUnits watched;

    std::vector<uint64_t> pass() {
        std::vector<uint64_t> seen;
        watched.visit(
            [&](uint64_t guid) {
                const auto it = units.find(guid);
                return it == units.end() ? nullptr : it->second;
            },
            [](const Unit& unit) { return unit.spell != 0; },
            [&](uint64_t guid, const Unit&) { seen.push_back(guid); });
        return seen;
    }
};

}  // namespace

TEST_CASE("a unit heard of is visited every pass while its field holds", "[watched_units]") {
    World world;
    world.units[1] = std::make_shared<Unit>(Unit{7});
    world.units[2] = std::make_shared<Unit>(Unit{7});  // never said
    world.watched.heard(1);
    world.watched.heard(1);
    CHECK(world.pass() == std::vector<uint64_t>{1});
    CHECK(world.pass() == std::vector<uint64_t>{1});
}

TEST_CASE("a unit whose field ended is dropped, and watched again when said", "[watched_units]") {
    World world;
    world.units[1] = std::make_shared<Unit>(Unit{7});
    world.watched.heard(1);
    world.units[1]->spell = 0;
    CHECK(world.pass().empty());
    CHECK(world.watched.size() == 0);
    world.units[1]->spell = 8;
    world.watched.heard(1);
    CHECK(world.pass() == std::vector<uint64_t>{1});
}

TEST_CASE("a unit gone from the world is dropped, the others stay", "[watched_units]") {
    World world;
    for (uint64_t guid : {1, 2, 3}) {
        world.units[guid] = std::make_shared<Unit>(Unit{7});
        world.watched.heard(guid);
    }
    world.units.erase(2);
    CHECK(world.pass().size() == 2);
    CHECK(world.watched.size() == 2);
}
