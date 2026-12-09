// Which skin sections a unit model shows with no geoset filter: all of them
// for a creature model (FUN_00832ea0 builds every section visible), all but
// the cloak and eye glow for a model the character component dresses.
#include <catch_amalgamated.hpp>

#include "rendering/m2_section_visibility.hpp"

using namespace wowee::rendering;

TEST_CASE("a creature model shows every section, its 1501 included", "[m2]") {
    // Creature\CrackElf\CrackElfMale.m2 (Wretched Thug, display 15513):
    // textures 11 (monster skin), 0, 0, 0; sections 0, 7, 0, 401, 1501, 1301,
    // 1202, 302. Its 1501 is the upper half of its back.
    const std::vector<uint32_t> crackElf = {11, 0, 0, 0};
    const bool dressed = m2ModelDressedByCharacterComponent(crackElf);
    CHECK_FALSE(dressed);
    for (uint16_t id : {0, 7, 401, 1501, 1301, 1202, 302, 1701, 1801}) {
        CHECK_FALSE(m2UnfilteredSectionHidden(dressed, id));
    }
}

TEST_CASE("a character-component model leaves out cloak and eye glow unfiltered", "[m2]") {
    // A race model: body skin (1), cape (2), hair (6).
    const std::vector<uint32_t> humanMale = {1, 2, 6};
    const bool dressed = m2ModelDressedByCharacterComponent(humanMale);
    CHECK(dressed);
    CHECK(m2UnfilteredSectionHidden(dressed, 1501));
    CHECK(m2UnfilteredSectionHidden(dressed, 1502));
    CHECK(m2UnfilteredSectionHidden(dressed, 1701));
    CHECK(m2UnfilteredSectionHidden(dressed, 1801));
    CHECK_FALSE(m2UnfilteredSectionHidden(dressed, 0));
    CHECK_FALSE(m2UnfilteredSectionHidden(dressed, 1301));
    CHECK_FALSE(m2UnfilteredSectionHidden(dressed, 1401));
    CHECK_FALSE(m2UnfilteredSectionHidden(dressed, 1901));
}
