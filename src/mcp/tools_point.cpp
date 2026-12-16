// The mouse: on the interface's frames, and on what stands in the world.

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "core/application.hpp"
#include "core/coordinates.hpp"
#include "core/window.hpp"
#include "game/entity.hpp"
#include "game/game_handler.hpp"
#include "mcp/game_view.hpp"
#include "mcp/hands.hpp"
#include "mcp/lua_json.hpp"
#include "mcp/schema.hpp"
#include "mcp/send_guard.hpp"
#include "mcp/tool_context.hpp"
#include "mcp/ui_view.hpp"
#include "rendering/camera_controller.hpp"
#include "rendering/renderer.hpp"
#include "ui/touch_controls.hpp"
#include "ui/widget_tree.hpp"

namespace wowee::mcp {

namespace {

int buttonNamed(const std::string& name) {
    if (name == "right") return SDL_BUTTON_RIGHT;
    if (name == "middle") return SDL_BUTTON_MIDDLE;
    return SDL_BUTTON_LEFT;
}

SDL_Keymod modsOf(const json& args) {
    SDL_Keymod mods = SDL_KMOD_NONE;
    if (!args.contains("modifiers")) return mods;
    for (const auto& m : args["modifiers"]) {
        if (m == "shift") mods = static_cast<SDL_Keymod>(mods | SDL_KMOD_LSHIFT);
        if (m == "ctrl") mods = static_cast<SDL_Keymod>(mods | SDL_KMOD_LCTRL);
        if (m == "alt") mods = static_cast<SDL_Keymod>(mods | SDL_KMOD_LALT);
    }
    return mods;
}

glm::vec2 pointOf(const json& args, const char* x, const char* y) {
    return {args[x].get<float>(), args[y].get<float>()};
}

/// Where on a frame to click now, or why not.
std::optional<glm::vec2> clickPointNow(ToolContext& context, const std::string& name, Script& s) {
    const auto* w = widgetNamed(context, name);
    if (!w) {
        s.failed = true;
        s.result = "no frame named " + name;
        return std::nullopt;
    }
    if (!w->visible) {
        s.failed = true;
        s.result = name + " is not shown";
        return std::nullopt;
    }
    std::string covering;
    const auto at = clickPointOf(context, *w, &covering);
    if (!at) {
        s.failed = true;
        s.result = name + " cannot be clicked: " + (covering.empty() ? "off the screen" : covering + " is over it");
    }
    return at;
}

/// The dialog (StaticPopup1-4) a frame is part of, or "" when none.
std::string popupOf(ToolContext& context, const ui::Widget* w) {
    auto* tree = widgetTree(context);
    for (int depth = 0; w && tree && depth < 16; ++depth) {
        if (w->name.size() == 12 && w->name.rfind("StaticPopup", 0) == 0 && w->name[11] >= '1' &&
            w->name[11] <= '4')
            return w->name;
        w = w->parent != 0 ? tree->get(w->parent) : nullptr;
    }
    return {};
}

/// Which dialog a StaticPopup frame shows now (StaticPopup_Show's `which`), "" for none.
std::string popupWhich(ToolContext& context, const std::string& popup) {
    const json which = tryQueryLua(context, "local f = _G[" + luaQuote(popup) +
                                                "] return f and f:IsShown() and f.which or nil");
    return which.is_string() ? which.get<std::string>() : std::string();
}

void clickUi(ToolContext& context, const json& args, Script& script) {
    const Aftermath after(context);
    const std::string name = args["name"].get<std::string>();
    const int button = buttonNamed(args.value("button", std::string("left")));
    const int clicks = args.value("clicks", 1);
    auto landed = std::make_shared<std::string>();
    Script* self = &script;
    // A dialog's button only for the dialog meant (tester's wish: the RT
    // memory dialog's first button turns ray tracing off, and a click meant
    // for another dialog that it took the place of pressed it): `popup` names
    // its which, and the click is refused when another is shown - looked at
    // again where the pointer has arrived, just before the press.
    const std::string expected = args.value("popup", std::string());
    const auto popupCheck = [&context, name, expected](Script& s) {
        const std::string popup = popupOf(context, widgetNamed(context, name));
        if (popup.empty()) return Script::Step::Next;
        const std::string why = popupPressRefusal(name, popup, popupWhich(context, popup), expected);
        return why.empty() ? Script::Step::Next : s.fail(why);
    };
    script.then(popupCheck);
    for (auto& fn : movePointer(context, [&context, name, self] { return clickPointNow(context, name, *self); })) {
        script.then(std::move(fn));
    }
    // What has the pointer now is what will be clicked.
    script.then([&context, landed](Script&) {
        if (const auto* w = widgetAt(context, context.input.pointer())) *landed = widgetLabel(*w);
        return Script::Step::Next;
    });
    script.then(popupCheck);
    // And what is under the pointer is no other dialog's button.
    script.then([&context, name](Script& s) {
        const std::string popup = popupOf(context, widgetAt(context, context.input.pointer()));
        if (popup.empty() || popupOf(context, widgetNamed(context, name)) == popup) return Script::Step::Next;
        return s.fail("the pointer is on a button of the dialog " + popup + " (" + popupWhich(context, popup) +
                      "), not on " + name + ": not pressed");
    });
    for (auto& fn : pressButton(context, button, modsOf(args), clicks)) script.then(std::move(fn));
    script.then(Script::seconds(args.value("settle", 0.25)));
    script.then(finishWith(context, after, [&context, name, landed] {
        json out = {{"clicked", name}, {"landed_on", *landed}};
        const auto* w = widgetNamed(context, name);
        out["still_shown"] = w && w->visible;
        if (w && w->objectType == "CheckButton") out["checked"] = w->checked;
        json windows = json::array();
        for (const auto* open : openWindows(context)) windows.push_back(widgetLabel(*open));
        out["windows"] = std::move(windows);
        return out;
    }));
}

void hover(ToolContext& context, const json& args, Script& script) {
    const Aftermath after(context);
    Script* self = &script;
    std::function<std::optional<glm::vec2>()> where;
    if (args.contains("name")) {
        const std::string name = args["name"].get<std::string>();
        where = [&context, name, self] { return clickPointNow(context, name, *self); };
        // A frame the pointer is on already: off it first, so it is left and
        // entered again (OnLeave, then OnEnter) as a hand moving away and back
        // does - moved onto the same spot, nothing would run.
        script.then([&context, name](Script&) {
            const auto* w = widgetNamed(context, name);
            if (!w || !w->visible || !context.input.pointerHeld()) return Script::Step::Next;
            const glm::vec4 r = widgetRect(context, *w);
            const glm::vec2 p = context.input.pointer();
            if (p.x < r.x || p.y < r.y || p.x > r.x + r.z || p.y > r.y + r.w) return Script::Step::Next;
            glm::vec2 off(r.x - 4.0f, r.y - 4.0f);
            if (off.x < 0.0f || off.y < 0.0f) off = glm::vec2(r.x + r.z + 4.0f, r.y + r.w + 4.0f);
            context.input.moveTo(off);
            return Script::Step::Next;
        });
        script.then(Script::frames(3));
    } else if (args.contains("guid")) {
        const uint64_t guid = guidFromText(args["guid"].get<std::string>());
        where = [&context, guid] { return clickPointOf(context, guid); };
    } else if (args.contains("x") && args.contains("y")) {
        const glm::vec2 p = pointOf(args, "x", "y");
        where = [p] { return std::optional<glm::vec2>(p); };
    } else {
        script.then([](Script& s) { return s.fail("name, guid, or x and y"); });
        return;
    }
    for (auto& fn : movePointer(context, where)) script.then(std::move(fn));
    script.then(Script::seconds(args.value("seconds", 0.3)));
    script.then(finishWith(context, after, [&context] {
        json out;
        const glm::vec2 p = context.input.pointer();
        out["pointer"] = json::array({rounded(p.x, 0), rounded(p.y, 0)});
        if (const auto* w = widgetAt(context, p)) out["under"] = widgetLabel(*w);
        else if (const uint64_t picked = pickedAt(context, p)) out["under"] = guidText(picked);
        if (json lines = tooltipLines(context, "GameTooltip"); !lines.is_null()) out["tooltip"] = std::move(lines);
        const json mouseover = tryQueryLua(context, "return UnitExists('mouseover') and UnitName('mouseover') or nil");
        if (!mouseover.is_null()) out["mouseover"] = mouseover;
        return out;
    }));
}

void mouse(ToolContext& context, const json& args, Script& script) {
    const Aftermath after(context);
    if (screenIsTheUsers(context)) {
        const std::string where = clientState(context);
        script.then([where](Script& s) { return s.fail("no clicks on the screen " + where); });
        return;
    }
    const std::string action = args["action"].get<std::string>();
    const int button = buttonNamed(args.value("button", std::string("left")));
    const bool hasPoint = args.contains("x") && args.contains("y");
    if (action != "wheel" && action != "up" && !hasPoint) {
        script.then([](Script& s) { return s.fail("x and y are wanted"); });
        return;
    }
    if (hasPoint && action != "drag") {
        const glm::vec2 p = pointOf(args, "x", "y");
        for (auto& fn : movePointer(context, [p] { return std::optional<glm::vec2>(p); })) script.then(std::move(fn));
    }
    if (action == "click") {
        for (auto& fn : pressButton(context, button, modsOf(args), args.value("clicks", 1))) script.then(std::move(fn));
    } else if (action == "down" || action == "up") {
        const bool down = action == "down";
        script.then([&context, button, down](Script&) {
            context.input.button(button, down);
            return Script::Step::Next;
        });
    } else if (action == "wheel") {
        const float turns = args.value("wheel", 1.0f);
        for (int i = 0; i < static_cast<int>(std::ceil(std::fabs(turns))); ++i) {
            script.then([&context, turns](Script&) {
                context.input.wheel(turns > 0.0f ? 1.0f : -1.0f);
                return Script::Step::Next;
            });
            script.then(Script::frames(2));
        }
    } else if (action == "drag") {
        if (!args.contains("to_x") || !args.contains("to_y")) {
            script.then([](Script& s) { return s.fail("to_x and to_y are wanted"); });
            return;
        }
        for (auto& fn : dragFromTo(context, pointOf(args, "x", "y"), pointOf(args, "to_x", "to_y"), button,
                                   modsOf(args))) {
            script.then(std::move(fn));
        }
    } else if (action == "release") {
        script.then([&context](Script&) {
            context.input.releasePointer();
            return Script::Step::Next;
        });
    }
    script.then(Script::seconds(0.2));
    script.then(finishWith(context, after, [&context] {
        json out;
        const glm::vec2 p = context.input.pointer();
        out["pointer"] = json::array({rounded(p.x, 0), rounded(p.y, 0)});
        if (const auto* w = widgetAt(context, p)) out["under"] = widgetLabel(*w);
        else if (const uint64_t picked = pickedAt(context, p)) out["under"] = guidText(picked);
        return out;
    }));
}

/// One finger on the window as a touch screen (InputDriver::touch): down, move
/// and up by themselves, or a tap, or a drag - down, held `hold` seconds, moved
/// to (to_x, to_y) in steps of a frame, held there, lifted.
void touchTool(ToolContext& context, const json& args, Script& script) {
    using Touch = InputDriver::Touch;
    const Aftermath after(context);
    if (screenIsTheUsers(context)) {
        const std::string where = clientState(context);
        script.then([where](Script& s) { return s.fail("no touches on the screen " + where); });
        return;
    }
    const std::string action = args["action"].get<std::string>();
    const bool hasPoint = args.contains("x") && args.contains("y");
    if (action != "up" && !hasPoint) {
        script.then([](Script& s) { return s.fail("x and y are wanted"); });
        return;
    }
    const glm::vec2 at = hasPoint ? pointOf(args, "x", "y") : context.input.touchPoint();
    const double hold = args.value("hold", 0.0);
    const auto step = [&context](Touch phase, glm::vec2 p) {
        return [&context, phase, p](Script&) {
            context.input.touch(phase, p);
            return Script::Step::Next;
        };
    };
    if (action == "down") {
        script.then([&context](Script& s) {
            return context.input.touching() ? s.fail("a finger is already down: up first") : Script::Step::Next;
        });
        script.then(step(Touch::Down, at));
        script.then(Script::frames(2));
        if (hold > 0.0) script.then(Script::seconds(hold));
    } else if (action == "move" || action == "up") {
        script.then([&context](Script& s) {
            return context.input.touching() ? Script::Step::Next : s.fail("no finger is down: down first");
        });
        if (action == "move") {
            const int steps = args.value("steps", 1);
            // From wherever the finger is when this runs.
            auto from = std::make_shared<glm::vec2>(0.0f);
            script.then([&context, from](Script&) {
                *from = context.input.touchPoint();
                return Script::Step::Next;
            });
            for (int i = 1; i <= steps; ++i) {
                script.then([&context, from, at, i, steps](Script&) {
                    context.input.touch(Touch::Move, glm::mix(*from, at, static_cast<float>(i) / static_cast<float>(steps)));
                    return Script::Step::Next;
                });
                script.then(Script::frames(1));
            }
            if (hold > 0.0) script.then(Script::seconds(hold));
        } else {
            script.then([&context](Script&) {
                context.input.touch(Touch::Up, context.input.touchPoint());
                return Script::Step::Next;
            });
        }
    } else if (action == "tap" || action == "drag") {
        script.then([&context](Script& s) {
            return context.input.touching() ? s.fail("a finger is already down: up first") : Script::Step::Next;
        });
        script.then(step(Touch::Down, at));
        script.then(Script::frames(2));
        if (hold > 0.0) script.then(Script::seconds(hold));
        if (action == "drag") {
            if (!args.contains("to_x") || !args.contains("to_y")) {
                script.then([](Script& s) { return s.fail("to_x and to_y are wanted"); });
                return;
            }
            const glm::vec2 to = pointOf(args, "to_x", "to_y");
            const int steps = args.value("steps", 12);
            for (int i = 1; i <= steps; ++i) {
                script.then(step(Touch::Move, glm::mix(at, to, static_cast<float>(i) / static_cast<float>(steps))));
                script.then(Script::frames(1));
            }
            script.then(Script::frames(3));
        }
        script.then([&context](Script&) {
            context.input.touch(Touch::Up, context.input.touchPoint());
            return Script::Step::Next;
        });
    }
    script.then(Script::seconds(0.2));
    script.then(finishWith(context, after, [&context] {
        json out;
        const glm::vec2 p = context.input.touchPoint();
        out["finger"] = json::array({rounded(p.x, 0), rounded(p.y, 0)});
        out["down"] = context.input.touching();
        out["drag_armed"] = ui::touchControls().isDragArmed();
        if (const auto* w = widgetAt(context, p)) out["under"] = widgetLabel(*w);
        const json cursor = tryQueryLua(context, "return GetCursorInfo()");
        if (!cursor.is_null()) out["cursor"] = cursor;
        return out;
    }));
}

std::optional<glm::vec3> placeOf(ToolContext& context, uint64_t guid) {
    auto* gh = context.app.getGameHandler();
    const auto e = gh ? gh->getEntityManager().getEntity(guid) : nullptr;
    if (!e) return std::nullopt;
    return entityAt(context, *e);
}

/// Steps that bring an entity into the window, so that it can be pointed at:
/// the character turned to it - by the turn keys, and by the mouse where they
/// do not do it - and the camera moved where something is in the way of it.
Steps bringIntoView(ToolContext& context, uint64_t guid) {
    const auto at = [&context, guid] { return placeOf(context, guid); };
    // Whether the character looks elsewhere, so that it is out of the window
    // with the camera behind the character.
    const auto looksAway = [&context, guid](float degrees) {
        const auto place = placeOf(context, guid);
        return place && std::fabs(bearingTo(context, *place)) > degrees;
    };
    Steps out;
    out.push_back([&context, guid, at, looksAway](Script& s) {
        if (!at()) return s.fail("it is gone");
        if (!looksAway(90.0f) && clickPointOf(context, guid)) return Script::Step::Next;
        Steps steps = turnToward(context, at, false);
        steps.push_back([&context, at, looksAway](Script& script) {
            // The keys are bound to something else, or the character is not
            // turned by them now.
            if (looksAway(20.0f)) script.first(turnToward(context, at, true));
            return Script::Step::Next;
        });
        steps.push_back(Script::seconds(0.6));
        s.first(std::move(steps));
        return Script::Step::Next;
    });
    // Behind the character itself, or under it: looked at from elsewhere. By
    // where it is and not by where the character looks, which may be one that
    // cannot be turned.
    struct Views {
        static Script::Fn make(ToolContext& context, uint64_t guid, size_t i) {
            return [&context, guid, i](Script& s) {
                constexpr std::array<glm::vec2, 5> kViews = {{{0.0f, 30.0f}, {45.0f, 25.0f}, {-45.0f, 25.0f},
                                                              {0.0f, 55.0f}, {180.0f, 35.0f}}};
                if (i >= kViews.size() || clickPointOf(context, guid)) return Script::Step::Next;
                const glm::vec2 view = kViews[i];
                Steps steps = dragView(context, SDL_BUTTON_LEFT, [&context, guid, view] {
                    auto* renderer = context.app.getRenderer();
                    auto* cc = renderer ? renderer->getCameraController() : nullptr;
                    if (!cc) return glm::vec2(0.0f);
                    const auto pose = cc->currentViewPose();
                    // A pose's yaw is to the left of the facing, a bearing to
                    // its right.
                    const auto place = placeOf(context, guid);
                    const float bearing = place ? static_cast<float>(bearingTo(context, *place)) : 0.0f;
                    return glm::vec2(std::remainder(view.x - bearing - pose.yaw, 360.0f), view.y - pose.pitch);
                });
                steps.push_back(Script::seconds(0.3));
                steps.push_back(make(context, guid, i + 1));
                s.first(std::move(steps));
                return Script::Step::Next;
            };
        }
    };
    out.push_back(Views::make(context, guid, 0));
    return out;
}

/// Pointing at an entity where the client's own picker finds it, and seeing
/// that it is what the pointer is on. One that moves on meanwhile - past the
/// character, out of the window - is brought into view again.
Steps pointAtEntity(ToolContext& context, uint64_t guid) {
    struct Hunt {
        int rounds = 0;
        int tries = 0;
        uint64_t instead = 0;
    };
    auto hunt = std::make_shared<Hunt>();
    struct Loop {
        static Script::Step lost(ToolContext& context, uint64_t guid, const std::shared_ptr<Hunt>& hunt, Script& s,
                                 const char* why) {
            constexpr int kRounds = 3;
            if (++hunt->rounds < kRounds) {
                hunt->tries = 0;
                Steps again = bringIntoView(context, guid);
                again.push_back(make(context, guid, hunt));
                s.first(std::move(again));
                return Script::Step::Next;
            }
            std::string said = why;
            if (hunt->instead != 0) said += "; the client's picker finds " + guidText(hunt->instead) + " there";
            if (const auto place = placeOf(context, guid)) {
                said += "; bearing " + json(rounded(bearingTo(context, *place), 0)).dump() + ", " +
                        json(rounded(glm::length(*place - playerAt(context)), 1)).dump() + " yards";
            }
            return s.fail(std::move(said));
        }
        static Script::Fn make(ToolContext& context, uint64_t guid, std::shared_ptr<Hunt> hunt) {
            return [&context, guid, hunt](Script& s) {
                const auto at = clickPointOf(context, guid, &hunt->instead);
                if (!at) {
                    // Out of the player's sight - a roof or a floor between -
                    // no view of it will pick it either: said at once, not
                    // after three rounds of looking (tester, V506 d).
                    if (++hunt->tries >= 3) {
                        auto* gh = context.app.getGameHandler();
                        const auto e = gh ? gh->getEntityManager().getEntity(guid) : nullptr;
                        if (e && !inLineOfSight(context, *e)) {
                            const auto place = placeOf(context, guid);
                            const int yards = place ? static_cast<int>(glm::length(*place - playerAt(context))) : 0;
                            return s.fail("it cannot be reached (not in line of sight, " + std::to_string(yards) +
                                          " yards)");
                        }
                    }
                    if (hunt->tries <= 15) return Script::Step::Again;
                    return lost(context, guid, hunt, s, "no point of the window picks it");
                }
                context.input.moveTo(*at);
                // It may have moved from under the pointer by the time the
                // frame has seen it.
                Steps check;
                check.push_back(Script::frames(2));
                check.push_back([&context, guid, hunt](Script& script) {
                    const glm::vec2 p = context.input.pointer();
                    if (!interfaceAt(context, p) && pickedAt(context, p) == guid) return Script::Step::Next;
                    if (++hunt->tries > 20) return lost(context, guid, hunt, script, "it keeps moving from under the pointer");
                    Steps again;
                    again.push_back(make(context, guid, hunt));
                    script.first(std::move(again));
                    return Script::Step::Next;
                });
                s.first(std::move(check));
                return Script::Step::Next;
            };
        }
    };
    Steps out = bringIntoView(context, guid);
    out.push_back(Loop::make(context, guid, hunt));
    return out;
}

/// The entity a call means, its guid; 0 with the reason where there is none.
uint64_t guidMeant(ToolContext& context, const json& args, std::string& bad) {
    if (!args.contains("guid") && !args.contains("name") && !args.contains("unit")) {
        bad = "a guid, a name or a unit is wanted";
        return 0;
    }
    const auto e = findEntity(context, args);
    if (!e) {
        bad = "no such entity in sight of the client";
        return 0;
    }
    return e->getGuid();
}

json targetNow(ToolContext& context) {
    auto* gh = context.app.getGameHandler();
    const auto e = gh ? gh->getEntityManager().getEntity(gh->getTargetGuid()) : nullptr;
    return e ? entityJson(context, *e, false) : json();
}

void target(ToolContext& context, const json& args, Script& script) {
    const Aftermath after(context);
    const std::string which = args.value("which", std::string());
    if (!which.empty()) {
        // By the key its binding has, as a player cycles, or where it has none
        // by the slash command that does the same, in the words every language
        // of the client takes.
        struct Way {
            const char* which;
            const char* command;
            const char* slash;
        };
        constexpr std::array<Way, 6> kWays = {{{"nearest_enemy", "TARGETNEARESTENEMY", "/targetenemy"},
                                               {"nearest_friend", "TARGETNEARESTFRIEND", "/targetfriend"},
                                               {"self", "TARGETSELF", "/target player"},
                                               {"last", "TARGETLASTTARGET", "/targetlasttarget"},
                                               {"pet", "TARGETPET", "/target pet"},
                                               {"none", "", "/cleartarget"}}};
        const auto way = std::find_if(kWays.begin(), kWays.end(), [&](const Way& w) { return which == w.which; });
        if (way == kWays.end()) {
            script.then([](Script& s) { return s.fail("which?"); });
            return;
        }
        const json key = *way->command ? tryQueryLua(context, std::string("return GetBindingKey('") + way->command + "')")
                                       : json();
        SDL_Scancode code = SDL_SCANCODE_UNKNOWN;
        SDL_Keymod mods = SDL_KMOD_NONE;
        script.then(wantKeysFree(context));
        if (key.is_string() && parseChord(key.get<std::string>(), code, mods)) {
            for (auto& fn : pressKey(context, code, mods, 0.05)) script.then(std::move(fn));
        } else {
            for (auto& fn : chatLine(context, way->slash)) script.then(std::move(fn));
        }
    } else {
        std::string bad;
        const uint64_t guid = guidMeant(context, args, bad);
        if (guid == 0) {
            script.then([bad](Script& s) { return s.fail(bad); });
            return;
        }
        script.then(wantKeysFree(context));
        for (auto& fn : pointAtEntity(context, guid)) script.then(std::move(fn));
        for (auto& fn : pressButton(context, SDL_BUTTON_LEFT, SDL_KMOD_NONE, 1)) script.then(std::move(fn));
    }
    script.then(Script::seconds(0.2));
    script.then(finishWith(context, after, [&context] { return json{{"target", targetNow(context)}}; }));
}

void interact(ToolContext& context, const json& args, Script& script) {
    const Aftermath after(context);
    std::string bad;
    // The one at hand: a corpse two yards off before a living namesake across
    // the valley.
    json meant = args;
    meant["nearest"] = true;
    const uint64_t guid = guidMeant(context, meant, bad);
    if (guid == 0) {
        script.then([bad](Script& s) { return s.fail(bad); });
        return;
    }
    const auto here = [&context, guid]() -> std::optional<glm::vec3> {
        auto* gh = context.app.getGameHandler();
        const auto e = gh ? gh->getEntityManager().getEntity(guid) : nullptr;
        if (!e) return std::nullopt;
        return entityAt(context, *e);
    };
    auto walked = std::make_shared<json>();
    const auto within = static_cast<float>(args.value("within", 4.0));
    // A creature is walked up to from the side it faces: a banker or a
    // vendor behind a counter faces the hall, and a way to its own place
    // may end behind the counter (tester, Silvermoon bank). Server axes
    // (.gps): x north, y west; facing 0 north, counter-clockwise.
    const float frontYards = std::clamp(within - 1.5f, 1.0f, 3.0f);
    const auto front = [&context, guid, frontYards]() -> std::optional<glm::vec3> {
        auto* gh = context.app.getGameHandler();
        const auto e = gh ? gh->getEntityManager().getEntity(guid) : nullptr;
        if (!e || e->getType() != game::ObjectType::UNIT) return std::nullopt;
        const float facing = core::coords::canonicalToPlayerFacing(e->getOrientation());
        return entityAt(context, *e) + glm::vec3(std::cos(facing), std::sin(facing), 0.0f) * frontYards;
    };
    script.then(wantKeysFree(context));
    // A fishing bobber is right-clicked where it floats: walking up to it
    // breaks the channel that holds it (tester's wish), so approach is off
    // for one unless asked for.
    bool bobber = false;
    if (auto* gh = context.app.getGameHandler()) {
        const auto e = gh->getEntityManager().getEntity(guid);
        if (e && e->getType() == game::ObjectType::GAMEOBJECT) {
            const auto* info =
                gh->getCachedGameObjectInfo(static_cast<const game::GameObject&>(*e).getEntry());
            constexpr uint32_t kFishingNode = 17;   // GAMEOBJECT_TYPE_FISHINGNODE
            bobber = info && info->type == kFishingNode;
        }
    }
    if (args.value("approach", !bobber)) {
        using Place = std::function<std::optional<glm::vec3>()>;
        struct Walk {
            static Script::Fn make(ToolContext& context, Place here, Place front, std::shared_ptr<json> walked,
                                   float within, int left, bool toFront) {
                return [&context, here, front, walked, within, left, toFront](Script& s) {
                    const auto at = here();
                    if (!at) return s.fail("it is gone");
                    const float away = glm::length(*at - playerAt(context));
                    if (away <= within || left <= 0) return Script::Step::Next;
                    // The way to its front was tried and failed: its own
                    // place once more instead.
                    bool aimFront = toFront && front();
                    // A walk that found no way, or got no nearer, is not
                    // tried again: the call ends at once rather than after
                    // two minutes of walking into a wall (tester's wish).
                    if (walked->is_object() && walked->contains("arrived") && !(*walked)["arrived"].get<bool>()) {
                        const std::string why = walked->value("why", std::string());
                        const double before = walked->value("yards_before", 0.0);
                        const bool wasFront = walked->value("to_front", false);
                        if (wasFront) {
                            aimFront = false;
                        } else if (why == "no way there was found" || before - away < 2.0) {
                            return s.fail("it cannot be reached (" + why + ", " +
                                          std::to_string(static_cast<int>(away)) + " yards left)");
                        }
                    }
                    WalkOptions options;
                    options.stopWithin = aimFront ? 1.0f : std::max(1.0f, within - 1.0f);
                    // As long as a run there takes, twice over, from 10 to 45 seconds.
                    options.timeout = std::clamp(10.0 + 2.0 * away / 7.0, 10.0, 45.0);
                    *walked = json::object();
                    Steps steps = walkTo(context, aimFront ? front : here, options, walked);
                    steps.push_back([walked, away, aimFront](Script&) {
                        if (walked->is_object()) {
                            (*walked)["yards_before"] = away;
                            (*walked)["to_front"] = aimFront;
                        }
                        return Script::Step::Next;
                    });
                    // Where it was walked to is where it was thought to be.
                    steps.push_back(Script::seconds(0.3));
                    steps.push_back(make(context, here, front, walked, within, left - 1, aimFront));
                    s.first(std::move(steps));
                    return Script::Step::Next;
                };
            }
        };
        script.then(Walk::make(context, here, front, walked, within, 3, true));
    }
    for (auto& fn : pointAtEntity(context, guid)) script.then(std::move(fn));
    const int button = buttonNamed(args.value("button", std::string("right")));
    for (auto& fn : pressButton(context, button, modsOf(args), 1)) script.then(std::move(fn));
    // Until something comes of it.
    const double patience = args.value("wait", 2.0);
    auto clickedAt = std::make_shared<double>(-1.0);
    script.then([&context, after, patience, clickedAt](Script& s) {
        if (*clickedAt < 0.0) *clickedAt = s.now();
        const bool heard = after.heard(
            context, {"GOSSIP_SHOW", "QUEST_GREETING", "QUEST_DETAIL", "QUEST_PROGRESS", "QUEST_COMPLETE",
                      "MERCHANT_SHOW", "TRAINER_SHOW", "LOOT_OPENED", "TAXIMAP_OPENED", "BANKFRAME_OPENED",
                      "AUCTION_HOUSE_SHOW", "MAIL_SHOW", "UI_ERROR_MESSAGE", "PLAYER_ENTER_COMBAT", "ITEM_TEXT_BEGIN",
                      "CONFIRM_BINDER", "UNIT_SPELLCAST_START", "TRADE_SKILL_SHOW", "PET_STABLE_SHOW"});
        return heard || s.now() - *clickedAt > patience ? Script::Step::Next : Script::Step::Again;
    });
    script.then(Script::seconds(0.25));
    script.then(finishWith(context, after, [&context, guid, walked] {
        json out = {{"clicked", guidText(guid)}};
        auto* gh = context.app.getGameHandler();
        if (const auto e = gh ? gh->getEntityManager().getEntity(guid) : nullptr) {
            out["name"] = entityName(context, *e);
            out["distance"] = rounded(glm::length(entityAt(context, *e) - playerAt(context)), 1);
        }
        if (!walked->is_null()) out["walk"] = *walked;
        json windows = json::array();
        for (const auto* open : openWindows(context)) windows.push_back(widgetLabel(*open));
        out["windows"] = std::move(windows);
        return out;
    }));
}

}  // namespace

void addPointTools(Toolbox& box) {
    using namespace schema;
    const json button = choice("left by default", {"left", "right", "middle"});
    const json modifiers = list("held down", choice("", {"shift", "ctrl", "alt"}), 3);
    box.push_back(handsTool("click_ui",
                            "Click a frame of the interface by name (or #id): the pointer is moved onto it and the "
                            "button pressed, as a player does.",
                            object({required("name", text("the frame", 96)), optional("button", button),
                                    optional("popup", text("for a button of a StaticPopup: the dialog's which "
                                                           "(state/ui popups list it); refused when another shows",
                                                           64)),
                                    optional("clicks", integer("2 for a double click", 1, 2)),
                                    optional("modifiers", modifiers),
                                    optional("settle", number("seconds to wait for what comes of it", 0, 10))}),
                            clickUi));
    box.push_back(handsTool("hover",
                            "Put the pointer on a frame, an entity or a point and read the tooltip.",
                            object({optional("name", text("a frame", 96)), optional("guid", guid("an entity")),
                                    optional("x", number("window pixels", 0, 16384)),
                                    optional("y", number("window pixels", 0, 16384)),
                                    optional("seconds", number("to wait, 0.3 by default", 0, 10))}),
                            hover));
    box.push_back(handsTool(
        "mouse", "The mouse by window pixels: move, click, down, up, drag (to to_x, to_y), wheel, or release it.",
        object({required("action", choice("", {"move", "click", "down", "up", "drag", "wheel", "release"})),
                optional("x", number("pixels from the left", 0, 16384)),
                optional("y", number("pixels from the top", 0, 16384)),
                optional("to_x", number("of a drag", 0, 16384)), optional("to_y", number("of a drag", 0, 16384)),
                optional("button", button), optional("clicks", integer("2 for a double click", 1, 2)),
                optional("modifiers", modifiers),
                optional("wheel", number("turns; up is positive", -20, 20))}),
        mouse, 30.0, Tool::Where::Anywhere));
    box.push_back(handsTool(
        "touch",
        "One finger on the window as a phone's touch screen (turns the touch controls on for the run): down, move, up, "
        "tap, or drag (down, held `hold` seconds, moved to to_x, to_y, lifted). A hold of 0.4 s or more on a spell, "
        "action button, bag slot or macro arms a drag; moved then, it carries it; lifted still, it is a right click.",
        object({required("action", choice("", {"down", "move", "up", "tap", "drag"})),
                optional("x", number("pixels from the left", 0, 16384)),
                optional("y", number("pixels from the top", 0, 16384)),
                optional("to_x", number("of a drag", 0, 16384)), optional("to_y", number("of a drag", 0, 16384)),
                optional("hold", number("seconds held still after landing (down, tap, drag) or moving", 0, 5)),
                optional("steps", integer("frames a move or drag takes, 1 / 12 by default", 1, 120))}),
        touchTool, 30.0, Tool::Where::Anywhere));
    box.push_back(handsTool(
        "target",
        "Target something: an entity by a click on it in the world, or nearest_enemy / nearest_friend / self / last / "
        "pet by the key bound to it (by a slash command where none is), or none.",
        object({optional("guid", guid("0x...")), optional("name", text("the nearest with this in its name", 64)),
                optional("state", choice("of those with the name", {"alive", "dead", "lootable"})),
                optional("unit", text("pet, mouseover, ...", 16)),
                optional("which", choice("", {"nearest_enemy", "nearest_friend", "self", "last", "pet", "none"}))}),
        target));
    Tool i = handsTool(
        "interact",
        "Right-click an entity in the world: talk to, loot, use, attack. Walks up to it first unless approach is false "
        "(a creature from the side it faces, then to its place if that way fails; a fishing bobber: clicked where it "
        "floats unless approach is true).",
        object({optional("guid", guid("0x...")), optional("name", text("the nearest with this in its name", 64)),
                optional("state", choice("of those with the name", {"alive", "dead", "lootable"})),
                optional("unit", text("target, npc, ...", 16)), optional("approach", flag("true by default")),
                optional("within", number("yards to walk up to, 4 by default", 1, 40)), optional("button", button),
                optional("modifiers", modifiers),
                optional("wait", number("seconds to wait for what comes of it, 2 by default", 0, 20))}),
        interact);
    i.patienceOf = [](const json& a) { return 110.0 + a.value("wait", 2.0); };
    box.push_back(std::move(i));
}

}  // namespace wowee::mcp
