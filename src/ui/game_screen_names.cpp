// Names over heads and nameplates, drawn apart as the client draws them.
//
// The client has two things here. the client writes a unit's name as
// world-size text over its PlayerName attachment, coloured by how it regards
// the player, for the units the UnitName* cvars ask for. the client is
// an interface frame with a health bar, the name, the level, an elite dragon, a
// raid icon and, for the target, a cast bar - for the units the nameplate*
// cvars ask for. A unit with a plate has no name over its head; the plate
// carries it.

#include "ui/game_screen.hpp"
#include "ui/unit_summon_title.hpp"
#include "core/frame_profiler.hpp"

#include "addons/addon_manager.hpp"
#include "addons/lua_api_registrations.hpp"
#include "addons/lua_engine.hpp"
#include "core/application.hpp"
#include "core/coordinates.hpp"
#include "game/game_handler.hpp"
#include "game/grey_triviality.hpp"
#include "game/movement_handler.hpp"
#include "game/unit_name_rules.hpp"
#include "pipeline/asset_manager.hpp"
#include "rendering/camera.hpp"
#include "rendering/frustum.hpp"
#include "rendering/imgui_blend.hpp"
#include "rendering/renderer.hpp"
#include "rendering/rt_light_kinds.hpp"
#include "rendering/unit_name_anchor.hpp"
#include "rendering/world_text_renderer.hpp"
#include "ui/interface_fonts.hpp"
#include "ui/nameplate_cast_bar.hpp"
#include "ui/nameplate_stacking.hpp"
#include "ui/nameplate_view.hpp"
#include "ui/ui_helpers.hpp"
#include "ui/ui_raid_icons.hpp"
#include "rendering/eye_fixed_colour.hpp"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace wowee { namespace ui {

// game_screen.cpp: who may attack whom between players, and the selection
// colour, which is the name's colour too.
bool playerMayAttackPlayer(game::GameHandler& gameHandler, const game::Unit& other);
glm::vec4 targetCircleColor(game::GameHandler& gameHandler, const game::Unit& unit);

namespace {

namespace un = game::unit_names;
using helpers::classColorU32;
using helpers::entityClassId;

uint64_t guidAt(const game::Entity& e, game::UF low) {
    const uint16_t idx = game::fieldIndex(low);
    if (idx == 0xFFFF) return 0;
    return e.getField(idx) | (static_cast<uint64_t>(e.getField(static_cast<uint16_t>(idx + 1))) << 32);
}

bool isPlayerGuid(uint64_t guid) { return guid != 0 && (guid >> 48) == 0; }

/// The player may attack this unit: for another player the duel and PvP rules,
/// for anything else not flagged out of reach and not regarded by the player as
/// friendly.
bool mayAttack(game::GameHandler& gh, const game::Unit& unit, bool isPlayer) {
    if (isPlayer) return playerMayAttackPlayer(gh, unit);
    return gh.unitMayAttack(gh.getPlayerGuid(), unit.getGuid());
}

/// What the client read off a unit.
un::UnitFacts unitFacts(game::GameHandler& gh, const game::Entity& e, const game::Unit& unit) {
    un::UnitFacts f;
    f.isPlayer = e.getType() == game::ObjectType::PLAYER;
    // The unit the client moves counts as the player (T519). So does one taken
    // over while it charmed another (+0xa30 0x1000).
    f.activeMover = e.getGuid() == gh.activeMover() ||
                    (gh.getMovementHandler() && gh.getMovementHandler()->namedLikePlayer(e.getGuid()));
    f.notSelectable = (unit.getUnitFlags() & game::UNIT_FLAG_NOT_SELECTABLE) != 0;
    f.attackable = mayAttack(gh, unit, f.isPlayer);
    const uint16_t bytes1 = game::fieldIndex(game::UF::UNIT_FIELD_BYTES_1);
    f.creeping = bytes1 != 0xFFFF && ((e.getField(bytes1) >> 16) & 0x2) != 0;
    f.creatureType = f.isPlayer ? 0 : gh.getCreatureType(unit.getEntry());
    const uint64_t charmedBy = guidAt(e, game::UF::UNIT_FIELD_CHARMEDBY);
    const uint64_t summonedBy = game::unitSummonedByGuid(e);
    const uint64_t createdBy = guidAt(e, game::UF::UNIT_FIELD_CREATEDBY);
    f.charmedBy = charmedBy != 0;
    f.summonedBy = summonedBy != 0;
    f.createdBy = createdBy != 0;
    // The charmer, else the maker.
    f.ownerIsPlayer = isPlayerGuid(charmedBy != 0 ? charmedBy : createdBy);
    f.immuneToNpc = (unit.getUnitFlags() & 0x200u) != 0;
    f.alive = unit.getHealth() >= 1 && (unit.getDynamicFlags() & game::UNIT_DYNFLAG_DEAD) == 0;
    // With the player asking.
    const uint64_t me = gh.getPlayerGuid();
    // For a creature, mayAttack was this same question (unitMayAttack, the
    // player asking): asked once, not twice.
    f.friendlyGroup = f.isPlayer ? gh.unitsCooperate(me, e.getGuid())
                                 : gh.unitsCooperate(me, e.getGuid(), f.attackable);
    if (charmedBy != 0) {
        // A charmer that charms it back and is the player or of the player's
        // side.
        if (auto charmer = gh.getEntityManager().getEntity(charmedBy); charmer && charmer->isUnit()) {
            const bool controlsIt = guidAt(*charmer, game::UF::UNIT_FIELD_CHARM) == e.getGuid();
            f.charmerFriendly = controlsIt && (charmedBy == me || gh.unitsCooperate(me, charmedBy));
        }
    }
    return f;
}

/// One of the interface's global strings, empty without
/// an interface or such a string.
///
/// Kept between frames: the names ask for the same few every frame, for
/// every pet and every other server's player. GlobalStrings sets them once,
/// at load; a reload makes a new state and they are asked again. An empty
/// answer is not kept, as the strings may not be loaded yet.
const std::string& interfaceText(const char* name) {
    static const std::string kNone;
    static std::unordered_map<std::string, std::string> kept;
    static uint32_t keptFor = 0;
    auto* addons = core::Application::getInstance().getAddonManager();
    auto* engine = addons ? addons->getLuaEngine() : nullptr;
    if (!engine || !engine->isInitialized()) return kNone;
    if (engine->stateGeneration() != keptFor) {
        kept.clear();
        keptFor = engine->stateGeneration();
    }
    if (auto it = kept.find(name); it != kept.end()) return it->second;
    std::string text = engine->globalText(name);
    if (text.empty()) return kNone;
    return kept.emplace(name, std::move(text)).first->second;
}

}  // namespace

/// Declared in ui/unit_summon_title.hpp.
std::string summonTitleLine(game::GameHandler& gh, const game::Entity& e, const game::Unit& unit) {
    auto ownerOf = [](const game::Entity& x) {
        const uint64_t charmedBy = guidAt(x, game::UF::UNIT_FIELD_CHARMEDBY);
        return charmedBy != 0 ? charmedBy : guidAt(x, game::UF::UNIT_FIELD_CREATEDBY);
    };
    uint64_t owner = ownerOf(e);
    if (owner == 0) return {};
    if (auto o = gh.getEntityManager().getEntity(owner)) {
        if (const uint64_t up = ownerOf(*o)) owner = up;
    }
    // The creating spell's first SUMMON effect's SummonProperties Title.
    // Kept by spell between frames, once the spell is known: neither the
    // spell's effects nor SummonProperties change.
    static std::unordered_map<uint32_t, std::optional<int32_t>> titleBySpell;
    std::optional<int32_t> propertiesTitle;
    const uint16_t bySpell = game::fieldIndex(game::UF::UNIT_CREATED_BY_SPELL);
    if (const uint32_t spellId = bySpell != 0xFFFF ? e.getField(bySpell) : 0) {
        if (auto kept = titleBySpell.find(spellId); kept != titleBySpell.end()) {
            propertiesTitle = kept->second;
        } else {
            gh.getSpellName(spellId);  // fills the cache
            auto it = gh.spellNameCacheRef().find(spellId);
            if (it != gh.spellNameCacheRef().end()) {
                for (int k = 0; k < 3; ++k) {
                    if (it->second.effectIds[k] != un::kEffectSummon) continue;
                    auto* am = core::Application::getInstance().getAssetManager();
                    auto props = am ? am->loadDBCOptional("SummonProperties.dbc") : nullptr;
                    const int32_t row = props && props->getFieldCount() > 3
                                            ? props->findRecordById(it->second.effectMiscValuesB[k])
                                            : -1;
                    if (row >= 0)
                        propertiesTitle = static_cast<int32_t>(props->getUInt32(static_cast<uint32_t>(row), 3));
                    break;
                }
                if (titleBySpell.size() > 4096) titleBySpell.clear();
                titleBySpell.emplace(spellId, propertiesTitle);
            }
        }
    }
    const int title = un::summonTitle(propertiesTitle, gh.getCreatureType(unit.getEntry()));
    if (title == 0) return {};
    const std::string& ownerName = gh.lookupName(owner);
    if (ownerName.empty()) {
        if (isPlayerGuid(owner)) gh.queryPlayerName(owner);
        return {};
    }
    return un::summonTitleText(title, ownerName, interfaceText(un::summonTitleKey(title).c_str()));
}

namespace {

/// The level's colour on a plate, against the player's level - red five or more
/// above, orange three, yellow within two, green, and grey past the grey range.
ImU32 levelColor(uint32_t unitLevel, uint32_t playerLevel, int alpha) {
    const int diff = static_cast<int>(unitLevel) - static_cast<int>(playerLevel);
    if (diff > 4) return IM_COL32(255, 25, 25, alpha);
    if (diff > 2) return IM_COL32(255, 127, 63, alpha);
    if (diff > -3) return IM_COL32(255, 255, 0, alpha);
    if (-diff > game::triviality::greyGap(playerLevel)) return IM_COL32(127, 127, 127, alpha);
    return IM_COL32(63, 178, 63, alpha);
}

ImU32 toU32(const glm::vec4& c, int alpha) {
    return IM_COL32(static_cast<int>(c.r * 255.0f + 0.5f), static_cast<int>(c.g * 255.0f + 0.5f),
                    static_cast<int>(c.b * 255.0f + 0.5f), alpha);
}

/// Where a world point lands on screen, or nothing behind the camera.
std::optional<ImVec2> project(const glm::mat4& viewProj, const glm::vec3& p, float w, float h,
                              float* clipW = nullptr) {
    const glm::vec4 clip = viewProj * glm::vec4(p, 1.0f);
    if (clip.w <= 0.01f) return std::nullopt;
    const glm::vec3 ndc = glm::vec3(clip) / clip.w;
    if (clipW) *clipW = clip.w;
    return ImVec2((ndc.x * 0.5f + 0.5f) * w, (ndc.y * 0.5f + 0.5f) * h);
}

}  // namespace

void GameScreen::renderNameplates(game::GameHandler& gameHandler) {
    WOWEE_PROFILE_SCOPE("interface: names and plates", Cpu);
    plateMouseover_ = 0;
    auto* plateFrames = services_.addonManager ? services_.addonManager->getLuaEngine() : nullptr;
    auto* appRenderer = services_.renderer;
    rendering::Camera* camera = appRenderer ? appRenderer->getCamera() : nullptr;
    auto* window = services_.window;
    if (gameHandler.getState() != game::WorldState::IN_WORLD || !camera || !window) {
        if (plateFrames) plateFrames->showNamePlates(0.0f, {});
        return;
    }
    const float screenW = static_cast<float>(window->getWidth());
    const float screenH = static_cast<float>(window->getHeight());
    const glm::mat4 proj = camera->getProjectionMatrix();
    const glm::mat4 viewProj = proj * camera->getViewMatrix();
    const glm::vec3 camPos = camera->getPosition();
    rendering::Frustum viewFrustum;
    viewFrustum.extractFromMatrix(viewProj);
    const uint64_t playerGuid = gameHandler.getPlayerGuid();
    const uint64_t targetGuid = gameHandler.getTargetGuid();
    auto& app = core::Application::getInstance();
    auto* assets = services_.assetManager;

    // The two cvar masks.
    const uint32_t nameMask = un::nameMask(
        [](const char* name, const char* def) { return addons::storedCVarValue(name, def); });
    auto cvarOn = [](const char* name, const char* def) {
        return addons::storedCVarValue(name, def) != "0";
    };
    un::PlateSwitches plates;
    plates.enemies = settingsPanel_.showEnemyNameplates_;
    plates.friends = settingsPanel_.showFriendlyNameplates_;
    plates.enemyPets = cvarOn("nameplateShowEnemyPets", "1");
    plates.enemyGuardians = cvarOn("nameplateShowEnemyGuardians", "1");
    plates.enemyTotems = cvarOn("nameplateShowEnemyTotems", "1");
    plates.friendlyPets = cvarOn("nameplateShowFriendlyPets", "1");
    plates.friendlyGuardians = cvarOn("nameplateShowFriendlyGuardians", "1");
    plates.friendlyTotems = cvarOn("nameplateShowFriendlyTotems", "1");
    const bool allowPlateOverlap = cvarOn("nameplateAllowOverlap", "1");
    const bool classColours = cvarOn("ShowClassColorInNameplate", "0");
    const bool targetCastBar = cvarOn("showVKeyCastbar", "1");

    // UNIT_NAME_FONT and NAMEPLATE_FONT are both FRIZQT__ (enUS GlobalStrings).
    ImFont* font = interfaceFaceOrDefault("Fonts\\FRIZQT__.TTF");
    // The client's units (DDC): the screen's diagonal is 1, so that a plate of 0.1 is 128 of
    // the 1024 a 4:3 screen is wide, and as large a part of a wider one's.
    const float ddc = std::sqrt(screenW * screenW + screenH * screenH);

    ImDrawList* drawList = ImGui::GetBackgroundDrawList();
    static thread_local std::vector<std::shared_ptr<game::Entity>> nearby;
    glm::vec3 playerCanonical(0.0f);
    if (auto player = gameHandler.getEntityManager().getEntity(playerGuid))
        playerCanonical = glm::vec3(player->getX(), player->getY(), player->getZ());
    {
        WOWEE_PROFILE_SCOPE("names: gather", Cpu);
        gameHandler.getEntityManager().getEntitiesNear(playerCanonical.x, playerCanonical.y, 150.0f, nearby);
    }
    const glm::vec3 playerRenderPos = core::coords::canonicalToRender(playerCanonical);

    // Nearest first, so with overlap off the plate that moves is the farther.
    {
        WOWEE_PROFILE_SCOPE("names: sort", Cpu);
    std::sort(nearby.begin(), nearby.end(), [&](const auto& a, const auto& b) {
        if (!a || !b) return a != nullptr;
        const glm::vec3 da(a->getX() - playerCanonical.x, a->getY() - playerCanonical.y, a->getZ() - playerCanonical.z);
        const glm::vec3 db(b->getX() - playerCanonical.x, b->getY() - playerCanonical.y, b->getZ() - playerCanonical.z);
        return glm::dot(da, da) < glm::dot(db, db);
    });
    }
    static thread_local std::vector<ui::PlateBox> placed;
    placed.clear();

    // The names over heads go into the world, not onto the screen: the client
    // writes them into a world string batch and draws that with the depth test
    // and write on, so a wall in front of a name hides it pixel by pixel. There
    // is no line of sight asked for. Each name is laid out here in pixels by
    // the interface's font, as it was drawn before, and handed to the scene as
    // offsets in the plane facing the camera through its anchor - where the
    // scene's depth decides it, the next time the world is drawn.
    auto* worldText = appRenderer ? appRenderer->getWorldTextRenderer() : nullptr;
    static ImDrawList* nameList = nullptr;
    if (worldText && !nameList) nameList = IM_NEW(ImDrawList)(ImGui::GetDrawListSharedData());
    // Not cleared: written over in place below and cut to its length, so
    // only what a frame adds over the last is made (a resize fills it).
    static thread_local std::vector<rendering::WorldTextRenderer::Vertex> nameTriangles;
    static thread_local std::vector<rendering::WorldTextRenderer::Run> nameRuns;
    nameRuns.clear();
    // Each name's vertices and its distance from the camera: drawn farthest
    // first where nothing between the names decides which is in front
    // (world_text_order.hpp).
    static thread_local std::vector<rendering::world_text_order::Block> nameBlocks;
    nameBlocks.clear();
    // The names of this frame, laid out once all are known: measuring them
    // bakes their glyphs, and a bake can repack the atlas into a new texture,
    // which moves every glyph. Laid out after the last of them was measured,
    // the triangles all hold the packing of the texture handed on with them.
    struct NameJob {
        uint64_t guid = 0;
        glm::vec3 base{0.0f};     // where the unit was drawn, for followUnits
        bool hasBase = false;
        glm::vec3 anchor;
        glm::vec2 anchorPx;
        std::string text;
        float bake = 0.0f;        // the size the glyphs are rasterized at
        float bakePerYard = 0.0f; // laid-out pixels to the yard
        float offsetScale = 1.0f; // the yards scaled where the anchor was moved nearer (nameAnchorSeen)
        float spread = 1.0f;      // laid-out pixels to the screen's
        ImU32 color = 0;
        bool beforeLiquid = false;  // under the liquid's sheet (Renderer::nameBeforeLiquid)
    };
    static thread_local std::vector<NameJob> nameJobs;
    nameJobs.clear();
    // The raid icons over the names, drawn once every unit is through,
    // farthest first (see where they are drawn).
    struct RaidIconJob {
        VkDescriptorSet tex = VK_NULL_HANDLE;
        ImVec2 p0, p1;
        int alpha = 0;
        float distance = 0.0f;
    };
    static thread_local std::vector<RaidIconJob> raidIconJobs;
    raidIconJobs.clear();

    // Where a unit is drawn and where its name stands, each asked of the
    // scene once a frame however many of the plate, the name and its sizing
    // want it.
    struct Placement {
        uint64_t guid = 0;
        const game::Entity* entity = nullptr;
        bool baseAsked = false, baseFound = false;
        glm::vec3 base{0.0f};
        bool anchorAsked = false;
        glm::vec3 anchor{0.0f};
    };
    // The model's render position; null when the scene has none.
    auto modelBase = [&](Placement& pl) -> const glm::vec3* {
        if (!pl.baseAsked) {
            pl.baseAsked = true;
            pl.baseFound = app.getRenderPositionForGuid(pl.guid, pl.base);
        }
        return pl.baseFound ? &pl.base : nullptr;
    };
    // The render position, else the unit's own.
    auto unitPosition = [&](Placement& pl) {
        if (const glm::vec3* b = modelBase(pl)) return *b;
        return core::coords::canonicalToRender(glm::vec3(pl.entity->getX(), pl.entity->getY(), pl.entity->getZ()));
    };
    // The name's anchor: the PlayerName attachment, else over the model.
    auto namePoint = [&](Placement& pl) {
        if (!pl.anchorAsked) {
            pl.anchorAsked = true;
            if (auto p = app.getUnitNamePosition(pl.guid)) pl.anchor = *p;
            else pl.anchor = unitPosition(pl) + glm::vec3(0.0f, 0.0f, 2.3f);
        }
        return pl.anchor;
    };

    // The raid icon over a unit, a yard square, fading in from the camera,
    // standing a line of the name's text over the name's block - on the
    // anchor itself with no name. Shown with the name off too, while the
    // unit has no plate. Not in the world batch: it is drawn with the depth
    // test off, so no wall hides it. The client draws it right after the
    // name, from the name's entry in the model scene's draw list, sorted
    // with the scene's blended things back to front: of two that overlap,
    // the nearer lies on top. The units come here nearest first, so the
    // icons are kept and drawn after the loop, farthest first.
    auto keepRaidIcon = [&](uint64_t guid, const glm::vec3& anchor, const ImVec2& at, float clipW, float bottom) {
        const uint8_t mark = gameHandler.getEntityRaidMark(guid);
        if (mark >= game::GameHandler::kRaidMarkCount || !gameHandler.isUiVisible()) return;
        VkDescriptorSet tex = getRaidTargetIcon(mark, assets);
        if (!tex) return;
        const float iconPx = rendering::unit_name_anchor::pixelsPerYard(proj[1][1], screenH, clipW);
        const float distance = glm::distance(camPos, anchor);
        const float top = bottom - iconPx;
        raidIconJobs.push_back({.tex = tex,
                                .p0 = ImVec2(at.x - iconPx * 0.5f, top),
                                .p1 = ImVec2(at.x + iconPx * 0.5f, top + iconPx),
                                .alpha = un::raidIconAlpha(distance),
                                .distance = distance});
    };
    // The icon of a unit whose name does not show: on its anchor, where the
    // name would stand.
    auto raidIconOnly = [&](Placement& place) {
        if (gameHandler.getEntityRaidMark(place.guid) >= game::GameHandler::kRaidMarkCount) return;
        const glm::vec3 anchor = namePoint(place);
        float clipW = 0.0f;
        if (!project(viewProj, anchor, screenW, screenH, &clipW)) return;
        const glm::vec3 seen = appRenderer ? appRenderer->nameAnchorSeen(anchor) : anchor;
        float seenClipW = clipW;
        const auto at = project(viewProj, seen, screenW, screenH, &seenClipW);
        if (!at) return;
        keepRaidIcon(place.guid, anchor, *at, clipW, at->y);
    };

    // A name over a head: world-size text whose block stands on the anchor,
    // depth tested in the world - a wall in front hides it.
    auto drawOverheadName = [&](Placement& place, const game::Entity& e, const game::Unit& unit, bool isPlayer) {
        const uint64_t guid = place.guid;
        const glm::vec3 anchor = namePoint(place);
        float clipW = 0.0f;
        if (!project(viewProj, anchor, screenW, screenH, &clipW)) return;
        // Under the traced water, over the picture its refraction shows of
        // the head, unbent, and tested against what stands in front of it
        // (Renderer::nameAnchorSeen). Sized as at the head: its yards scaled
        // by how much nearer the moved anchor is. The same anchor whether
        // the names are drawn in the scene or after the upscaler.
        const glm::vec3 seen = appRenderer ? appRenderer->nameAnchorSeen(anchor) : anchor;
        float seenClipW = clipW;
        const auto at = project(viewProj, seen, screenW, screenH, &seenClipW);
        if (!at) return;

        // Tags, the name with its title, then the guild or the creature's title
        // on lines of their own. A Mirror Image (aura 279) whose caster is
        // about is given the caster's whole text - the function calls itself
        // for the caster, with no second look for an image; one whose caster is
        // gone keeps its own, named as the caster.
        uint64_t g = guid;
        const game::Entity* entP = &e;
        const game::Unit* unitP = &unit;
        bool player = isPlayer;
        bool asCaster = false;
        std::shared_ptr<game::Entity> caster;
        if (const uint64_t cloneOf = gameHandler.getCloneCasterGuid(unit)) {
            caster = gameHandler.getEntityManager().getEntity(cloneOf);
            if (un::nameTextOwner(guid, cloneOf, caster && caster->isUnit()) == cloneOf) {
                g = cloneOf;
                entP = caster.get();
                unitP = static_cast<const game::Unit*>(caster.get());
                player = caster->getType() == game::ObjectType::PLAYER;
                asCaster = true;
            }
        }
        const game::Entity& ent = *entP;
        const game::Unit& u = *unitP;
        std::string name = asCaster ? u.getName() : gameHandler.shownUnitName(unit);
        if (name.empty() && asCaster) name = gameHandler.lookupName(g);
        std::string text = [&]() -> std::string {
            std::string out;
            if (player) {
                const uint16_t pf = game::fieldIndex(game::UF::PLAYER_FLAGS);
                uint32_t flags = pf != 0xFFFF ? ent.getField(pf) : 0;
                if (g == playerGuid && gameHandler.isAfk()) flags |= 0x2;
                out = un::playerNamePrefix(flags, "<AFK>", "<DND>", "<GM>");
                std::string titled;
                if ((nameMask & un::kPlayerPvpTitle) && !name.empty()) {
                    const uint16_t t = game::fieldIndex(game::UF::PLAYER_CHOSEN_TITLE);
                    if (t != 0xFFFF && ent.getField(t) != 0) {
                        // Which of the title's two forms to say is decided by
                        // the gender of the unit wearing it, which the client
                        // reads off that unit and not off the one looking.
                        uint8_t race = 0, gender = 0, facial = 0;
                        uint32_t appearanceBytes = 0;
                        if (!gameHandler.getPlayerAppearance(g, race, gender,
                                                             appearanceBytes, facial))
                            gender = 0xFF;
                        titled = gameHandler.getFormattedTitleFor(ent.getField(t), name, gender);
                    }
                }
                if (name.empty()) gameHandler.queryPlayerName(g);
                out += titled.empty() ? name : titled;
                if (nameMask & un::kPlayerGuild) {
                    if (const uint32_t gid = gameHandler.getEntityGuildId(g)) {
                        const std::string& gn = gameHandler.lookupGuildName(gid);
                        if (!gn.empty()) out += "\n<" + gn + ">";
                    }
                }
                // Another server's player, as the name query named a realm.
                if (g != playerGuid && !gameHandler.getCachedPlayerRealm(g).empty()) {
                    const std::string& label = interfaceText("FOREIGN_SERVER_LABEL");
                    out += label.empty() ? un::kForeignServerLabelEnUS : label;
                }
            } else {
                out = name;
                const uint16_t petNumber = game::fieldIndex(game::UF::UNIT_FIELD_PETNUMBER);
                const bool hasPetNumber = petNumber != 0xFFFF && ent.getField(petNumber) != 0;
                if (!hasPetNumber) {
                    const std::string sub = gameHandler.getCachedCreatureSubName(u.getEntry());
                    if (!sub.empty()) out += "\n<" + sub + ">";
                }
                if (const std::string title = summonTitleLine(gameHandler, ent, u); !title.empty())
                    out += "\n<" + title + ">";
            }
            return out;
        }();
        if (text.empty()) {
            keepRaidIcon(guid, anchor, *at, clipW, at->y);
            return;
        }

        // A fifth of a yard tall, more for a big model, measured on screen
        // through the projection at the anchor's depth.
        const float yards = un::textHeight(app.getUnitNameModelHeight(guid).value_or(0.0f));
        // World text: its size on screen is its height at the anchor's depth,
        // however near.
        const float px = yards * rendering::unit_name_anchor::pixelsPerYard(proj[1][1], screenH, clipW);
        if (px < 1.0f) {
            keepRaidIcon(guid, anchor, *at, clipW, at->y);
            return;
        }

        const ImU32 color = toU32(targetCircleColor(gameHandler, unit), 255);
        // Rasterized at a step of the ladder and scaled to px: see nameBakeSize.
        const float bake = rendering::unit_name_anchor::nameBakeSize(px);
        const ImVec2 bakedSize = font->CalcTextSizeA(bake, FLT_MAX, 0.0f, text.c_str());
        const ImVec2 size(bakedSize.x * px / bake, bakedSize.y * px / bake);
        if (worldText && nameList) {
            const float perYard = rendering::unit_name_anchor::pixelsPerYard(proj[1][1], screenH, clipW);
            const glm::vec3* drawnAt = modelBase(place);
            // Drawn with its model's pass: before the liquid while the model's
            // bounding sphere is wholly under it and the camera is out of
            // it, after it otherwise.
            // Under the traced water, which writes its colour whole: after
            // it, with what the untraced sheet would leave of it.
            glm::vec3 centre{0.0f};
            float radius = 0.0f;
            const rendering::NameByLiquid byLiquid = app.getRenderBoundsForGuid(guid, centre, radius)
                                                         ? appRenderer->nameByLiquidAt(centre, radius, anchor)
                                                         : rendering::NameByLiquid{};
            ImU32 shown = color;
            if (byLiquid.opacity < 1.0f) {
                const float a = static_cast<float>((color >> IM_COL32_A_SHIFT) & 0xFF) * byLiquid.opacity;
                shown = (color & ~IM_COL32_A_MASK) |
                        (static_cast<ImU32>(std::clamp(a + 0.5f, 0.0f, 255.0f)) << IM_COL32_A_SHIFT);
            }
            nameJobs.push_back({.guid = guid,
                                .base = drawnAt ? *drawnAt : glm::vec3(0.0f),
                                .hasBase = drawnAt != nullptr,
                                .anchor = seen,
                                .anchorPx = glm::vec2(at->x, at->y),
                                .text = std::move(text),
                                .bake = bake,
                                .bakePerYard = perYard * bake / px,
                                .offsetScale = clipW > 0.0f ? seenClipW / clipW : 1.0f,
                                .spread = bake / px,
                                .color = shown,
                                .beforeLiquid = byLiquid.beforeLiquid});
        }

        keepRaidIcon(guid, anchor, *at, clipW, at->y - size.y - px);
    };

    // The plates this frame, drawn after every name so the glow can go on
    // the nearest under the pointer.
    struct PlateRec {
        const game::Entity* entity = nullptr;
        const game::Unit* unit = nullptr;
        uint64_t guid = 0;
        bool isPlayer = false;
        bool isTarget = false;
        float left = 0.0f, bottom = 0.0f;
        float depth = 0.0f;
    };
    static thread_local std::vector<PlateRec> plateRecs;
    plateRecs.clear();
    struct PlateHealth {
        uint32_t health = 0;
        bool seen = false;
        double hurtUntil = 0.0;
        uint64_t frame = 0;
    };
    static std::unordered_map<uint64_t, PlateHealth> plateHealth;
    static uint64_t frameNo = 0;
    ++frameNo;
    const double now = ImGui::GetTime();
    const float fw = 0.1f * ddc, fh = 0.025f * ddc;

    {
    WOWEE_PROFILE_SCOPE("names: units", Cpu);
    for (const auto& entityPtr : nearby) {
        if (!entityPtr || !entityPtr->isUnit()) continue;
        const uint64_t guid = entityPtr->getGuid();
        auto* unit = static_cast<game::Unit*>(entityPtr.get());
        const bool isPlayer = entityPtr->getType() == game::ObjectType::PLAYER;
        Placement place{.guid = guid, .entity = entityPtr.get()};

        if (guid == playerGuid) {
            if (un::ownNameShown(nameMask)) drawOverheadName(place, *entityPtr, *unit, true);
            else raidIconOnly(place);
            continue;
        }

        // A rider waiting for its mount is not in the world yet: nor its name.
        if (app.isUnitHeldForMount(guid)) continue;

        // Neither its name nor its plate can show for a unit well outside the
        // view: both stand over the model, projected from it. A sphere round
        // where it is drawn, as tall as the model and a name's reach wider,
        // keeps every unit that could show a pixel; the rest - those behind
        // the camera most of all - are not looked at further. The target is
        // always looked at. The least reach any model gives, meeting the
        // view, settles it without asking the model's height: its own is no
        // smaller.
        if (guid != targetGuid) {
            const glm::vec3 drawnAt = unitPosition(place);
            if (!viewFrustum.intersectsSphere(drawnAt, un::nameCullReach(0.0f))) {
                const float tall = app.getUnitNameModelHeight(guid).value_or(un::kUnknownModelHeightForCull);
                if (!viewFrustum.intersectsSphere(drawnAt, un::nameCullReach(tall))) continue;
            }
        }

        const un::UnitFacts facts = unitFacts(gameHandler, *entityPtr, *unit);
        const bool isTarget = guid == targetGuid;

        // The plate, if this unit has one: the cvars, within 41 yards of the
        // player, and on screen two thirds of a yard over the name.
        const glm::vec3 unitPos = unitPosition(place);
        std::optional<ImVec2> plateAt;
        // None with the interface hidden; the name over the head stands in for
        // it then.
        if (gameHandler.isUiVisible() && un::plateShown(facts, plates) &&
            rendering::unit_name_anchor::plateInRange(playerRenderPos, unitPos)) {
            const glm::vec3 p = namePoint(place) +
                                glm::vec3(0.0f, 0.0f, rendering::unit_name_anchor::kPlateLift);
            plateAt = project(viewProj, p, screenW, screenH);
            if (plateAt && (plateAt->x < 0.0f || plateAt->x > screenW || plateAt->y < 0.0f ||
                            plateAt->y > screenH)) {
                plateAt.reset();
            }
        }

        if (!plateAt) {
            if (un::nameShown(facts, nameMask, isTarget, false)) drawOverheadName(place, *entityPtr, *unit, isPlayer);
            else raidIconOnly(place);
            continue;
        }

        // The frame is 0.1 by 0.025; it hangs from the projected point by its top's
        // middle.
        float left = plateAt->x - fw * 0.5f;
        float bottom = plateAt->y + fh;
        if (!allowPlateOverlap) {
            const float top = ui::plateTopClearOf(placed, left, left + fw, plateAt->y, fh, 0.0f);
            bottom = top + fh;
            placed.push_back({.x0 = left, .y0 = bottom - fh, .x1 = left + fw, .y1 = bottom});
        }
        // A unit hurt since the last frame has its plate's name red for five
        // seconds.
        auto& hp = plateHealth[guid];
        if (hp.seen && unit->getHealth() < hp.health) hp.hurtUntil = now + un::kPlateHurtSeconds;
        hp.health = unit->getHealth();
        hp.seen = true;
        hp.frame = frameNo;
        float clipW = 1.0f;
        project(viewProj, unitPos, screenW, screenH, &clipW);
        plateRecs.push_back({.entity = entityPtr.get(), .unit = unit, .guid = guid, .isPlayer = isPlayer,
                             .isTarget = isTarget, .left = left, .bottom = bottom, .depth = clipW});
    }
    }

    // The raid icons, farthest first (where they are kept above).
    std::stable_sort(raidIconJobs.begin(), raidIconJobs.end(),
                     [](const RaidIconJob& a, const RaidIconJob& b) { return a.distance > b.distance; });
    for (const RaidIconJob& icon : raidIconJobs) {
        drawList->AddImage((ImTextureID)(uintptr_t)icon.tex, icon.p0, icon.p1, ImVec2(0, 0), ImVec2(1, 1),
                           IM_COL32(255, 255, 255, icon.alpha));
    }

    // Every name of this frame, laid out and handed to the scene with the
    // texture its glyphs were packed in. All were measured above, so their
    // glyphs are baked and laying them out adds none; should the atlas be
    // repacked all the same, they are laid out again on the new packing.
    if (worldText) {
        WOWEE_PROFILE_SCOPE("names: layout", Cpu);
        const ImFontAtlas* atlas = font->OwnerAtlas;
        const float eyeExposure = appRenderer ? appRenderer->eyeCompositeExposure() : 1.0f;
        // A name's glyphs, laid out once at the size they are baked at: its
        // triangles in pixels from the anchor, and their texture coordinates.
        // A name changes rarely and its baked size in steps (nameBakeSize),
        // and laying every name out again through the interface's text
        // drawing - five times over, for the outline - was a third of a
        // millisecond a frame on a street in Silvermoon. The outline is the
        // same triangles shifted a screen pixel each way, so the shift is
        // applied here rather than kept in the key: it follows the distance.
        // Forgotten whenever the atlas is packed again, which moves glyphs.
        struct NameGlyphs {
            std::vector<glm::vec2> pos;
            std::vector<glm::vec2> uv;
        };
        static std::unordered_map<std::string, NameGlyphs> glyphCache;
        static const ImTextureData* glyphsPackedIn = nullptr;
        constexpr size_t kMaxCachedNames = 1024;
        // The names under the liquid's sheet first, then the rest: the scene
        // draws the two halves on either side of the liquid
        // (WorldTextRenderer::swapText's beforeLiquid).
        std::stable_partition(nameJobs.begin(), nameJobs.end(),
                              [](const NameJob& job) { return job.beforeLiquid; });
        size_t beforeLiquidVertices = 0;
        for (int attempt = 0; attempt < 3; ++attempt) {
            const ImTextureData* packedIn = atlas->TexData;
            if (glyphsPackedIn != packedIn || glyphCache.size() > kMaxCachedNames) {
                glyphCache.clear();
                glyphsPackedIn = packedIn;
            }
            // Written from the front over what the swap handed back (the
            // frame before last's), cut to `used` at the end: a resize fills
            // every slot it makes, and over Dalaran's names that was a
            // megabyte and more a frame.
            size_t used = 0;
            nameRuns.clear();
            nameBlocks.clear();
            static thread_local std::string key;
            beforeLiquidVertices = 0;
            for (const NameJob& job : nameJobs) {
                const size_t runFirst = used;
                // The digits std::to_string gave, without a string of their own.
                char bakeDigits[16];
                const int bakeLen = std::snprintf(bakeDigits, sizeof(bakeDigits), "%d", static_cast<int>(job.bake));
                key.assign(bakeDigits, static_cast<size_t>(std::max(bakeLen, 0)));
                key.push_back('\x1f');
                key.append(job.text);
                auto it = glyphCache.find(key);
                if (it == glyphCache.end()) {
                    // One name at a time, so its indices are its own. Lines
                    // centred, the block's bottom on the anchor.
                    // Laid out about the origin, half of it at negative x: the
                    // clip rectangle has to take it all in, or the interface
                    // drops the glyphs left of the screen's edge.
                    nameList->_ResetForNewFrame();
                    nameList->PushTexture(atlas->TexRef);
                    nameList->PushClipRect(ImVec2(-65536.0f, -65536.0f), ImVec2(65536.0f, 65536.0f), false);
                    const ImVec2 size = font->CalcTextSizeA(job.bake, FLT_MAX, 0.0f, job.text.c_str());
                    float y = -size.y;
                    size_t start = 0;
                    while (start <= job.text.size()) {
                        const size_t end = job.text.find('\n', start);
                        const std::string line =
                            job.text.substr(start, end == std::string::npos ? std::string::npos : end - start);
                        const ImVec2 ls = font->CalcTextSizeA(job.bake, FLT_MAX, 0.0f, line.c_str());
                        nameList->AddText(font, job.bake, ImVec2(-ls.x * 0.5f, y), IM_COL32_WHITE, line.c_str());
                        y += ls.y;
                        if (end == std::string::npos) break;
                        start = end + 1;
                    }
                    NameGlyphs glyphs;
                    glyphs.pos.reserve(nameList->IdxBuffer.Size);
                    glyphs.uv.reserve(nameList->IdxBuffer.Size);
                    for (const ImDrawIdx i : nameList->IdxBuffer) {
                        const ImDrawVert& v = nameList->VtxBuffer[i];
                        glyphs.pos.emplace_back(v.pos.x, v.pos.y);
                        glyphs.uv.emplace_back(v.uv.x, v.uv.y);
                    }
                    it = glyphCache.emplace(key, std::move(glyphs)).first;
                }
                // The outline UNIT_NAME_FONT is made with (flags 4): a screen
                // pixel each way under the name, then the name.
                const NameGlyphs& glyphs = it->second;
                const ImU32 shadow = IM_COL32(0, 0, 0, (job.color >> IM_COL32_A_SHIFT) & 0xFF);
                // A name after the liquid is given back over the eye's
                // exposure from the frame before it, as it is
                // (WorldTextRenderer::renderOverExposure).
                // One under the liquid's sheet is not - the sheet would be
                // lost over it - so its fixed colour is put in as it is to
                // come out of the exposure (eye_fixed_colour.hpp); the black
                // outline needs nothing.
                const auto drawn = rendering::eye_fixed_colour::underExposure(
                    {static_cast<uint8_t>((job.color >> IM_COL32_R_SHIFT) & 0xFF),
                     static_cast<uint8_t>((job.color >> IM_COL32_G_SHIFT) & 0xFF),
                     static_cast<uint8_t>((job.color >> IM_COL32_B_SHIFT) & 0xFF)},
                    job.beforeLiquid ? eyeExposure : 1.0f);
                const ImU32 nameColour = IM_COL32(drawn[0], drawn[1], drawn[2], (job.color >> IM_COL32_A_SHIFT) & 0xFF);
                const float s = job.spread;
                const glm::vec2 shifts[5] = {{-s, 0.0f}, {s, 0.0f}, {0.0f, -s}, {0.0f, s}, {0.0f, 0.0f}};
                // The five passes written in place, their slots made at once:
                // a push per vertex was most of this stage. A glyph's offset
                // is billboardOffset's, (glyph + shift) in yards with y turned
                // over and scaled (offsetScale), here as one product per
                // vertex rather than two divisions: the loop no longer waits
                // on them, and took twice as long in one build as in another
                // with the same object file.
                const glm::vec2 perPx = glm::vec2(1.0f, -1.0f) * (job.offsetScale / job.bakePerYard);
                const size_t glyphCount = glyphs.pos.size();
                if (nameTriangles.size() < runFirst + glyphCount * 5) nameTriangles.resize(runFirst + glyphCount * 5);
                rendering::WorldTextRenderer::Vertex* out = nameTriangles.data() + runFirst;
                const glm::vec2* pos = glyphs.pos.data();
                const glm::vec2* uv = glyphs.uv.data();
                for (int pass = 0; pass < 5; ++pass) {
                    const ImU32 colour = pass < 4 ? shadow : nameColour;
                    const glm::vec2 shift = shifts[pass];
                    for (size_t k = 0; k < glyphCount; ++k, ++out) {
                        out->anchor = job.anchor;
                        out->offset = (pos[k] + shift) * perPx;
                        out->uv = uv[k];
                        out->colour = colour;
                    }
                }
                used = runFirst + glyphCount * 5;
                if (job.beforeLiquid) beforeLiquidVertices = used;
                if (job.hasBase) {
                    nameRuns.push_back({.guid = job.guid, .base = job.base, .first = runFirst, .count = used - runFirst});
                }
                nameBlocks.push_back(
                    {.first = runFirst, .count = used - runFirst, .distance = glm::distance(camPos, job.anchor)});
            }
            nameTriangles.resize(used);
            if (atlas->TexData == packedIn) break;
        }
        worldText->swapText(nameTriangles, atlas->TexData, nameRuns, beforeLiquidVertices, &nameBlocks);
    }

    // Forget the units whose plates are gone.
    for (auto it = plateHealth.begin(); it != plateHealth.end();) {
        it = it->second.frame != frameNo ? plateHealth.erase(it) : std::next(it);
    }

    // The glow goes on the nearest plate under the pointer that is not the
    // target's, while no button is held.
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const bool pointerFree = !ImGui::GetIO().WantCaptureMouse && !ImGui::IsAnyMouseDown();
    const PlateRec* glowing = nullptr;
    for (const PlateRec& r : plateRecs) {
        if (r.isTarget || !pointerFree) continue;
        if (mouse.x < r.left || mouse.x > r.left + fw || mouse.y < r.bottom - fh || mouse.y > r.bottom) continue;
        if (!glowing || r.depth < glowing->depth) glowing = &r;
    }

    // The threat flash, by threatWarning.
    bool inDungeon = false;
    {
        static uint32_t mapSeen = 0xFFFFFFFFu;
        static bool mapDungeon = false;
        const uint32_t mapId = gameHandler.getCurrentMapId();
        if (mapId != mapSeen) {
            mapSeen = mapId;
            mapDungeon = false;
            auto map = assets ? assets->loadDBCOptional("Map.dbc") : nullptr;
            const int32_t row = map && map->getFieldCount() > 2 ? map->findRecordById(mapId) : -1;
            if (row >= 0) {
                const uint32_t type = map->getUInt32(static_cast<uint32_t>(row), 2);
                mapDungeon = type == 1 || type == 2;
            }
        }
        inDungeon = mapDungeon;
    }
    int threatMode = 3;
    try {
        threatMode = std::stoi(addons::storedCVarValue("threatWarning", "3"));
    } catch (...) {
    }
    const bool threatFlash = un::threatWarningOn(threatMode, inDungeon, gameHandler.isInGroup());

    // The target's cast bar. While the unit casts, the bar is handed the cast;
    // once the cast is gone it runs to its end by itself and fades out green. A
    // failure or interrupt hides it, a channel stopped by an update of 0 is
    // handed over at its end and fades out red.
    static ui::PlateCastBar castBar;
    static uint64_t castBarGuid = 0;
    static uint32_t castBarEndSerial = 0;
    {
        const game::UnitCastEnd* end = targetGuid ? gameHandler.getUnitCastEnd(targetGuid) : nullptr;
        if (targetGuid != castBarGuid) {
            castBar.hide();
            castBarGuid = targetGuid;
            castBarEndSerial = end ? end->serial : 0;
        }
        const auto* cs = targetGuid ? gameHandler.getUnitCastState(targetGuid) : nullptr;
        if (!targetCastBar || !targetGuid) {
            castBar.hide();
        } else if (cs && cs->casting && cs->timeTotal > 0.0f) {
            // Attributes 0x20, a trade skill, has no bar.
            const auto attrs = cs->spellId ? gameHandler.getSpellAttributes(cs->spellId) : std::nullopt;
            const bool spellShown = attrs && (*attrs & 0x20u) == 0;
            const float v = cs->isChannel ? cs->timeRemaining : cs->timeTotal - cs->timeRemaining;
            // The shield: the target's own answer.
            castBar.set(0.0f, cs->timeTotal, v, cs->spellId, spellShown, cs->isChannel,
                        gameHandler.isCastNotInterruptible(targetGuid));
        } else if (end && end->serial != castBarEndSerial) {
            if (end->channelZeroed && castBar.shown && castBar.channel)
                castBar.set(castBar.min, castBar.max, castBar.min, castBar.spellId, true, true,
                            castBar.notInterruptible);
            else
                castBar.hide();
        } else {
            castBar.update(ImGui::GetIO().DeltaTime);
        }
        if (end) castBarEndSerial = end->serial;
    }

    // To the end of the function: the plates, which are the interface's frames (nameplate_lua.hpp).
    WOWEE_PROFILE_SCOPE("names: plates", Cpu);
    const auto rgb = [](ImU32 color) {
        return glm::vec3(static_cast<float>((color >> IM_COL32_R_SHIFT) & 0xFF),
                         static_cast<float>((color >> IM_COL32_G_SHIFT) & 0xFF),
                         static_cast<float>((color >> IM_COL32_B_SHIFT) & 0xFF)) / 255.0f;
    };
    const auto rgbOf = [](uint32_t argb) {
        return glm::vec3(static_cast<float>((argb >> 16) & 0xFF), static_cast<float>((argb >> 8) & 0xFF),
                         static_cast<float>(argb & 0xFF)) / 255.0f;
    };
    const float unit = screenH / 768.0f;
    static thread_local std::vector<NamePlateView> views;
    views.clear();
    for (const PlateRec& r : plateRecs) {
        const game::Unit* unitOf = r.unit;
        NamePlateView v;
        v.guid = r.guid;
        v.x = (r.left + fw * 0.5f) / unit;
        v.y = (screenH - (r.bottom - fh)) / unit;
        v.target = r.isTarget;
        // With a target, every other plate at alpha 0x7f.
        v.alpha = rendering::unit_name_anchor::plateAlpha(targetGuid != 0, r.isTarget);
        // The threat flash, tinted by the player's threat status on the unit.
        if (threatFlash) {
            const int status = gameHandler.threatSituation(playerGuid, r.guid).standing.status - 1;
            if (const uint32_t color = un::plateThreatColor(status)) {
                v.threat = true;
                v.threatColor = rgbOf(color);
            }
        }
        // The health's colour is the one the client gives: a hostile player's class with
        // ShowClassColorInNameplate, else red for hostile, blue for a friendly player, green for
        // a friendly creature, yellow neutral.
        const int reaction = gameHandler.unitReactionToPlayer(*unitOf);
        if (classColours && r.isPlayer && reaction <= 2 && entityClassId(r.entity) != 0)
            v.healthColor = rgb(classColorU32(entityClassId(r.entity), 255));
        else if (reaction <= 2) v.healthColor = {1.0f, 0.0f, 0.0f};
        else if (r.isPlayer) v.healthColor = {0.0f, 0.0f, 1.0f};
        else if (reaction >= 5) v.healthColor = {0.0f, 1.0f, 0.0f};
        else v.healthColor = {1.0f, 1.0f, 0.0f};
        v.health = unitOf->getHealth();
        v.maxHealth = unitOf->getMaxHealth();
        // The name is red while hurt, yellow under the glow, else white.
        v.name = gameHandler.shownUnitName(*unitOf);
        if (v.name.empty() && r.isPlayer) gameHandler.queryPlayerName(r.guid);
        const auto hp = plateHealth.find(r.guid);
        const bool hurt = hp != plateHealth.end() && now < hp->second.hurtUntil;
        v.glowing = &r == glowing;
        v.nameColor = rgbOf(un::plateNameColor(hurt, v.glowing));
        // The level in its difficulty colour - or the skull for a hostile unit ten levels over
        // the player, or a boss.
        uint32_t typeFlags = 0, rank = 0;
        if (!r.isPlayer) {
            const auto& cache = gameHandler.getCreatureInfoCache();
            if (auto it = cache.find(unitOf->getEntry()); it != cache.end()) {
                typeFlags = it->second.typeFlags;
                rank = it->second.rank;
            }
        }
        const bool boss = (typeFlags & 0x4) != 0;
        const uint32_t playerLevel = gameHandler.getPlayerLevel();
        if (!boss && (reaction > 2 || static_cast<int>(unitOf->getLevel()) - 10 < static_cast<int>(playerLevel))) {
            v.level = static_cast<int>(unitOf->getLevel());
            v.levelColor = rgb(levelColor(unitOf->getLevel(), playerLevel, 255));
        }
        // The elite dragon for an elite, a rare elite or a boss.
        v.elite = boss || rank == 1 || rank == 2;
        if (const uint8_t mark = gameHandler.getEntityRaidMark(r.guid); mark < game::GameHandler::kRaidMarkCount)
            v.raidIcon = mark;
        // The cast bar, for the target only and with showVKeyCastbar: orange while it runs,
        // green at its end, red when handed over already there.
        if (r.isTarget && castBar.shown) {
            v.castSpell = castBar.spellId;
            v.castMin = castBar.min;
            v.castMax = castBar.max;
            v.castValue = castBar.value;
            v.castColor = castBar.colour == ui::PlateCastBar::Colour::Green ? glm::vec3(0.0f, 1.0f, 0.0f)
                          : castBar.colour == ui::PlateCastBar::Colour::Red ? glm::vec3(1.0f, 0.0f, 0.0f)
                                                                            : glm::vec3(1.0f, 178.0f / 255.0f, 0.0f);
            v.castAlpha = static_cast<float>(castBar.alpha) / 255.0f;
            v.castShield = castBar.notInterruptible;
        }
        views.push_back(std::move(v));
        // The pointer over it makes the unit the mouseover, and a click targets it.
        if (!ImGui::GetIO().WantCaptureMouse && mouse.x >= r.left && mouse.x <= r.left + fw &&
            mouse.y >= r.bottom - fh && mouse.y <= r.bottom) {
            plateMouseover_ = r.guid;
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) gameHandler.targetUnit(r.guid);
        }
    }
    if (plateFrames) plateFrames->showNamePlates(ddc / unit, views);
}

}  // namespace ui
}  // namespace wowee

namespace wowee::ui {

// The Debug Graphics view "Kind of each light" (rt_light_kinds.hpp): the
// trace draws each light's light in its kind's colour; this puts a dot of
// that colour at each traced light and a legend at the left edge, clear of
// the middle of the view, naming the colours with how many of each the
// frame traces. Every kind is listed, the ones the view has none of dimmed,
// so the legend holds still as the camera turns.
void GameScreen::renderLightKindOverlay() {
    namespace kinds = rendering::rt_light_kinds;
    auto* appRenderer = services_.renderer;
    if (!appRenderer || !appRenderer->rtLightKindViewShown()) return;
    rendering::Camera* camera = appRenderer->getCamera();
    auto* window = services_.window;
    if (!camera || !window) return;
    const float screenW = static_cast<float>(window->getWidth());
    const float screenH = static_cast<float>(window->getHeight());
    const glm::mat4 viewProj = camera->getProjectionMatrix() * camera->getViewMatrix();
    auto toU32 = [](const glm::vec3& c, int alpha) {
        return IM_COL32(static_cast<int>(c.r * 255.0f + 0.5f), static_cast<int>(c.g * 255.0f + 0.5f),
                        static_cast<int>(c.b * 255.0f + 0.5f), alpha);
    };

    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    const float scale = std::max(screenH / 1080.0f, 0.5f);
    std::array<int, rendering::rt_lights::kSourceCount> counts{};
    for (const auto& m : appRenderer->rtLightMarkers()) {
        const auto source = static_cast<rendering::rt_lights::Source>(m.source);
        const auto& kind = kinds::kindOf(source);
        ++counts[std::min<size_t>(m.source, counts.size() - 1)];
        const auto at = project(viewProj, m.position, screenW, screenH);
        if (!at || at->x < 0.0f || at->y < 0.0f || at->x > screenW || at->y > screenH) continue;
        const float r = 5.0f * scale;
        dl->AddCircleFilled(*at, r + 1.5f * scale, IM_COL32(0, 0, 0, 220));
        dl->AddCircleFilled(*at, r, toU32(kind.colour, 255));
    }

    ImFont* font = ImGui::GetFont();
    const float px = 17.0f * scale;
    const float line = px * 1.35f;
    const float swatch = px * 0.9f;
    float width = 0.0f;
    for (const auto& k : kinds::kKinds) {
        const ImVec2 sz = font->CalcTextSizeA(px, FLT_MAX, 0.0f, k.name);
        width = std::max(width, sz.x);
    }
    const float pad = 8.0f * scale;
    const float countW = font->CalcTextSizeA(px, FLT_MAX, 0.0f, "000").x;
    const float boxW = pad * 3.0f + swatch + width + countW + pad;
    const float boxH = pad * 2.0f + line * static_cast<float>(kinds::kKinds.size() + 1);
    const ImVec2 corner(12.0f * scale, screenH * 0.28f);
    dl->AddRectFilled(corner, ImVec2(corner.x + boxW, corner.y + boxH), IM_COL32(0, 0, 0, 185), 4.0f * scale);
    float y = corner.y + pad;
    dl->AddText(font, px, ImVec2(corner.x + pad, y), IM_COL32(255, 255, 255, 255), "Light kinds (traced this frame)");
    y += line;
    for (size_t i = 0; i < kinds::kKinds.size(); ++i) {
        const auto& k = kinds::kKinds[i];
        const bool present = counts[i] > 0;
        const int alpha = present ? 255 : 110;
        const float sy = y + (line - swatch) * 0.5f - px * 0.1f;
        dl->AddRectFilled(ImVec2(corner.x + pad, sy), ImVec2(corner.x + pad + swatch, sy + swatch),
                          toU32(k.colour, alpha));
        dl->AddText(font, px, ImVec2(corner.x + pad * 2.0f + swatch, y), IM_COL32(255, 255, 255, alpha), k.name);
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%d", counts[i]);
        const float cw = font->CalcTextSizeA(px, FLT_MAX, 0.0f, buf).x;
        dl->AddText(font, px, ImVec2(corner.x + boxW - pad - cw, y), IM_COL32(255, 255, 255, alpha), buf);
        y += line;
    }
}

}  // namespace wowee::ui
