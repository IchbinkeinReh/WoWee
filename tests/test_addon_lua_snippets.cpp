// The Lua this client injects into the interface, handed to Lua itself.
//
// These are C++ string literals that nothing compiles until the client runs.
// executeString answers false on a syntax error and the client carries on -
// the only sign is a warning in a log that is warning-only, and the panels
// simply are not there. Four hundred lines of Lua with no build step is four
// hundred lines where a stray `end` costs a release.
//
// This does not run them. Running needs the whole widget shim, the settings
// bridge and the interface loaded; that is what framexml_run is for. This asks
// the narrower question that has a cheap answer: does it parse.
#include <catch_amalgamated.hpp>

extern "C" {
#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"
}

#include <cstring>
#include <initializer_list>
#include <string>
#include <utility>

#include "addons/addon_lua_snippets.hpp"
#include "addons/animation_lua.hpp"
#include "addons/chat_bubble_lua.hpp"
#include "addons/nameplate_lua.hpp"
#include "addons/button_label_lua.hpp"

namespace {

/// The Lua compiler's own verdict, and its message when it refuses.
std::string compileError(const char* chunk, const char* name) {
    lua_State* L = luaL_newstate();
    REQUIRE(L != nullptr);
    // No libraries opened: parsing needs none, and the vendored Lua leaves out
    // loadlib deliberately - a game client has no business dlopening things -
    // so luaL_openlibs would not even link here.
    std::string err;
    if (luaL_loadbuffer(L, chunk, std::strlen(chunk), name) != 0) {
        const char* message = lua_tostring(L, -1);
        err = message ? message : "(no message)";
    }
    lua_close(L);
    return err;
}

/// Run several chunks in one state, and answer with what the last one returned.
///
/// More than parsing, and still short of framexml_run: enough of Lua to run a
/// snippet against stand-ins for the frames it reaches for. A failure comes
/// back as the Lua error, so the message says which chunk and which line.
std::string runChunks(std::initializer_list<std::pair<const char*, const char*>> chunks) {
    lua_State* L = luaL_newstate();
    REQUIRE(L != nullptr);
    // Only what the snippets under test use.
    lua_pushcfunction(L, luaopen_base);
    lua_call(L, 0, 0);
    for (const auto& [open, name] : {std::pair<lua_CFunction, const char*>{luaopen_table, LUA_TABLIBNAME},
                                     {luaopen_string, LUA_STRLIBNAME},
                                     {luaopen_math, LUA_MATHLIBNAME}}) {
        lua_pushcfunction(L, open);
        lua_pushstring(L, name);
        lua_call(L, 1, 0);
    }

    std::string result;
    for (const auto& [chunk, name] : chunks) {
        if (luaL_loadbuffer(L, chunk, std::strlen(chunk), name) != 0 ||
            lua_pcall(L, 0, 1, 0) != 0) {
            const char* message = lua_tostring(L, -1);
            lua_close(L);
            return std::string(name) + ": " + (message ? message : "(no message)");
        }
        const char* value = lua_tostring(L, -1);
        result = value ? value : "";
        lua_pop(L, 1);
    }
    lua_close(L);
    return result;
}

}  // namespace

TEST_CASE("the options panel script parses", "[addonlua]") {
    // Twelve categories of check button, slider and dropdown, built from the
    // settings schema. Added over several passes, none of which could have
    // been told by the compiler that it had broken the one before.
    const std::string err =
        compileError(wowee::addons::kWoweeOptionsPanelLua, "WoweeOptionsPanel");
    INFO(err);
    CHECK(err.empty());
}

TEST_CASE("the coin clearance script parses", "[addonlua]") {
    // Reaches into MoneyFrame_Update, which is Blizzard's, and hooks rather
    // than edits it - so a mistake here shows up as money that draws wrong
    // rather than as anything that says "script error".
    const std::string err =
        compileError(wowee::addons::kCoinAmountClearanceLua, "CoinAmountClearance");
    INFO(err);
    CHECK(err.empty());
}

TEST_CASE("the chat box visibility script parses", "[addonlua]") {
    // The one that proves the point of this file. It lived in the settings
    // panel as a run of adjacent C++ string literals with no separator, so the
    // `end` closing its loop ran into the `end` closing its `if` and then into
    // the `if` after that. Every click of Chat Style printed a script error and
    // changed nothing, and no build ever said so.
    const std::string err =
        compileError(wowee::addons::kChatBoxVisibilityLua, "ChatBoxVisibility");
    INFO(err);
    CHECK(err.empty());
}

TEST_CASE("the chat background swatch script parses", "[addonlua]") {
    const std::string err = compileError(wowee::addons::kChatBackgroundSwatchLua,
                                         "ChatBackgroundSwatch");
    INFO(err);
    CHECK(err.empty());
}

namespace {

/// The frame metatable, a font string and the C half of SetNormalFontObject,
/// cut down to what kButtonLabelLua calls. The stand-in for the C binding does
/// what it does: keeps the font on the button and gives it to the label the
/// button already has, without making one.
constexpr const char* kFakeButtonLua = R"LUA(
QuestFontLeft = { justifyH = 'LEFT' }
GameFontNormal = { }
GameFontNormalRight = { justifyH = 'RIGHT' }

local function fontString()
    return {
        points = {}, justifyH = 'CENTER',
        GetNumPoints = function(self) return #self.points end,
        SetPoint = function(self, point) table.insert(self.points, point) end,
    }
end
newFontString = fontString

__WoweeFrameMT = {}
__WoweeFrameMT.__index = __WoweeFrameMT
function __WoweeFrameMT:CreateFontString() return fontString() end
function __WoweeFrameMT:SetNormalFontObject(font)
    local object = type(font) == 'string' and _G[font] or font
    self.__normalFontObject = object
    local fs = self.__fontString
    if not fs then return end
    if object and object.justifyH then fs.justifyH = object.justifyH end
end
function __WoweeButtonFont(button)
    if button.__normalFontObject then button:SetNormalFontObject(button.__normalFontObject) end
end
function newButton() return setmetatable({}, __WoweeFrameMT) end
)LUA";

}  // namespace

TEST_CASE("a button's font reaches a ButtonText declared after it", "[addonlua]") {
    // GossipTitleButtonTemplate and QuestTitleButtonTemplate name
    // <NormalFont style="QuestFontLeft"/> and a <ButtonText> 275 wide anchored
    // at the left. The emitter writes the font first, as the XML reads; the
    // label has to come out justified to the left all the same, which is what
    // the client's SetFontString does with the font it stored.
    const std::string got = runChunks({
        {kFakeButtonLua, "FakeButton"},
        {wowee::addons::kButtonLabelLua, "ButtonLabel"},
        {R"LUA(
            local b = newButton()
            b:SetNormalFontObject('QuestFontLeft')
            local text = newFontString()
            text:SetPoint('LEFT')          -- the template's own anchor
            b:SetFontString(text)
            return text.justifyH .. ' ' .. #text.points .. ' ' ..
                   tostring(b:GetFontString() == text) .. ' ' ..
                   tostring(b:GetNormalFontObject() == QuestFontLeft)
        )LUA", "Gossip"},
    });
    CHECK(got == "LEFT 1 true true");
}

TEST_CASE("a label with no anchors sits where its button's font justifies", "[addonlua]") {
    // Left or right for a font that says so, the middle otherwise - which is
    // how every centred button label stays centred.
    const std::string got = runChunks({
        {kFakeButtonLua, "FakeButton"},
        {wowee::addons::kButtonLabelLua, "ButtonLabel"},
        {R"LUA(
            local out = {}
            for _, font in ipairs({ 'GameFontNormal', 'QuestFontLeft', 'GameFontNormalRight' }) do
                local b = newButton()
                b:SetNormalFontObject(font)
                if b:GetFontString() then table.insert(out, 'early') end
                local fs = __WoweeButtonLabel(b)   -- as SetText makes it
                table.insert(out, fs.points[1] .. '/' .. fs.justifyH)
            end
            local button = newButton()
            local plain = __WoweeButtonLabel(button)
            if button:GetFontString() ~= plain then table.insert(out, 'another') end
            table.insert(out, plain.points[1] .. '/' .. plain.justifyH)
            return table.concat(out, ' ')
        )LUA", "Placement"},
    });
    CHECK(got == "CENTER/CENTER LEFT/LEFT RIGHT/RIGHT CENTER/CENTER");
}

// The NOT_IN_LFG notice in the client's language. It was defined in the
// bootstrap, before GetLocale had a profile to read, so a German client got
// it in English. Run again once the locale is known, it replaces what it set
// itself - and leaves a GlobalStrings' own string alone.
TEST_CASE("the NOT_IN_LFG notice follows the client's locale once it is known", "[addonlua]") {
    const char* stubs = R"LUA(
        locale = 'enUS'
        function GetLocale() return locale end
        function __WoweeNoticeFallback(word, loc) return loc .. ':' .. word end
    )LUA";
    SECTION("set early in English, then right") {
        const std::string got = runChunks({
            {stubs, "Stubs"},
            {wowee::addons::kNoticeFallbackLua, "Early"},
            {"locale = 'deDE'", "Locale"},
            {wowee::addons::kNoticeFallbackLua, "Known"},
            {"return CHAT_NOT_IN_LFG_NOTICE", "Read"},
        });
        CHECK(got == "deDE:NOT_IN_LFG");
    }
    SECTION("a GlobalStrings that has it keeps it") {
        const std::string got = runChunks({
            {stubs, "Stubs"},
            {"CHAT_NOT_IN_LFG_NOTICE = 'own'", "GlobalStrings"},
            {"locale = 'deDE'", "Locale"},
            {wowee::addons::kNoticeFallbackLua, "Known"},
            {"return CHAT_NOT_IN_LFG_NOTICE", "Read"},
        });
        CHECK(got == "own");
    }
}

// What playing animation groups make of a region, and that it is given back.
namespace {
constexpr const char* kAnimationStandIns = R"LUA(
shown = {}
function __WoweeSetAnimOffset(p, x, y) shown.x, shown.y = x, y end
function __WoweeSetAnimRotation(p, r, at) shown.r, shown.rAt = r, at end
function __WoweeSetAnimScale(p, x, y, at) shown.sx, shown.sy, shown.sAt = x, y, at end
region = { alpha = 0.8 }
function region:GetAlpha() return self.alpha end
function region:SetAlpha(a) self.alpha = a end
function group(t)
    local g = { parent = region, isPlaying = true, dx = 0, dy = 0, rad = 0, sx = 1, sy = 1 }
    for k, v in pairs(t) do g[k] = v end
    __WoweePlayingAnimations[g] = true
    return g
end
function finish(g)
    __WoweePlayingAnimations[g] = nil
    g.isPlaying = false
    __WoweeAnimGiveBack(g)
end
function state()
    return shown.x .. ' ' .. shown.y .. ' ' .. shown.r .. ' ' .. shown.sx .. ' ' .. shown.sy .. ' ' .. region.alpha
end
)LUA";
std::string animated(const char* script) {
    return runChunks({{wowee::addons::kAnimationShowLua, "animation"}, {kAnimationStandIns, "stand-ins"}, {script, "script"}});
}
}  // namespace

TEST_CASE("an animation's region is given back as it was", "[animation]") {
    CHECK(animated("local g = group{dx = 5, dy = 60, rad = 1.5, sx = 2, sy = 0.5, alphaChange = -0.3} "
                   "__WoweeShowAnimation(region) return state()") == "5 60 1.5 2 0.5 0.5");
    CHECK(animated("local g = group{dx = 5, dy = 60, rad = 1.5, sx = 2, sy = 0.5, alphaChange = -0.3} "
                   "__WoweeShowAnimation(region) finish(g) return state()") == "0 0 0 1 1 0.8");
    // What a script made of its alpha meanwhile goes with it.
    CHECK(animated("local g = group{alphaChange = -0.3} __WoweeShowAnimation(region) region:SetAlpha(0.1) "
                   "finish(g) return state()") == "0 0 0 1 1 0.8");
    // A group without an Alpha animation leaves the alpha alone.
    CHECK(animated("local g = group{dx = 1} __WoweeShowAnimation(region) region:SetAlpha(0.25) "
                   "__WoweeShowAnimation(region) finish(g) return state()") == "0 0 0 1 1 0.25");
    // Clamped, and between nothing and all.
    CHECK(animated("local g = group{alphaChange = -2} __WoweeShowAnimation(region) return state()") == "0 0 0 1 1 0");
    CHECK(animated("local g = group{alphaChange = 2} __WoweeShowAnimation(region) return state()") == "0 0 0 1 1 1");
}

TEST_CASE("two groups on a region play together", "[animation]") {
    CHECK(animated("local a, b = group{dx = 5, alphaChange = -0.5}, group{dx = 3, dy = 2, sx = 2} "
                   "__WoweeShowAnimation(region) return state()") == "8 2 0 2 1 0.3");
    // One ends: the other goes on, and the alpha it began with is kept for it.
    CHECK(animated("local a, b = group{dx = 5, alphaChange = -0.5}, group{dx = 3, dy = 2, alphaChange = -0.25} "
                   "__WoweeShowAnimation(region) finish(a) local one = state() finish(b) "
                   "return one .. ' then ' .. state()") == "3 2 0 1 1 0.55 then 0 0 0 1 1 0.8");
    // Another region's is no matter of this one.
    CHECK(animated("local a, b = group{dx = 5}, group{dx = 3, alphaChange = -0.5} b.parent = {} "
                   "__WoweeShowAnimation(region) return state()") == "5 0 0 1 1 0.8");
    // One played again by its own script is not given back.
    CHECK(animated("local a = group{dx = 5} __WoweeShowAnimation(region) __WoweeAnimGiveBack(a) return state()") ==
          "5 0 0 1 1 0.8");
    CHECK(animated("local a = group{rad = 1, rotAnim = {originPoint = 'TOP'}, scaleAnim = {originPoint = 'LEFT'}} "
                   "__WoweeShowAnimation(region) return shown.rAt .. ' ' .. shown.sAt") == "TOP LEFT");
}

namespace {
/// Frames, textures and font strings that write down what is done to them.
constexpr const char* kFakeBubbleWorldLua = R"LUA(
made = 0
local function thing()
    local t = {shown = true}
    local function keep(name) return function(self, ...) self['got' .. name] = {...} end end
    for _, n in ipairs({'SetFrameStrata', 'SetBackdrop', 'SetTexture', 'SetHeight', 'SetFont', 'SetTextColor',
                        'SetAlpha', 'SetFrameLevel', 'ClearAllPoints'}) do t[n] = keep(n) end
    t.points = 0
    function t:SetPoint(...) self.points = self.points + 1; self.at = {...} end
    function t:SetWidth(w) self.w = w end
    function t:SetText(s) self.s = s end
    function t:GetStringWidth() return #self.s * 8 end
    function t:GetHeight() return 12.8 end
    function t:Show() self.shown = true end
    function t:Hide() self.shown = false end
    return t
end
WorldFrame = thing()
ChatTypeInfo = {YELL = {r = 1, g = 0.25, b = 0.25}}
frames = {}
function CreateFrame()
    made = made + 1
    local f = thing()
    function f:CreateTexture() self.tail = thing() return self.tail end
    function f:CreateFontString() self.text = thing() return self.text end
    frames[made] = f
    return f
end
)LUA";
}  // namespace

TEST_CASE("chat bubbles are the WorldFrame's frames, used again", "[addons][lua][chat_bubble]") {
    const std::string result = runChunks({
        {kFakeBubbleWorldLua, "world"},
        {(std::string("show = (function() ") + wowee::addons::kChatBubblesLua + " end)()").c_str(), "bubbles"},
        {R"LUA(
show(1280, 1, 'Hi', 'YELL', 0.5, 100, 200)
local f = frames[1]
local out = made .. ' ' .. f.text.w .. ' ' .. f.w .. ' ' .. f.gotSetAlpha[1] .. ' ' .. f.gotSetFrameLevel[1]
out = out .. ' ' .. f.at[1] .. ' ' .. f.at[3] .. ' ' .. f.at[4] .. ' ' .. f.at[5] .. ' ' .. f.text.gotSetTextColor[2]
-- Less than a unit off: where it was.
show(1280, 1, 'Hi', 'YELL', 1, 100.9, 199.5)
out = out .. ' ' .. f.points
show(1280, 1, 'Hi', 'YELL', 1, 101.1, 199.5)
out = out .. ' ' .. f.points .. ' ' .. f.at[4]
-- A second, long one over it; the first is gone, and its frame the next one's.
show(1280, 1, 'Hi', 'YELL', 1, 101, 200, 2, 'x', 'SAY', 1, 0, 0)
out = out .. ' ' .. made .. ' ' .. frames[2].gotSetFrameLevel[1] .. ' ' .. frames[2].text.gotSetTextColor[2]
show(1280, 2, 'x', 'SAY', 1, 0, 0)
out = out .. ' ' .. tostring(f.shown)
show(1280, 2, 'x', 'SAY', 1, 0, 0, 3, '0123456789012345678901234567890123456789', 'SAY', 1, 0, 0)
out = out .. ' ' .. made .. ' ' .. tostring(f.shown) .. ' ' .. f.text.w
show(1280)
out = out .. ' ' .. tostring(f.shown) .. ' ' .. tostring(frames[2].shown)
return out
)LUA", "check"}});
    CHECK(result == "1 32 57.6 0.5 2 BOTTOM BOTTOMLEFT 100 187.2 0.25 1 2 101.1 2 3 1 false 2 true 256 false false");
}

TEST_CASE("the About entry is in the client's language", "[addonlua]") {
    const char* stubs = R"LUA(
        function GetLocale() return 'deDE' end
        said = {}
        local function frame()
            local f = { _scripts = {}, SetText = function(self, t) table.insert(said, t) end,
                        SetScript = function(self, s, fn) self._scripts[s] = fn end }
            setmetatable(f, { __index = function(_, k)
                if k == 'CreateFontString' then return frame end
                if k == 'GetHeight' then return function() return 0 end end
                return function() end
            end })
            return f
        end
        function CreateFrame() last = frame() return last end
        GameMenuFrame, GameMenuButtonQuit, GameMenuButtonContinue, UIParent = frame(), frame(), frame(), frame()
        function HideUIPanel() end
    )LUA";
    const std::string got = runChunks({
        {stubs, "Stubs"},
        {wowee::addons::kAboutMenuLua, "About"},
        {"last._scripts.OnClick(last) return table.concat(said, '|')", "Click"},
    });
    CHECK(got == "Über WoWee|WoWee||Ein Client für World of Warcraft, von Grund auf neu geschrieben.|von Kelsi Davis|"
                 "https://github.com/IchbinkeinReh/WoWee|Im Browser öffnen");
}

namespace {
/// Frames and regions that keep what is done to them last, by the name of the method.
constexpr const char* kFakePlateWorldLua = R"LUA(
made = {}
local function thing(kind, parent, layer)
    local t = {kind = kind, parent = parent, layer = layer, shown = true, regions = {}, children = {}, calls = 0}
    return setmetatable(t, {__index = function(self, name)
        if type(name) ~= 'string' or not name:find('^%u') then return nil end
        if name == 'Show' then return function(x) x.shown = true end end
        if name == 'Hide' then return function(x) x.shown = false end end
        if name == 'CreateTexture' or name == 'CreateFontString' then
            return function(x, _, l) local r = thing(name:sub(7), x, l) x.regions[#x.regions + 1] = r return r end
        end
        return function(x, ...)
            x.calls = x.calls + 1
            x['got' .. name] = {...}
        end
    end})
end
WorldFrame = thing('Frame')
function CreateFrame(kind, _, parent)
    local f = thing(kind, parent)
    parent.children[#parent.children + 1] = f
    return f
end
function GetSpellInfo(id) return 'n', 'r', 'icon' .. id end
)LUA";
}  // namespace

TEST_CASE("nameplates are the WorldFrame's frames, with the client's regions", "[addons][lua][nameplates]") {
    const std::string result = runChunks({
        {kFakePlateWorldLua, "world"},
        {(std::string("plate, done = (function() ") + wowee::addons::kNamePlatesLua + " end)()").c_str(), "plates"},
        {R"LUA(
local function wolf(guid, x, target, cast, shield)
    plate(1280, guid, x, 300, target, 1, 'Wolf', 1, 1, 1, 5, 1, 1, 0, false, nil, 40, 60, 1, 0, 0, nil, nil, nil, false,
          cast, 0, 2, 1, 1, .7, 0, 1, shield)
end
wolf('a', 100, false)
done()
local f = WorldFrame.children[1]
local out = #WorldFrame.children .. ' ' .. #f.regions .. ' ' .. #f.children .. ' ' .. f.children[1].kind
-- The regions an addon knows it by.
out = out .. ' ' .. f.regions[2].gotSetTexture[1]:match('[^\\]*$') .. ' ' .. f.regions[7].kind .. ' ' .. f.regions[8].kind
for _, r in ipairs(f.regions) do out = out .. ' ' .. (r.shown and r.layer:sub(1, 1) or '-') end
out = out .. ' ' .. f.gotSetWidth[1] .. 'x' .. f.gotSetHeight[1] .. ' ' .. f.gotSetPoint[1] .. ' ' .. f.gotSetPoint[4]
local health, cast = f.children[1], f.children[2]
out = out .. ' ' .. health.gotSetValue[1] .. '/' .. health.gotSetMinMaxValues[2] .. ' ' .. f.gotSetFrameLevel[1] .. ' ' ..
      health.gotSetFrameLevel[1] .. ' ' .. tostring(f.shown) .. ' ' .. tostring(cast.shown)
-- Nothing is set again that is as it was.
local before = f.calls + health.calls
wolf('a', 100, false)
done()
out = out .. ' ' .. (f.calls + health.calls - before)
-- The target, casting what cannot be interrupted.
wolf('a', 100, true, 133, true)
done()
out = out .. ' ' .. f.gotSetFrameLevel[1] .. ' ' .. tostring(cast.shown) .. ' ' .. tostring(f.regions[3].shown) .. ' ' ..
      tostring(f.regions[4].shown) .. ' ' .. f.regions[5].gotSetTexture[1] .. ' ' .. cast.gotSetPoint[5]
-- Another unit: the frame again, with nothing of the one before.
wolf('b', 50, false)
done()
out = out .. ' ' .. #WorldFrame.children .. ' ' .. tostring(f.shown) .. ' ' .. tostring(cast.shown)
done()
out = out .. ' ' .. tostring(f.shown)
return out
)LUA", "check"}});
    CHECK(result == "1 11 2 StatusBar Nameplate-Border FontString FontString - A - - - - O O - - - 128x32 TOP 100 40/60 10 9 "
                    "true false 0 20 true false true icon133 -4 2 false false false");
}

// The pet bar after a vehicle (kPetBarAfterVehicleLua), a deliberate departure
// by the user's wish: left with the entry's "hide" slide by the client's order of
// events, the bar is put up once the vehicle's interface is gone and the main
// bar has stopped - after a change of seats too, and for a pet that comes late.
TEST_CASE("the pet bar comes back after a vehicle", "[addonlua]") {
    const char* world = R"LUA(
        PETACTIONBAR_XPOS, PETACTIONBAR_YPOS, PETACTIONBAR_SLIDETIME = 36, 97, 0.09
        vehicleUI, hasBar = true, false
        function UnitHasVehicleUI(u) return vehicleUI end
        function PetHasActionBar() return hasBar end
        function PetActionBar_UpdatePositionValues() end
        function UIParent_ManageFramePositions() end
        MainMenuBar = { busy = true }
        local function frame()
            local f = { scripts = {}, events = {}, shown = false }
            function f:RegisterEvent(e) self.events[e] = true end
            function f:SetScript(s, fn) self.scripts[s] = fn end
            function f:Show() self.shown = true end
            function f:Hide() self.shown = false end
            function f:IsShown() return self.shown end
            function f:SetPoint(...) self.point = { ... } end
            function f:GetParent() return nil end
            return f
        end
        function CreateFrame() watcher = frame() return watcher end
        PetActionBarFrame = frame()
        PetActionBarFrame.showgrid = 0
        PetActionBarFrame.mode = "hide"
        PetActionBarFrame.completed = 1
        -- petactionbarframe.lua 195-212, the client's.
        function ShowPetActionBar(doNotSlide)
            local b = PetActionBarFrame
            if PetHasActionBar() and b.showgrid == 0 and b.mode ~= "show" and (not b.locked or doNotSlide) then
                if MainMenuBar.busy or UnitHasVehicleUI("player") or doNotSlide then
                    b:SetPoint("TOPLEFT", nil, "BOTTOMLEFT", PETACTIONBAR_XPOS, PETACTIONBAR_YPOS)
                    b.state = "top"
                    b:Show()
                else
                    b:Show()
                    b.mode = "show"
                end
            end
        end
        function tick() watcher.scripts.OnUpdate(watcher, 0.02) end
        function say(e, u) watcher.scripts.OnEvent(watcher, e, u) end
    )LUA";
    const std::string got = runChunks({
        {world, "World"},
        {wowee::addons::kPetBarAfterVehicleLua, "PetBarAfterVehicle"},
        {R"LUA(
            local b, out = PetActionBarFrame, ""
            local function seen() out = out .. tostring(b.shown) .. "/" .. tostring(b.mode) .. " " end
            -- A change of seats: out of one, into the next.
            say("UNIT_EXITING_VEHICLE", "player") tick() seen()
            say("UNIT_EXITED_VEHICLE", "target") tick() seen()
            -- Out of the last: the main bar still slides, the pet not back yet.
            say("UNIT_EXITED_VEHICLE", "player") vehicleUI = false tick() seen()
            MainMenuBar.busy = false tick() seen()
            hasBar = true tick() seen()
            -- Hidden again by the game later: left alone, nothing pending.
            b.shown = false tick() seen()
            return out .. tostring(b.state) .. " " .. tostring(b.completed)
        )LUA", "check"}});
    CHECK(got == "false/hide false/hide false/hide false/hide true/show false/show top 1");
}

// User 2026-12-03: both original video pages (VideoOptionsEffectsPanel and
// VideoOptionsResolutionPanel) are out of the Video list, given nothing to
// commit, and the list redrawn once.
TEST_CASE("the original video pages leave the Video options", "[addonlua]") {
    const std::string got = runChunks({
        {R"LUA(
            written = 0
            local function page()
                return { shown = true, Hide = function(self) self.shown = false end,
                    okay = function() written = written + 1 end, cancel = function() written = written + 1 end,
                    default = function() written = written + 1 end, refresh = function() written = written + 1 end }
            end
            VideoOptionsEffectsPanel = page()
            VideoOptionsResolutionPanel = page()
            VideoOptionsFrame = { categoryFrame = { update = function(self) redrawn = (redrawn or 0) + 1 end } }
        )LUA", "Stubs"},
        {wowee::addons::kRetiredVideoPagesLua, "RetiredVideoPages"},
        {R"LUA(
            local out = ""
            for _, p in ipairs({ VideoOptionsEffectsPanel, VideoOptionsResolutionPanel }) do
                p.okay() p.cancel() p.default() p.refresh()
                out = out .. tostring(p.hidden) .. " " .. tostring(p.shown) .. " "
            end
            return out .. written .. " " .. tostring(redrawn)
        )LUA", "Check"},
    });
    CHECK(got == "true false true false 0 1");
}

// Without the Resolution page (a data tree that lacks it) the Effects page
// still goes.
TEST_CASE("the video pages retire one without the other", "[addonlua]") {
    const std::string got = runChunks({
        {R"LUA(
            VideoOptionsEffectsPanel = { shown = true }
            VideoOptionsResolutionPanel = nil
        )LUA", "Stubs"},
        {wowee::addons::kRetiredVideoPagesLua, "RetiredVideoPages"},
        {"return tostring(VideoOptionsEffectsPanel.hidden)", "Check"},
    });
    CHECK(got == "true");
}

// What the 3.3.5a client's video page does when a level is chosen
// (VideoOptionsEffectsPanel_SetVideoQuality): every control on every page
// shows the new values at once. These pages re-read only their own, so the
// quality preset's rows on Details and the Debug pages kept the old values -
// and stayed greyed - until the window was opened again.
TEST_CASE("a preset chosen on one page shows on every page at once", "[addonlua]") {
    const char* world = R"LUA(
        values = { graphicspreset = '0', volumetriclight = '0', dbgvllights = '700' }
        function WoweeGetSetting(k) return values[k] end
        function WoweeSetSetting(k, v)
            values[k] = v
            -- The preset sets other pages' rows, as the client does.
            if k == 'graphicspreset' and v == '7' then
                values.volumetriclight = '3'
                values.dbgvllights = '500'
            end
        end
        function WoweeSettingList()
            return {
                { key = 'graphicspreset', category = 'Graphics', kind = 'enum', label = 'Preset',
                  choices = 'Custom|Low|Medium|High|Ultra|Ultra Super|Ultra Plus|Ultra Mega', section = '',
                  default = 0, enabledwhen = '' },
                { key = 'volumetriclight', category = 'Detail', kind = 'enum', label = 'VL',
                  choices = 'Off|Low|Medium|High', section = '', default = 0, enabledwhen = '' },
                { key = 'dbgvllights', category = 'Debug Glow', kind = 'float', label = 'VL lamps',
                  min = 0, max = 1000, step = 10, section = '', default = 500,
                  enabledwhen = 'volumetriclight' },
            }
        end
        frames, menus, picked = {}, {}, {}
        local function thing(name)
            local t = { frameName = name, enabled = true }
            return setmetatable(t, { __call = function() return nil end, __index = function(self, key)
                if type(key) ~= 'string' or not key:find('^%u') then return nil end
                if key == 'GetName' then return function(x) return x.frameName end end
                if key == 'SetValue' then return function(x, v)
                    x.value = v
                    if x.scripts and x.scripts.OnValueChanged then x.scripts.OnValueChanged(x, v) end
                end end
                if key == 'SetScript' then return function(x, s, fn)
                    x.scripts = x.scripts or {}
                    x.scripts[s] = fn
                end end
                if key == 'Enable' then return function(x) x.enabled = true end end
                if key == 'Disable' then return function(x) x.enabled = false end end
                if key == 'CreateFontString' or key == 'CreateTexture' then
                    return function() return thing() end
                end
                return function() end
            end })
        end
        function CreateFrame(_, name)
            local f = thing(name)
            if name then frames[name] = f end
            return f
        end
        function UIDropDownMenu_Initialize(dropdown, fn) menus[dropdown.frameName] = fn end
        function UIDropDownMenu_CreateInfo() return {} end
        function UIDropDownMenu_AddButton(info) picked[info.value] = info end
        function UIDropDownMenu_SetText(dropdown, text) dropdown.text = text end
        function UIDropDownMenu_SetWidth() end
        function UIDropDownMenu_EnableDropDown(d) d.enabled = true end
        function UIDropDownMenu_DisableDropDown(d) d.enabled = false end
        function CloseDropDownMenus() end
        function GetLocale() return 'enUS' end
        function WoweeVersion() return '0' end
        __WoweeInterfaceVersion = 30300
        local noop = thing()
        setmetatable(_G, { __index = function(_, key)
            if type(key) == 'string' and key:find('^%u') then return noop end
            return nil
        end })
    )LUA";
    const std::string got = runChunks({
        {world, "World"},
        {(std::string("local ok, e = pcall(function() ") + wowee::addons::kWoweeOptionsPanelLua + "\nend) panelErr = (not ok) and tostring(e) or nil return 'ok'").c_str(),
         "Panels"},
        {R"LUA(
            if panelErr then return 'ERR ' .. panelErr end
            local okc, res = pcall(function()
            local vl = frames.WoweeOptionsDetailvolumetriclight
            local lamps = frames.WoweeOptionsDebugGlowdbgvllights
            -- Each page shown once, as the window opens them.
            for _, n in ipairs({ 'WoweeOptionsGraphics', 'WoweeOptionsDetail', 'WoweeOptionsDebugGlow' }) do
                frames[n].refresh()
            end
            local before = vl.text .. ' ' .. lamps.value .. ' ' .. tostring(lamps.enabled)
            -- Ultra Mega, on the Graphics page.
            picked = {}
            menus.WoweeOptionsGraphicsgraphicspreset(frames.WoweeOptionsGraphicsgraphicspreset, 1)
            picked[8].func({ value = 8 })
            local after = vl.text .. ' ' .. lamps.value .. ' ' .. tostring(lamps.enabled) .. ' ' ..
                          tostring(vl.enabled)
            -- Cancel on the Debug page still puts back what it had when opened.
            frames.WoweeOptionsDebugGlow.cancel()
            return before .. ' | ' .. after .. ' | ' .. values.dbgvllights .. ' ' .. lamps.value
            end)
            return okc and res or ('CERR ' .. tostring(res))
        )LUA", "Choose"},
    });
    CHECK(got == "Off 700 false | High 500 true true | 700 700");
}

// A preset chosen on the Video window sets the field of view, which is on the
// Camera page of the Interface window. The Video window's Cancel put back
// every row of its own pages and left the field of view where the preset had
// put it: each page put back only what it had seen when it was shown.
TEST_CASE("an options window's Cancel puts back what a preset set on another window's pages",
          "[addonlua]") {
    const char* world = R"LUA(
        values = { graphicspreset = '4', fov = '70', dbgvllights = '700' }
        writes = {}
        function WoweeGetSetting(k) return values[k] end
        function WoweeSetSetting(k, v)
            values[k] = v
            writes[#writes + 1] = k .. '=' .. v
            if k == 'graphicspreset' and v == '5' then
                values.fov = '54'
                values.dbgvllights = '500'
            elseif k == 'graphicspreset' and v == '4' then
                values.dbgvllights = '700'
            end
        end
        function WoweeSettingList()
            return {
                { key = 'graphicspreset', category = 'Graphics', kind = 'enum', label = 'Preset',
                  choices = 'Custom|Low|Medium|High|Ultra|Ultra Super|Ultra Plus|Ultra Mega', section = '',
                  default = 0, enabledwhen = '' },
                { key = 'fov', category = 'Camera', kind = 'float', label = 'FOV',
                  min = 45, max = 110, step = 1, section = '', default = 70, enabledwhen = '' },
                { key = 'dbgvllights', category = 'Debug Glow', kind = 'float', label = 'VL lamps',
                  min = 0, max = 1000, step = 10, section = '', default = 500, enabledwhen = '' },
            }
        end
        frames, menus, picked = {}, {}, {}
        local function thing(name)
            local t = { frameName = name, enabled = true }
            return setmetatable(t, { __call = function() return nil end, __index = function(self, key)
                if type(key) ~= 'string' or not key:find('^%u') then return nil end
                if key == 'GetName' then return function(x) return x.frameName end end
                if key == 'SetValue' then return function(x, v)
                    x.value = v
                    if x.scripts and x.scripts.OnValueChanged then x.scripts.OnValueChanged(x, v) end
                end end
                if key == 'SetScript' then return function(x, s, fn)
                    x.scripts = x.scripts or {}
                    x.scripts[s] = fn
                end end
                if key == 'HookScript' then return function(x, s, fn)
                    x.hooks = x.hooks or {}
                    x.hooks[s] = fn
                end end
                if key == 'Enable' then return function(x) x.enabled = true end end
                if key == 'Disable' then return function(x) x.enabled = false end end
                if key == 'CreateFontString' or key == 'CreateTexture' then
                    return function() return thing() end
                end
                return function() end
            end })
        end
        function CreateFrame(_, name)
            local f = thing(name)
            if name then frames[name] = f end
            return f
        end
        VideoOptionsFrame = thing('VideoOptionsFrame')
        InterfaceOptionsFrame = thing('InterfaceOptionsFrame')
        AudioOptionsFrame = thing('AudioOptionsFrame')
        function UIDropDownMenu_Initialize(dropdown, fn) menus[dropdown.frameName] = fn end
        function UIDropDownMenu_CreateInfo() return {} end
        function UIDropDownMenu_AddButton(info) picked[info.value] = info end
        function UIDropDownMenu_SetText(dropdown, text) dropdown.text = text end
        function UIDropDownMenu_SetWidth() end
        function UIDropDownMenu_EnableDropDown(d) d.enabled = true end
        function UIDropDownMenu_DisableDropDown(d) d.enabled = false end
        function CloseDropDownMenus() end
        function GetLocale() return 'enUS' end
        function WoweeVersion() return '0' end
        __WoweeInterfaceVersion = 30300
        local noop = thing()
        setmetatable(_G, { __index = function(_, key)
            if type(key) == 'string' and key:find('^%u') then return noop end
            return nil
        end })
    )LUA";
    const std::string got = runChunks({
        {world, "World"},
        {(std::string("local ok, e = pcall(function() ") + wowee::addons::kWoweeOptionsPanelLua + "\nend) panelErr = (not ok) and tostring(e) or nil return 'ok'").c_str(),
         "Panels"},
        {R"LUA(
            if panelErr then return 'ERR ' .. panelErr end
            local okc, res = pcall(function()
            -- The Video window opens: its pages are shown.
            if VideoOptionsFrame.hooks and VideoOptionsFrame.hooks.OnShow then VideoOptionsFrame.hooks.OnShow() end
            frames.WoweeOptionsGraphics.refresh()
            frames.WoweeOptionsDebugGlow.refresh()
            -- Ultra Super (stored 5) on the Graphics page.
            picked = {}
            menus.WoweeOptionsGraphicsgraphicspreset(frames.WoweeOptionsGraphicsgraphicspreset, 1)
            picked[6].func({ value = 6 })
            local after = values.graphicspreset .. ' ' .. values.fov .. ' ' .. values.dbgvllights
            -- Cancel: the window calls each of its panels'.
            writes = {}
            frames.WoweeOptionsGraphics.cancel()
            frames.WoweeOptionsDebugGlow.cancel()
            local back = values.graphicspreset .. ' ' .. values.fov .. ' ' .. values.dbgvllights
            -- The camera page shows it, and the preset went back first.
            return after .. ' | ' .. back .. ' | ' .. tostring(frames.WoweeOptionsCamerafov.value) .. ' | ' ..
                   table.concat(writes, ',')
            end)
            return okc and res or ('CERR ' .. tostring(res))
        )LUA", "Cancel"},
    });
    CHECK(got == "5 54 500 | 4 70 700 | 70 | graphicspreset=4,fov=70");
}
