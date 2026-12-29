// The overview: where the client is, who and where the player is, the camera,
// the clock and what was last refused.

#include <cmath>
#include <cstdio>
#include <map>
#include <string>
#include <utility>

#include "pipeline/chunk_cache.hpp"
#include "pipeline/data_stream.hpp"
#include "pipeline/stream_wait.hpp"
#include "core/application.hpp"
#include "core/coordinates.hpp"
#include "core/logger.hpp"
#include "core/window.hpp"
#include "game/character.hpp"
#include "game/entity.hpp"
#include "game/game_handler.hpp"
#include "game/zone_area.hpp"
#include "mcp/ui_view.hpp"
#include "mcp/game_view.hpp"
#include "mcp/lua_json.hpp"
#include "mcp/object_fields.hpp"
#include "mcp/schema.hpp"
#include "mcp/tool_context.hpp"
#include "rendering/volumetric_light.hpp"
#include "rendering/camera.hpp"
#include "rendering/camera_controller.hpp"
#include "rendering/character_renderer.hpp"
#include "rendering/lighting_manager.hpp"
#include "rendering/m2_renderer.hpp"
#include "rendering/renderer.hpp"
#include "rendering/water_renderer.hpp"
#include "rendering/wmo_renderer.hpp"
#include "ui/ui_manager.hpp"

namespace wowee::mcp {

Tool lookTool(std::string name, std::string description, json schema,
              std::function<json(ToolContext&, const json&)> look, Tool::Where where) {
    Tool tool;
    tool.info = {.name = std::move(name),
                 .description = std::move(description),
                 .inputSchema = std::move(schema),
                 .readOnly = true};
    tool.where = where;
    tool.build = [look = std::move(look)](ToolContext& context, const json& args, Script& script) {
        script.then([&context, args, look](Script& s) {
            try {
                return s.done(look(context, args));
            } catch (const ToolError& e) {
                s.failed = true;
                return s.done(e.value());
            }
        });
    };
    return tool;
}

Tool handsTool(std::string name, std::string description, json schema,
               std::function<void(ToolContext&, const json&, Script&)> build, double patience, Tool::Where where) {
    Tool tool;
    tool.info = {.name = std::move(name),
                 .description = std::move(description),
                 .inputSchema = std::move(schema),
                 .readOnly = false};
    tool.where = where;
    tool.hands = true;
    tool.patience = patience;
    tool.build = std::move(build);
    return tool;
}

namespace {

/// The settings its own doing has changed since the server started.
json settingsChanged(const ToolContext& context) {
    json out = json::array();
    for (const auto& change : context.settings.changes())
        out.push_back({{"cvar", change.name}, {"old", change.before}, {"new", change.after}, {"when", change.when}});
    return out;
}

/// What of the account's copy on the realm is left as it was for it.
json settingsHeld(const ToolContext& context) {
    json out = json::array();
    for (uint32_t type = 0; type < 8; ++type)
        if (context.settings.held(type)) out.push_back(settingsDataName(type));
    return out;
}

json movementFlagNames(uint32_t flags) {
    using F = game::MovementFlags;
    json out = json::array();
    const auto add = [&](F f, const char* name) {
        if (flags & static_cast<uint32_t>(f)) out.push_back(name);
    };
    add(F::FORWARD, "forward");
    add(F::BACKWARD, "backward");
    add(F::STRAFE_LEFT, "strafe_left");
    add(F::STRAFE_RIGHT, "strafe_right");
    add(F::TURN_LEFT, "turn_left");
    add(F::TURN_RIGHT, "turn_right");
    add(F::WALKING, "walking");
    add(F::ONTRANSPORT, "on_transport");
    add(F::LEVITATING, "levitating");
    add(F::ROOT, "rooted");
    add(F::FALLING, "falling");
    add(F::FALLINGFAR, "falling_far");
    add(F::SWIMMING, "swimming");
    add(F::ASCENDING, "ascending");
    add(F::DESCENDING, "descending");
    add(F::CAN_FLY, "can_fly");
    add(F::FLYING, "flying");
    add(F::WATER_WALK, "water_walk");
    add(F::FEATHER_FALL, "feather_fall");
    add(F::HOVER, "hover");
    return out;
}

/// What the interface says of the player, with the calls its unit frames make.
const char* const kPlayerChunk = R"lua(
local out = {}
out.name = UnitName("player")
out.race = UnitRace("player")
out.class = UnitClass("player")
out.level = UnitLevel("player")
out.hp = {UnitHealth("player"), UnitHealthMax("player")}
local _, power = UnitPowerType("player")
out.power = {UnitPower("player"), UnitPowerMax("player")}
out.power_type = power
out.xp = {UnitXP("player"), UnitXPMax("player")}
out.money = GetMoney()
out.combat = UnitAffectingCombat("player") and true or false
out.mounted = IsMounted() and true or false
out.swimming = IsSwimming() and true or false
out.flying = IsFlying() and true or false
out.falling = IsFalling() and true or false
out.stealthed = IsStealthed() and true or false
out.resting = IsResting() and true or false
out.indoors = IsIndoors() and true or false
out.pvp = UnitIsPVP("player") and true or false
out.afk = UnitIsAFK("player") and true or false
local name, _, _, _, _, ends = UnitCastingInfo("player")
if name then out.casting = {spell = name, left = ends / 1000 - GetTime()} end
name, _, _, _, _, ends = UnitChannelInfo("player")
if name then out.channeling = {spell = name, left = ends / 1000 - GetTime()} end
out.auras = {}
for _, kind in ipairs({"HELPFUL", "HARMFUL"}) do
  for i = 1, 40 do
    local aura, _, _, count, _, _, expires, _, _, _, id = UnitAura("player", i, kind)
    if not aura then break end
    out.auras[#out.auras + 1] = {name = aura, id = id, stacks = count > 1 and count or nil,
      harmful = kind == "HARMFUL" or nil, left = expires and expires > 0 and expires - GetTime() or nil}
  end
end
if UnitExists("target") then
  out.target = {name = UnitName("target"), guid = UnitGUID("target"), level = UnitLevel("target"),
    hp = {UnitHealth("target"), UnitHealthMax("target")}, dead = UnitIsDead("target") and true or nil,
    reaction = UnitReaction("target", "player")}
end
local mirror = {}
for i = 1, 3 do
  local timer, value, max, scale, paused, label = GetMirrorTimerInfo(i)
  if timer and timer ~= "UNKNOWN" then
    mirror[#mirror + 1] = {name = timer, left = GetMirrorTimerProgress(timer) / 1000, max = max / 1000}
  end
end
if #mirror > 0 then out.timers = mirror end
return out
)lua";

/// Behind the loading screen, from inside the world's load: what can be
/// read without the world (no renderer, no interface, no Lua).
json stateWhileLoading(ToolContext& context) {
    auto* gh = context.app.getGameHandler();
    json out = {{"client", clientState(context)},
                {"frame", context.frame},
                {"loading", true},
                {"loading_screen", {{"status", context.loadingStatus},
                                    {"progress", rounded(context.loadingProgress, 3)}}}};
    if (gh) out["map"] = gh->getCurrentMapId();
    json errors = json::array();
    for (const auto& e : context.log.after(0, 5, [](const LogLine& l) {
             return l.level >= static_cast<int>(core::kLogLevelError);
         })) {
        errors.push_back({{"seq", e.seq}, {"text", e.value.text.substr(0, 200)}});
    }
    out["recent_errors"] = std::move(errors);
    out["cursors"] = {{"log", context.log.last()},
                      {"events", context.events.last()},
                      {"chat", context.chat.last()},
                      {"combat_log", context.combat.last()},
                      {"refused", context.refusals.last()}};
    return out;
}

json stateOf(ToolContext& context, const json& args) {
    (void)args;
    if (context.loading) return stateWhileLoading(context);
    auto& app = context.app;
    json out = {{"client", clientState(context)},
                {"frame", context.frame},
                {"fps", context.frameSeconds > 0.0 ? rounded(1.0 / context.frameSeconds, 1) : 0.0}};
    if (auto* window = app.getWindow()) {
        out["window"] = json::array({window->getWidth(), window->getHeight()});
    }
    auto* gh = app.getGameHandler();
    if (app.getState() == core::AppState::CHARACTER_SELECTION && gh) {
        json characters = json::array();
        for (const auto& c : gh->getCharacters()) {
            characters.push_back({{"name", c.name},
                                  {"level", c.level},
                                  {"race", game::getRaceName(c.race)},
                                  {"class", game::getClassName(c.characterClass)},
                                  {"map", c.mapId}});
        }
        out["characters"] = std::move(characters);
        out["hint"] = "enter_world presses Enter for the selected character";
        return out;
    }
    if (!inWorld(context)) return out;
    // In the world for the realm, and behind a loading screen for the player:
    // nothing of it can be seen, pointed at or walked on yet.
    out["loading"] = app.loadingScreenUp();
    // Streaming mode: reads the main thread did not wait for (filled in the
    // background), those it did wait for in play (each a frozen frame), and
    // ranges still being fetched.
    if (pipeline::DataStream::instance().active()) {
        namespace sw = pipeline::stream_wait;
        out["stream"] = {{"deferred_reads", sw::deferredReads()},
                         {"main_thread_waits", sw::mainThreadWaits()},
                         {"main_thread_wait_ms", sw::mainThreadWaitMs()},
                         {"background_pending", pipeline::ChunkCache::backgroundPending()}};
    }

    auto* renderer = app.getRenderer();
    const auto& mi = gh->getMovementInfo();
    json place = {{"map", gh->getCurrentMapId()},
                  {"pos", vec3Json(playerAt(context))},
                  {"facing", rounded(playerFacing(context), 4)}};
    if (const auto* texts = renderer ? renderer->getZoneTexts() : nullptr) {
        place["zone"] = texts->zone;
        place["subzone"] = texts->subzone;
        place["minimap"] = texts->minimap;
    }
    const glm::vec3 me = playerAt(context);
    char go[128];
    std::snprintf(go, sizeof(go), ".go xyz %.3f %.3f %.3f %u %.4f", me.x, me.y, me.z, gh->getCurrentMapId(),
                  playerFacing(context));
    place["go"] = go;
    if (mi.transportGuid != 0) {
        // On .gps's axes, as "pos" is: the movement keeps the offset in its
        // canonical order (north, west), the realm prints x and y the other way.
        const glm::vec3 offset =
            core::coords::canonicalToServer(glm::vec3(mi.transportX, mi.transportY, mi.transportZ));
        json aboard = {{"guid", guidText(mi.transportGuid)}, {"offset", vec3Json(offset)}};
        if (const auto e = gh->getEntityManager().getEntity(mi.transportGuid)) {
            aboard["name"] = entityName(context, *e);
            aboard["pos"] = vec3Json(entityAt(context, *e));
        }
        place["transport"] = std::move(aboard);
    }
    // The liquid the character is in, not whatever lies over its room.
    if (renderer) {
        if (const auto h = rendering::liquid_query::surfaceOverUnit(renderer->liquidWorld(), me))
            place["water_over_feet"] = rounded(*h - me.z, 2);
        // The building group IsIndoors reads (the log's 'Player place' line).
        const auto& p = renderer->getPlayerPlace();
        const auto& g = renderer->getPlayerPlaceGroup();
        place["player_place"] = object_fields::placeJson({.known = p.known,
                                                          .indoors = renderer->isPlayerIndoors(),
                                                          .inGroup = p.inGroup,
                                                          .wmoId = g.wmoId,
                                                          .instanceId = g.instanceId,
                                                          .group = g.group,
                                                          .groupFlags = p.groupFlags,
                                                          .hasRow = p.hasRow,
                                                          .rowFlags = p.rowFlags,
                                                          .groundArea = p.groundArea});
    }
    out["place"] = std::move(place);

    json movement = {{"flags", movementFlagNames(mi.flags)}};
    if (auto* cc = renderer ? renderer->getCameraController() : nullptr) {
        movement["speed"] = rounded(cc->getLocomotionSpeed(), 2);
        movement["grounded"] = cc->isGrounded();
        movement["swimming"] = cc->isSwimming();
        movement["airborne_s"] = rounded(cc->airborneSeconds(), 2);
        movement["autorun"] = cc->isAutoRunning();
        movement["sitting"] = cc->isSitting();
        // What holds the keys - none, or each gate by name (T402).
        movement["held_by"] = app.movementHolds();
        const auto pose = cc->currentViewPose();
        out["camera"] = {{"distance", rounded(pose.distance, 2)},
                         {"pitch", rounded(pose.pitch, 1)},
                         {"yaw_from_facing", rounded(pose.yaw, 1)},
                         {"first_person", cc->isFirstPersonView()}};
        if (const auto* camera = renderer->getCamera()) {
            const glm::vec3 eye = camera->getPosition();
            out["camera"]["pos"] = vec3Json(eye);
            // The camera's own building group and whether the eye is in a group
            // of the interior pass (tester's wish, T529): the character's place
            // can differ.
            if (const auto* wmo = renderer->getWMORenderer()) {
                json cameraPlace = {{"in_group", false}, {"indoors", false},
                                    {"interior_pass", wmo->inInteriorPass(eye)}};
                if (const auto ref = wmo->cameraGroupAt(eye, wmo->cameraGround())) {
                    cameraPlace["in_group"] = true;
                    cameraPlace["instance"] = ref->instanceId;
                    cameraPlace["group"] = ref->group;
                    if (const auto area = wmo->groupArea(*ref)) {
                        char flags[16];
                        std::snprintf(flags, sizeof(flags), "0x%x", area->flags);
                        cameraPlace["wmo"] = area->wmoId;
                        cameraPlace["group_flags"] = flags;
                        // 0x2000 interior, as the player's place reads it.
                        cameraPlace["indoors"] = (area->flags & 0x2000u) != 0;
                    }
                }
                out["camera"]["place"] = std::move(cameraPlace);
            }
        }
    }
    out["movement"] = std::move(movement);

    json world = {{"weather", gh->getWeatherType()}, {"weather_intensity", rounded(gh->getWeatherIntensity(), 2)}};
    if (auto* lighting = renderer ? renderer->getLightingManager() : nullptr) {
        world["hour"] = rounded(lighting->getTimeOfDayHours(), 2);
        // The light as it is applied this frame (after the liquid's depth
        // darkening and a spell's tint), in the DBC's 0-255, and where it came
        // from: compared with LightParams by hand, it says whether a dark or
        // wrongly tinted picture is the light's or something drawn after it.
        const auto& lp = lighting->getLightingParams();
        const auto rgb = [](const glm::vec3& c) {
            return json::array({rounded(c.r * 255.0f, 1), rounded(c.g * 255.0f, 1), rounded(c.b * 255.0f, 1)});
        };
        const auto dir = [](const glm::vec3& d) {
            return json::array({rounded(d.x, 3), rounded(d.y, 3), rounded(d.z, 3)});
        };
        const auto& src = lighting->getLightingSource();
        json blended = json::array();
        for (const auto& b : src.blended)
            blended.push_back({{"light", b.lightId}, {"params", b.paramsId}, {"weight", rounded(b.weight, 3)}});
        json from = {{"camera_in_liquid", src.cameraInLiquid},
                     {"default_light", src.defaultLightId},
                     {"default_params", src.defaultParamsId},
                     {"blended", std::move(blended)}};
        if (src.cameraInLiquid) {
            from["liquid_type"] = src.liquidType;
            from["liquid_depth"] = rounded(src.liquidDepth, 2);
            from["liquid_row_known"] = src.liquidRowKnown;
            from["liquid_light_params"] = src.liquidLightParamsId;
        }
        world["light"] = {{"ambient", rgb(lp.ambientColor)},
                          {"direct", rgb(lp.diffuseColor)},
                          {"direction", dir(lp.directionalDir)},
                          {"fog", rgb(lp.fogColor)},
                          {"zone_fog", rgb(lp.zoneFogColor)},
                          {"fog_start", rounded(lp.fogStart, 1)},
                          {"fog_end", rounded(lp.fogEnd, 1)},
                          {"fog_exponent", rounded(lp.fogExponent, 3)},
                          {"from", std::move(from)}};
    }
    if (renderer) world["indoors"] = renderer->isPlayerIndoors();
    out["world"] = std::move(world);

    out["player"] = tryQueryLua(context, kPlayerChunk);
    // Its stand state as the server confirmed it, and what its own model
    // plays by AnimationData.dbc id (tester's wish; entities has it for the
    // others).
    if (out["player"].is_object() && gh) {
        out["player"]["stand"] = standStateName(gh->getStandState());
        if (auto* cr = renderer ? renderer->getCharacterRenderer() : nullptr) {
            if (const uint32_t instance = renderer->getCharacterInstanceId(); instance != 0) {
                if (const int32_t playing = cr->unitPlaying(instance); playing >= 0) {
                    out["player"]["animation"] = playing;
                    out["player"]["animation_ms"] = static_cast<int>(cr->unitPlayingTime(instance));
                }
            }
        }
    }

    json errors = json::array();
    for (const auto& e : context.log.after(0, 5, [](const LogLine& l) {
             return l.level >= static_cast<int>(core::kLogLevelError);
         })) {
        errors.push_back({{"seq", e.seq}, {"text", e.value.text.substr(0, 200)}});
    }
    out["recent_errors"] = std::move(errors);
    // The dialogs up, with their which (docs; `ui` lists them too).
    if (json p = popups(context); !p.empty()) out["popups"] = std::move(p);
    out["settings_changed"] = settingsChanged(context);
    if (json held = settingsHeld(context); !held.empty()) out["settings_not_sent_up"] = std::move(held);
    out["cursors"] = {{"log", context.log.last()},
                      {"events", context.events.last()},
                      {"chat", context.chat.last()},
                      {"combat_log", context.combat.last()},
                      {"refused", context.refusals.last()}};
    return out;
}

json serverInfo(ToolContext& context, const json& args) {
    json refused = json::array();
    const auto since = args.value("refused_since", static_cast<uint64_t>(0));
    for (const auto& e : context.refusals.after(since, 20, [](const RefusedLine&) { return true; })) {
        refused.push_back({{"seq", e.seq}, {"what", e.value.what}, {"why", e.value.why},
                           {"ago_s", rounded(context.now - e.value.at, 1)}});
    }
    return {{"options",
             {{"lua", context.options.lua},
              {"allow", socialList(context.options.allow)},
              {"not_allowed", socialList(kAllowable & ~context.options.allow)}}},
            {"uptime_s", rounded(context.now, 0)},
            {"last_act_was_the_servers", context.origin.isServer()},
            {"refused", std::move(refused)},
            {"refused_last", context.refusals.last()}};
}

/// The traced point lights near the camera as the last frame had them, and
/// the eye's exposure (U24): to tell a fire's light that is weaker from one
/// place than from another by its strength, its flames' visible share, its
/// reach and whether the budget kept it, from the exposure over it all.
json rtLightsOf(ToolContext& context, const json& args) {
    auto* renderer = context.app.getRenderer();
    if (!renderer) throw ToolError("no renderer");
    const auto& diag = renderer->rtLightDiag();
    const double radius = args.value("radius", 30.0);
    static constexpr const char* kKinds[] = {"model", "fire", "lamp", "building", "unit", "emissive", "particle"};
    auto* m2 = renderer->getM2Renderer();
    static constexpr const char* kDrops[] = {"", "too faint", "reach too short", "not finite", "too far",
                                             "out of view"};
    // Per source: its lights listed, kept, merged by the budget, and why
    // others were left out.
    struct SourceCount {
        int lights = 0, kept = 0, merged = 0;
        int drops[6] = {};
    };
    std::map<uint32_t, SourceCount> perSource;
    json lights = json::array();
    for (const auto& e : diag.lights) {
        const float distance = glm::length(e.position - diag.eye);
        if (distance > radius) continue;
        if (e.group != 0) {
            SourceCount& c = perSource[e.group];
            ++c.lights;
            if (e.merged) ++c.merged;
            else if (e.rank >= 0) ++c.kept;
            if (e.drop < 6) ++c.drops[e.drop];
        }
        json l = {{"kind", e.source < 7 ? kKinds[e.source] : "?"},
                  {"pos", vec3Json(e.position)},
                  {"distance", rounded(distance, 2)},
                  {"strength", rounded(std::max(e.color.r, std::max(e.color.g, e.color.b)), 3)},
                  {"color", json::array({rounded(e.color.r, 3), rounded(e.color.g, 3), rounded(e.color.b, 3)})},
                  {"reach", rounded(e.attenuationEnd, 2)},
                  {"full_within", rounded(e.attenuationStart, 2)},
                  {"kept", e.rank >= 0},
                  {"rank", e.rank}};
        if (e.merged) l["merged"] = true;
        if (e.drop != 0 && e.drop < 6 && e.rank < 0) l["dropped"] = kDrops[e.drop];
        if (e.flameShare >= 0.0f) l["flame_share"] = rounded(e.flameShare, 3);
        if (e.cardPulse != 1.0f) l["card_pulse"] = rounded(e.cardPulse, 3);
        if (e.group != 0) {
            char g[16];
            std::snprintf(g, sizeof(g), "0x%08x", e.group);
            l["source"] = g;
            if (m2) {
                if (std::string name = m2->rtSourceModelName(e.group); !name.empty()) l["model"] = std::move(name);
            }
        }
        lights.push_back(std::move(l));
    }
    // Why a source gives fewer lights this frame: the doodads' own notes
    // (M2Renderer::RtSourceNote), what keepOneLightPerPlace folded, what the
    // budget merged and why others were left out. Doodads that give no light
    // now (flames or glow not shown) are listed too.
    const auto groupText = [](uint32_t group) {
        char g[16];
        std::snprintf(g, sizeof(g), "0x%08x", group);
        return std::string(g);
    };
    if (m2) {
        for (const auto& [group, note] : m2->rtSourceNotes()) {
            if (glm::length(note.position - diag.eye) <= radius) perSource.try_emplace(group);
        }
    }
    json sources = json::array();
    for (const auto& [group, c] : perSource) {
        json why = json::array();
        const auto say = [&why](const std::string& s) { why.push_back(s); };
        if (m2) {
            const auto& notes = m2->rtSourceNotes();
            if (const auto it = notes.find(group); it != notes.end()) {
                const auto& n = it->second;
                if (n.notShown) say("no flames or glow shown: no light");
                if (n.lightsOff)
                    say(std::to_string(n.lightsOff) + " of " + std::to_string(n.modelLights) +
                        " model lights off by their tracks");
                if (n.noEmitterOn) say("no emitter on: one light where the model gives it, not along flames");
                if (n.flamePaths) say("split along " + std::to_string(n.flamePaths) + " flame path(s)");
                if (n.partsSummed) say(std::to_string(n.partsSummed) + " part(s) summed with one in the same place");
                if (n.animId >= 0)
                    say("plays animation " + std::to_string(n.animId) + " at " +
                        std::to_string(static_cast<int>(n.animMs)) + " ms");
            }
        }
        if (const auto it = diag.placeJoined.find(group); it != diag.placeJoined.end())
            say(std::to_string(it->second) + " joined with another light in the same place");
        if (c.merged) say(std::to_string(c.merged) + " merged into the source's light by the budget");
        for (int k = 1; k < 6; ++k)
            if (c.drops[k]) say(std::to_string(c.drops[k]) + " " + kDrops[k]);
        json s = {{"source", groupText(group)}, {"lights", c.lights}, {"kept", c.kept}, {"why", std::move(why)}};
        if (m2) {
            if (std::string name = m2->rtSourceModelName(group); !name.empty()) s["model"] = std::move(name);
        }
        sources.push_back(std::move(s));
    }
    // The volumetric light's lamps as its march last had them.
    json vl = json::object();
    {
        const auto vd = renderer->volumetricLampDiag();
        vl["from_trace"] = vd.fromRt;
        vl["offered"] = vd.offered;
        vl["glowing"] = vd.glowing;
        // Of the glowing lamps that reach the view: how many glow how much
        // seen through their middle, unshadowed, and how many of those the
        // march took (whether 256 would be enough).
        if (vd.offers) {
            json bands = json::array();
            for (float at : {0.001f, 0.004f, 0.016f, 0.064f}) {
                size_t n = 0, taken = 0;
                for (const auto& o : *vd.offers) {
                    if (o.peak < at) continue;
                    ++n;
                    taken += o.taken ? 1 : 0;
                }
                bands.push_back({{"peak_at_least", at}, {"lamps", n}, {"taken", taken}});
            }
            vl["reaching_view"] = vd.offers->size();
            vl["by_glow"] = std::move(bands);
            float leftBest = 0.0f, leftScore = 0.0f, takenLeastScore = 1e30f;
            for (const auto& o : *vd.offers) {
                if (o.taken) {
                    takenLeastScore = std::min(takenLeastScore, o.score);
                } else if (o.score > leftScore) {
                    leftScore = o.score;
                    leftBest = o.peak;
                }
            }
            vl["taken_least_score"] = takenLeastScore < 1e30f ? takenLeastScore : 0.0f;
            vl["left_best_score"] = leftScore;
            vl["left_best_peak"] = leftBest;
        }
        if (vd.light) {
            const auto& d = vd.light->lastDiag();
            vl["drawn"] = d.drawn;
            vl["traced"] = d.traced;
            vl["hardware"] = d.hardware;
            vl["body_occlusion"] = d.bodyOcclusion;
            vl["lamp_occlusion"] = d.lampOcclusion;
            vl["body_scatter"] = d.bodyScatter;
            vl["lamp_scatter"] = d.lampScatter;
            vl["lamp_steps"] = d.lampSteps;
            vl["lamp_rays"] = d.lampRays;
            json ls = json::array();
            for (const auto& l : d.lamps) {
                const glm::vec3 p(l.positionEnd);
                if (glm::length(p - diag.eye) > radius) continue;
                ls.push_back({{"pos", vec3Json(p)},
                              {"end", rounded(l.positionEnd.w, 2)},
                              {"color", vec3Json(glm::vec3(l.colorStart))},
                              {"start", rounded(l.colorStart.w, 2)},
                              {"storey", {rounded(l.storey.x, 2), rounded(l.storey.y, 2), rounded(l.storey.z, 2),
                                          rounded(l.storey.w, 2)}}});
            }
            vl["lamps_uploaded"] = d.lamps.size();
            vl["lamps"] = std::move(ls);
        }
    }
    return {{"frame", diag.frame},
            {"vl", std::move(vl)},
            {"camera", vec3Json(diag.eye)},
            {"exposure", rounded(renderer->eyeExposure(), 3)},
            {"adapted_log2", rounded(renderer->eyeAdaptedLog2(), 2)},
            {"self_lit_share", rounded(renderer->eyeSelfLitShare(), 3)},
            {"self_lit_share_eased", rounded(renderer->eyeSelfLitShareEased(), 3)},
            {"light_range", rounded(diag.range, 1)},
            {"gathered", diag.gathered},
            {"kept", diag.kept},
            {"limit", diag.limit},
            {"lights", std::move(lights)},
            {"sources", std::move(sources)}};
}

}  // namespace

/// The player's own character instance as drawn (U26): its model, the
/// geosets it draws, and the layers its body texture was composited from.
json playerLookOf(ToolContext& context, const json&) {
    auto* renderer = context.app.getRenderer();
    if (!renderer) throw ToolError("no renderer");
    auto* chars = renderer->getCharacterRenderer();
    const uint32_t instance = renderer->getCharacterInstanceId();
    if (!chars || instance == 0) throw ToolError("no player character instance");
    json out;
    const auto* model = chars->getInstanceModelData(instance);
    out["model"] = model ? model->name : std::string();
    out["shown_as_display"] = renderer->characterShownAsDisplay();
    out["geosets"] = chars->instanceActiveGeosets(instance);
    out["body_skin"] = context.app.getBodySkinPath();
    out["base_layers"] = context.app.getUnderwearPaths();
    return out;
}

void addStateTools(Toolbox& box) {
    box.push_back(lookTool("player_look",
                           "The player's character model as drawn: the model file, the geosets it draws and the "
                           "layers its body texture is composited from (skin, face, facial hair, scalp, underwear).",
                           schema::object({}), playerLookOf));
    box.push_back(lookTool("rt_lights",
                           "The ray traced point lights near the camera as the last frame had them, nearest first: "
                           "kind, model, place, distance, final strength and colour, reach, a fire's visible flame "
                           "share and glow-card pulse, and whether the light budget kept it (rank) or merged it into its source's one "
                           "light, or why it was dropped; per source (`sources`) why it gives fewer lights this "
                           "frame (flames not shown, model lights off by their tracks, no emitter on, parts summed "
                           "or joined in one place, merged by the budget, too faint / far / out of view); with the "
                           "eye adaptation's exposure. Empty without ray tracing.",
                           schema::object({schema::optional("radius",
                                                            schema::number("yards round the camera, at most 120", 1, 120))}),
                           rtLightsOf));
    box.push_back(lookTool("state",
                           "Overview of the client and the player: login / char select / in world / dead, whether a "
                           "loading screen is up, the transport it is on, position "
                           "(.gps coordinates), facing, zone, speed and movement flags, camera, clock and weather, "
                           "health, power, casting, auras, target, fps, recent errors, the settings this server's doing has "
                           "changed since it started (settings_changed), the building group the player stands in "
                           "(place.player_place: WMO id, instance, group, MOGI flags, WMOAreaTable row flags, "
                           "indoors - or on_ground with the ground's area), and the cursors of the logs. While the "
                           "world loads it answers too, briefly: loading true, the loading screen's status and "
                           "progress, the map, recent errors and the cursors.",
                           schema::object({}), stateOf, Tool::Where::Anywhere));
    box.back().duringLoad = true;
    box.push_back(lookTool("server_info",
                           "What this server was started to allow, and what it has refused (packets and acts towards "
                           "other players).",
                           schema::object({schema::optional("refused_since",
                                                            schema::integer("only refusals after this seq", 0,
                                                                            9007199254740991LL))}),
                           serverInfo, Tool::Where::Anywhere));
}

}  // namespace wowee::mcp
