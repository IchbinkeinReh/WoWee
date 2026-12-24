// CharSections: the head's layers as the client composites them.
//
// Beside the face, the client paints the facial hair row's two textures and the
// hair row's scalp (its second and third) onto the head's two regions, in that
// order: face, facial hair, scalp. The reader dropped both.
#include <catch_amalgamated.hpp>
#include "test_support.hpp"

#include "pipeline/char_sections.hpp"
#include "pipeline/dbc_layout.hpp"
#include "pipeline/dbc_loader.hpp"

#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace wowee::pipeline;

namespace {
std::vector<uint8_t> charSectionsDbc(const std::vector<std::vector<std::string>>& rows) {
    // ID, Race, Sex, BaseSection, Variation, Colour, Tex1, Tex2, Tex3, Flags.
    std::string strings(1, '\0');
    std::vector<std::vector<uint32_t>> records;
    for (const auto& row : rows) {
        std::vector<uint32_t> rec;
        for (size_t i = 0; i < 10; ++i) {
            if (i >= 6 && i <= 8) {
                if (row[i].empty()) {
                    rec.push_back(0);
                } else {
                    rec.push_back(static_cast<uint32_t>(strings.size()));
                    strings += row[i];
                    strings.push_back('\0');
                }
            } else {
                rec.push_back(static_cast<uint32_t>(std::stoul(row[i])));
            }
        }
        records.push_back(rec);
    }
    std::vector<uint8_t> data = {'W', 'D', 'B', 'C'};
    auto u32 = [&](uint32_t v) {
        for (int b = 0; b < 4; ++b) data.push_back(static_cast<uint8_t>(v >> (8 * b)));
    };
    u32(static_cast<uint32_t>(records.size()));
    u32(10);
    u32(40);
    u32(static_cast<uint32_t>(strings.size()));
    for (const auto& rec : records)
        for (uint32_t v : rec) u32(v);
    data.insert(data.end(), strings.begin(), strings.end());
    return data;
}
}  // namespace

TEST_CASE("the head's layers: face, facial hair, then scalp", "[char_sections]") {
    DBCFile dbc;
    REQUIRE(dbc.load(charSectionsDbc({
        {"1", "3", "0", "0", "0", "1", "Skin01.blp", "", "", "0"},
        {"2", "3", "0", "1", "4", "1", "FaceLower04_01.blp", "FaceUpper04_01.blp", "", "0"},
        {"3", "3", "0", "2", "5", "2", "FacialLowerHair05_02.blp", "FacialUpperHair05_02.blp", "", "0"},
        {"4", "3", "0", "3", "6", "2", "Hair06_02.blp", "ScalpLowerHair06_02.blp", "ScalpUpperHair06_02.blp", "0"},
    })));
    CharSectionsFields f;
    CharacterAppearance who{.raceId = 3, .sexId = 0, .skinId = 1, .faceId = 4, .hairStyleId = 6, .hairColorId = 2,
                            .facialHairId = 5};
    const CharacterSectionTextures t = resolveCharacterSections(&dbc, f, who);
    CHECK(t.hair == "Hair06_02.blp");
    CHECK(t.scalpLower == "ScalpLowerHair06_02.blp");
    CHECK(t.scalpUpper == "ScalpUpperHair06_02.blp");
    CHECK(t.facialLower == "FacialLowerHair05_02.blp");
    CHECK(t.facialUpper == "FacialUpperHair05_02.blp");

    const auto layers = faceRegionLayers(t);
    REQUIRE(layers.size() == 6);
    const std::vector<std::pair<std::string, bool>> want = {
        {"FaceLower04_01.blp", true},       {"FaceUpper04_01.blp", false},
        {"FacialLowerHair05_02.blp", true}, {"FacialUpperHair05_02.blp", false},
        {"ScalpLowerHair06_02.blp", true},  {"ScalpUpperHair06_02.blp", false}};
    for (size_t i = 0; i < want.size(); ++i) {
        CHECK(layers[i].path == want[i].first);
        CHECK(layers[i].lower == want[i].second);
    }

    // The facial hair row is the style's in the HAIR colour; a caller
    // without the style gets none.
    who.facialHairId = -1;
    CHECK(resolveCharacterSections(&dbc, f, who).facialLower.empty());
    who.facialHairId = 5;
    who.hairColorId = 1;
    CHECK(resolveCharacterSections(&dbc, f, who).facialLower.empty());
}

TEST_CASE("head layers the data does not carry are dropped, as the client skips them", "[char_sections]") {
    // 3.3.5a's own rows: a Blood Elf male's facial hair and scalp name
    // FacialLowerHair00_00.blp and ScalpLowerHair00_00.blp, which no archive
    // has. The client composites a head layer only once its image loaded; here
    // the name never reaches the compositor.
    DBCFile dbc;
    REQUIRE(dbc.load(charSectionsDbc({
        {"1", "10", "0", "0", "0", "0", "BloodElfMaleSkin00_00.blp", "", "", "0"},
        {"2", "10", "0", "1", "0", "0", "BloodElfMaleFaceLower00_00.blp", "BloodElfMaleFaceUpper00_00.blp", "",
         "0"},
        {"3", "10", "0", "2", "0", "0", "FacialLowerHair00_00.blp", "FacialUpperHair00_00.blp", "", "0"},
        {"4", "10", "0", "3", "0", "0", "Hair00_00.blp", "ScalpLowerHair00_00.blp", "ScalpUpperHair00_00.blp",
         "0"},
        {"5", "10", "0", "4", "0", "0", "BloodElfMaleNakedPelvisSkin00_00.blp", "", "", "0"},
    })));
    CharSectionsFields f;
    const CharacterAppearance who{.raceId = 10, .sexId = 0, .skinId = 0, .faceId = 0, .hairStyleId = 0,
                                  .hairColorId = 0, .facialHairId = 0};
    auto shipped = [](const std::string& path, void*) {
        return path.find("FacialLowerHair") == std::string::npos &&
               path.find("FacialUpperHair") == std::string::npos && path.find("Scalp") == std::string::npos;
    };
    const CharacterSectionTextures t = resolveCharacterSections(&dbc, f, who, shipped, nullptr);
    CHECK(t.facialLower.empty());
    CHECK(t.facialUpper.empty());
    CHECK(t.scalpLower.empty());
    CHECK(t.scalpUpper.empty());
    // What is there is untouched.
    CHECK(t.bodySkin == "BloodElfMaleSkin00_00.blp");
    CHECK(t.hair == "Hair00_00.blp");
    CHECK(t.faceLower == "BloodElfMaleFaceLower00_00.blp");
    REQUIRE(t.underwear.size() == 1);

    const auto layers = faceRegionLayers(t);
    REQUIRE(layers.size() == 2);
    CHECK(layers[0].path == "BloodElfMaleFaceLower00_00.blp");
    CHECK(layers[1].path == "BloodElfMaleFaceUpper00_00.blp");

    // Without a way to ask, every name is kept.
    CHECK(resolveCharacterSections(&dbc, f, who).facialLower == "FacialLowerHair00_00.blp");
}

namespace {
std::string sourceText(const char* path) {
    std::ifstream in(std::string(WOWEE_SOURCE_DIR) + "/" + path, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}
size_t occurrences(const std::string& text, const std::string& what) {
    size_t n = 0;
    for (size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + 1)) ++n;
    return n;
}
}  // namespace

// T333: the composite with gear placed its base layers by a name table of its
// own, which knows no beard or scalp file and put them in the middle of the
// body. Both composites place by the one table, which asks the head's layers
// first; and a creature's extra (CreatureDisplayInfoExtra) brings its facial
// hair as a player does.
TEST_CASE("every composite places the head's layers on the face", "[char_sections]") {
    const std::string renderer = sourceText("src/rendering/character_renderer.cpp");
    REQUIRE_FALSE(renderer.empty());
    CHECK(occurrences(renderer, "find(\"faceupper\")") == 1);   // regionFor alone
    CHECK(occurrences(renderer, "layerRegionOf(faceRegionLayers_,") == 2);
    const std::string spawner = sourceText("src/core/entity_spawner.cpp");
    REQUIRE_FALSE(spawner.empty());
    CHECK(spawner.find("who.facialHairId = extraCopy.facialHairId") != std::string::npos);
    CHECK(spawner.find("pipeline::faceRegionLayers(sections)") != std::string::npos);
    const std::string processing = sourceText("src/core/entity_spawner_processing.cpp");
    CHECK(processing.find("charRenderer->setFaceRegionLayer(path, lower)") != std::string::npos);
}

// U26: the composite with gear pasted a head layer at its own size. Human
// facial hair and scalp art is 128x64 / 128x32 against a 512 body's 256x128 /
// 256x64 face regions, so it sat in the regions' top-left quarter and its black
// texels and goatee lay over the eyes, nose and mouth of the human illusion.
// Both composites fit a region layer to its region's size, as the client's the
// client grows a smaller section 2x.
TEST_CASE("every composite fits a head layer to its region's size", "[char_sections]") {
    const std::string renderer = sourceText("src/rendering/character_renderer.cpp");
    REQUIRE_FALSE(renderer.empty());
    const size_t regions = renderer.find("VkTexture* CharacterRenderer::compositeWithRegions(");
    REQUIRE(regions != std::string::npos);
    const size_t gear = renderer.find("// Expected region sizes on the 256x256 base atlas", regions);
    REQUIRE(gear != std::string::npos);
    const std::string heads = renderer.substr(regions, gear - regions);
    CHECK(heads.find("blitOverlayResampled(composite, width, height, overlay, dstX, dstY, wantW, wantH)") !=
          std::string::npos);
    CHECK(heads.find("const int wantW = region.w * coordScale;") != std::string::npos);
    const size_t first = renderer.find("VkTexture* CharacterRenderer::compositeTextures(");
    REQUIRE(first != std::string::npos);
    CHECK(renderer.find("blitOverlayResampled(composite, width, height, overlay,", first) < regions);
}

// T334: the wind rider and gryphon cubs (displays 30413/30412) were answered
// with the taxi models before CreatureDisplayInfo was asked, so the cub was a
// white grown-up wyvern. The client names a creature's model by its display row
// alone; no display id is special, neither for a creature nor for the taxi.
TEST_CASE("no display id names a model of its own", "[char_sections][creature_display]") {
    const std::string spawner = sourceText("src/core/entity_spawner.cpp");
    REQUIRE_FALSE(spawner.empty());
    const size_t begin = spawner.find("std::string EntitySpawner::getModelPathForDisplayId(");
    REQUIRE(begin != std::string::npos);
    const size_t end = spawner.find("EntitySpawner::setMirrorLook", begin);
    REQUIRE(end != std::string::npos);
    const std::string body = spawner.substr(begin, end - begin);
    CHECK(body.find("displayId == 3") == std::string::npos);
    CHECK(body.find("case 3") == std::string::npos);
    CHECK(body.find(".m2\"") == std::string::npos);
    const std::string movement = sourceText("src/game/movement_handler.cpp");
    REQUIRE_FALSE(movement.empty());
    CHECK(movement.find("30412u") == std::string::npos);
    CHECK(movement.find("30413u") == std::string::npos);
}

// A creature that arrives lying as dead, sitting, sleeping or kneeling (its
// stand state at creation) takes that pose where its model plays it through
// a Fallback too - many creature models have no Dead sequence of their own
// and stood until something asked their base animation.
TEST_CASE("a creature arrives in its stand state's pose where a Fallback plays it", "[char_sections][animation]") {
    const std::string spawner = sourceText("src/core/entity_spawner.cpp");
    REQUIRE_FALSE(spawner.empty());
    const size_t begin = spawner.find("void EntitySpawner::playCreatureSpawnPose(");
    REQUIRE(begin != std::string::npos);
    const size_t end = spawner.find("startFadeIn(instanceId", begin);
    REQUIRE(end != std::string::npos);
    const std::string body = spawner.substr(begin, end - begin);
    CHECK(body.find("playsAnimation(instanceId, standLoop)") != std::string::npos);
    CHECK(body.find("hasAnimation(instanceId, standLoop)") == std::string::npos);
    CHECK(body.find("playsAnimation(instanceId, rendering::anim::DEAD)") != std::string::npos);
    CHECK(body.find("hasAnimation(instanceId, rendering::anim::DEAD)") == std::string::npos);
    const std::string renderer = sourceText("src/rendering/character_renderer.cpp");
    const size_t plays = renderer.find("bool CharacterRenderer::playsAnimation(");
    REQUIRE(plays != std::string::npos);
    CHECK(renderer.find("anim::modelPlays(anim::animationData(), animationId", plays) != std::string::npos);
}

// A creature already dead when it comes into view lies at once; the fall is
// played only where a unit in view dies.
TEST_CASE("a creature dead on arrival lies and does not fall again", "[char_sections][animation]") {
    const std::string spawner = sourceText("src/core/entity_spawner.cpp");
    REQUIRE_FALSE(spawner.empty());
    const size_t begin = spawner.find("} else if (deadCreatureGuids_.count(guid)) {");
    REQUIRE(begin != std::string::npos);
    const size_t end = spawner.find("} else {", begin);
    REQUIRE(end != std::string::npos);
    const std::string body = spawner.substr(begin, end - begin);
    CHECK(body.find("rendering::anim::DEAD, true") != std::string::npos);
    CHECK(body.find("rendering::anim::DEATH") == std::string::npos);
    const std::string renderer = sourceText("src/rendering/character_renderer.cpp");
    CHECK(renderer.find("const bool arrivedDead = !it->second.unitAnimation && !unit.alive;") != std::string::npos);
    CHECK(renderer.find("|| arrivedDead) playBaseAnimation(instanceId);") != std::string::npos);
}
