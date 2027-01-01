// A finger dragging a spell from the book to an action bar slot, through the
// same path a phone's touch takes: SDL's events for the finger (the mouse SDL
// makes of it, then the finger event), the touch controls, ImGui's mouse
// (fed the way imgui_impl_sdl3 feeds it), and the interface's mouse dispatch.
// Nothing here calls OnDragStart or OnReceiveDrag itself: the frames' own
// scripts run PickupSpell and PlaceAction, as SpellButton_OnDrag and
// ActionButton_OnReceiveDrag do.
#include <catch_amalgamated.hpp>

#include "addons/lua_engine.hpp"
#include "core/input.hpp"
#include "core/move_drive.hpp"
#include "game_replay.hpp"
#include "ui/touch_controls.hpp"
#include "ui/touch_press.hpp"
#include "ui/widget_tree.hpp"

#include <imgui.h>

#include <cstdint>
#include <deque>
#include <string>

using replay::Session;
using wowee::game::Opcode;
using wowee::game::UF;

namespace {

constexpr float kW = 1024.0f, kH = 768.0f;
constexpr uint32_t kHolyLight = 635;
constexpr SDL_TouchID kScreen = 7;
constexpr SDL_FingerID kFinger = 1;

uint64_t gNowMs = 1000;
uint64_t fakeNow() { return gNowMs; }

/// The mouse events of imgui_impl_sdl3 (ImGui_ImplSDL3_ProcessEvent), as they
/// reach ImGui's io.
void toImGui(const SDL_Event& e) {
    ImGuiIO& io = ImGui::GetIO();
    if (e.type == SDL_EVENT_MOUSE_MOTION) {
        io.AddMouseSourceEvent(e.motion.which == SDL_TOUCH_MOUSEID ? ImGuiMouseSource_TouchScreen
                                                                   : ImGuiMouseSource_Mouse);
        io.AddMousePosEvent(e.motion.x, e.motion.y);
    } else if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_UP) {
        const int button = e.button.button == SDL_BUTTON_LEFT ? 0 : e.button.button == SDL_BUTTON_RIGHT ? 1 : -1;
        if (button < 0) return;
        io.AddMouseSourceEvent(e.button.which == SDL_TOUCH_MOUSEID ? ImGuiMouseSource_TouchScreen
                                                                   : ImGuiMouseSource_Mouse);
        io.AddMouseButtonEvent(button, e.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
    }
}

struct Phone {
    Session s;
    wowee::addons::LuaEngine engine;
    wowee::ui::TouchControls touch;
    std::deque<SDL_Event> queue;   // what SDL has queued
    ImGuiContext* imgui = nullptr;
    float fx = 0.0f, fy = 0.0f;   // where the finger is

    Phone() {
        imgui = ImGui::CreateContext();
        ImGui::GetIO().Fonts->AddFontDefault();
        ImGui::GetIO().Fonts->Build();
        s.spawnPlayer({{UF::UNIT_FIELD_HEALTH, 100}, {UF::UNIT_FIELD_MAXHEALTH, 100}, {UF::UNIT_FIELD_LEVEL, 80},
                       {UF::UNIT_FIELD_BYTES_0, 1u | (2u << 8)}});
        REQUIRE(engine.initialize());
        engine.setGameHandler(&s.handler());
        s.handler().setAddonEventCallback(
            [this](const std::string& event, const std::vector<std::string>& args) { engine.fireEvent(event, args); });
        s.handler().spellNameCacheRef()[kHolyLight].name = "Holy Light";
        wowee::network::Packet known(wowee::game::wireOpcode(Opcode::SMSG_INITIAL_SPELLS));
        known.writeUInt8(0);
        known.writeUInt16(1);
        known.writeUInt32(kHolyLight);
        known.writeUInt16(0);
        known.writeUInt16(0);
        s.receive(known);
        gNowMs = 1000;
        touch.setClock(&fakeNow);
        touch.setInWorld(true);
        // A spell in the book (36 units at 100,500 from the bottom left) and
        // an action slot (at 400,100), as SpellButtonTemplate and
        // ActionButtonTemplate take them: the book's slot drags and picks
        // its spell up, the bar's slot takes a drop and places it; both
        // count their clicks.
        run("ClearCursor() log = {} "
            "local function count(self, button) log[#log + 1] = self:GetName() .. ':' .. button end "
            "src = CreateFrame('Button', 'TouchSpell', UIParent) src:SetWidth(36) src:SetHeight(36) "
            "src:SetPoint('BOTTOMLEFT', UIParent, 'BOTTOMLEFT', 100, 500) "
            "src:RegisterForDrag('LeftButton') src:RegisterForClicks('LeftButtonUp', 'RightButtonUp') "
            "src:SetScript('OnClick', count) "
            "src:SetScript('OnDragStart', function(self) log[#log + 1] = 'drag' PickupSpell('Holy Light') end) "
            "dst = CreateFrame('Button', 'TouchSlot', UIParent) dst:SetWidth(36) dst:SetHeight(36) "
            "dst:SetPoint('BOTTOMLEFT', UIParent, 'BOTTOMLEFT', 400, 100) "
            "dst:RegisterForDrag('LeftButton') dst:RegisterForClicks('LeftButtonUp', 'RightButtonUp') "
            "dst:SetScript('OnClick', count) "
            "dst:SetScript('OnReceiveDrag', function(self) log[#log + 1] = 'drop' PlaceAction(25) end) "
            "plain = CreateFrame('Button', 'TouchPlain', UIParent) plain:SetWidth(36) plain:SetHeight(36) "
            "plain:SetPoint('BOTTOMLEFT', UIParent, 'BOTTOMLEFT', 700, 500) "
            "plain:RegisterForClicks('LeftButtonUp', 'RightButtonUp') plain:SetScript('OnClick', count)");
        // Nothing under the finger yet: the tree has not been laid out.
        frame();
    }
    ~Phone() {
        touch.reset();
        s.handler().setAddonEventCallback({});
        ImGui::DestroyContext(imgui);
    }
    Phone(const Phone&) = delete;
    Phone& operator=(const Phone&) = delete;

    void run(const std::string& code) {
        INFO(code);
        const bool ok = engine.executeString(code);
        INFO(engine.lastError());
        REQUIRE(ok);
    }
    bool is(const std::string& expression) { return engine.evaluateBoolean(expression); }

    /// A frame's centre in window pixels, from the top left.
    void centre(const char* name, float& x, float& y) {
        const auto* w = engine.widgets().findByName(name);
        REQUIRE(w != nullptr);
        const float scale = engine.widgets().uiScale() > 0.0f ? engine.widgets().uiScale() : 1.0f;
        x = (w->left + w->rectW * 0.5f) * scale;
        y = kH - (w->bottom + w->rectH * 0.5f) * scale;
    }

    // SDL's order for a touch: the mouse it makes of the first finger, then
    // the finger (SDL_SendTouch / SDL_SendTouchMotion).
    SDL_Event mouseMotion(float x, float y, bool held) {
        SDL_Event e{};
        e.type = SDL_EVENT_MOUSE_MOTION;
        e.motion.which = SDL_TOUCH_MOUSEID;
        e.motion.state = held ? SDL_BUTTON_LMASK : 0;
        e.motion.x = x;
        e.motion.y = y;
        return e;
    }
    SDL_Event mouseButton(bool down) {
        SDL_Event e{};
        e.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
        e.button.which = SDL_TOUCH_MOUSEID;
        e.button.button = SDL_BUTTON_LEFT;
        e.button.down = down;
        e.button.clicks = 1;
        e.button.x = fx;
        e.button.y = fy;
        return e;
    }
    SDL_Event finger(SDL_EventType type) {
        SDL_Event e{};
        e.type = type;
        e.tfinger.touchID = kScreen;
        e.tfinger.fingerID = kFinger;
        e.tfinger.x = fx / kW;
        e.tfinger.y = fy / kH;
        e.tfinger.pressure = type == SDL_EVENT_FINGER_UP ? 0.0f : 1.0f;
        return e;
    }
    void down(float x, float y) {
        fx = x;
        fy = y;
        queue.push_back(mouseMotion(x, y, false));
        queue.push_back(mouseButton(true));
        queue.push_back(finger(SDL_EVENT_FINGER_DOWN));
    }
    void move(float x, float y) {
        fx = x;
        fy = y;
        queue.push_back(mouseMotion(x, y, true));
        queue.push_back(finger(SDL_EVENT_FINGER_MOTION));
    }
    void up() {
        queue.push_back(mouseButton(false));
        queue.push_back(finger(SDL_EVENT_FINGER_UP));
    }

    /// One frame of Application::run: the events (the controls' replays ahead
    /// of SDL's queue), the controls' update, ImGui's frame, the dispatch.
    void frame(uint64_t ms = 16) {
        gNowMs += ms;
        for (;;) {
            SDL_Event e{};
            if (!touch.takeReplay(e)) {
                if (queue.empty()) break;
                e = queue.front();
                queue.pop_front();
            }
            if (touch.handleEvent(e, static_cast<int>(kW), static_cast<int>(kH))) continue;
            toImGui(e);
        }
        touch.update();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(kW, kH);
        io.DeltaTime = static_cast<float>(ms) / 1000.0f;
        ImGui::NewFrame();
        engine.widgets().layout(kW, kH);
        wowee::addons::LuaEngine::MouseButtons buttons;
        buttons.left = ImGui::IsMouseDown(ImGuiMouseButton_Left);
        buttons.right = ImGui::IsMouseDown(ImGuiMouseButton_Right);
        engine.dispatchMouse(io.MousePos.x, io.MousePos.y, kH, buttons);
        ImGui::EndFrame();
    }
    void frames(int n, uint64_t ms = 16) {
        for (int i = 0; i < n; ++i) frame(ms);
    }
    /// The finger moved from where it is to (x, y) in `steps` frames.
    void slide(float x, float y, int steps) {
        const float x0 = fx, y0 = fy;
        for (int i = 1; i <= steps; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(steps);
            move(x0 + (x - x0) * t, y0 + (y - y0) * t);
            frame();
        }
    }
    /// What the frames' scripts wrote down, in order, space separated.
    bool logIs(const std::string& expected) {
        return text("table.concat(log, ' ')") == expected;
    }
    /// A Lua expression's value as text (through the error a failed chunk
    /// leaves in lastError).
    std::string text(const std::string& expression) {
        engine.executeString("error('<' .. tostring(" + expression + ") .. '>', 0)");
        const std::string& e = engine.lastError();
        const size_t from = e.find('<'), to = e.rfind('>');
        const std::string out = from == std::string::npos || to == std::string::npos || to < from
                                    ? e
                                    : e.substr(from + 1, to - from - 1);
        UNSCOPED_INFO(expression << " = " << out);
        return out;
    }
};

}  // namespace

TEST_CASE("a finger pushed off a spell drags it to the action bar", "[replay][interface][touch]") {
    Phone p;
    float sx = 0, sy = 0, dx = 0, dy = 0;
    p.centre("TouchSpell", sx, sy);
    p.centre("TouchSlot", dx, dy);
    p.down(sx, sy);
    p.frames(2);
    // A quick push, long before a hold: the mouse's own travel threshold.
    p.slide(dx, dy, 20);
    CHECK(p.logIs("drag"));
    CHECK(p.is("GetCursorInfo() == 'spell'"));
    CHECK_FALSE(p.is("HasAction(25)"));
    p.up();
    p.frames(3);
    CHECK(p.logIs("drag drop"));
    CHECK(p.is("GetCursorInfo() == nil"));
    CHECK(p.is("select(1, GetActionInfo(25)) == 'spell' and select(4, GetActionInfo(25)) == 635"));
}

TEST_CASE("a quick swipe off a spell is pressed where the finger landed", "[replay][interface][touch]") {
    Phone p;
    float sx = 0, sy = 0, dx = 0, dy = 0;
    p.centre("TouchSpell", sx, sy);
    p.centre("TouchSlot", dx, dy);
    p.down(sx, sy);
    p.frame();
    // The first move is already off the 36-unit button: the press is still
    // the spell's, as a mouse pressed there and moved is.
    const float scale = p.engine.widgets().uiScale() > 0.0f ? p.engine.widgets().uiScale() : 1.0f;
    p.move(sx + 40.0f * scale, sy);
    p.frames(3);
    CHECK(p.logIs("drag"));
    p.slide(dx, dy, 6);
    p.up();
    p.frames(3);
    CHECK(p.logIs("drag drop"));
    CHECK(p.is("select(4, GetActionInfo(25)) == 635"));
}

TEST_CASE("a finger held on a spell and then moved drags it at once", "[replay][interface][touch]") {
    Phone p;
    float sx = 0, sy = 0, dx = 0, dy = 0;
    p.centre("TouchSpell", sx, sy);
    p.centre("TouchSlot", dx, dy);
    p.down(sx, sy);
    // 0.45 s still: past the 0.4 s hold, short of the long press's 0.5 s.
    p.frames(30, 15);
    CHECK(p.touch.isDragArmed());
    // No right click came of it, and nothing is picked up while it is still.
    CHECK(p.logIs(""));
    CHECK(p.is("GetCursorInfo() == nil"));
    // On past the long press's time: still waiting, no right click.
    p.frames(10, 15);
    CHECK(p.logIs(""));
    // A push of the slop and no further: the drag begins without the
    // mouse's travel, the hold having said it is one.
    p.move(sx + 17.0f, sy);
    p.frames(4);
    CHECK(p.logIs("drag"));
    CHECK_FALSE(p.touch.isDragArmed());
    CHECK(p.is("GetCursorInfo() == 'spell'"));
    p.slide(dx, dy, 10);
    p.up();
    p.frames(3);
    CHECK(p.logIs("drag drop"));
    CHECK(p.is("select(4, GetActionInfo(25)) == 635"));
}

TEST_CASE("a finger held on a spell and lifted still is its right click", "[replay][interface][touch]") {
    Phone p;
    float sx = 0, sy = 0;
    p.centre("TouchSpell", sx, sy);
    p.down(sx, sy);
    p.frames(40, 15);
    p.up();
    p.frames(4);
    CHECK(p.logIs("TouchSpell:RightButton"));
    CHECK(p.is("GetCursorInfo() == nil"));
    CHECK_FALSE(p.is("HasAction(25)"));
}

TEST_CASE("a tap on a spell is a click and no drag", "[replay][interface][touch]") {
    Phone p;
    float sx = 0, sy = 0;
    p.centre("TouchSpell", sx, sy);
    p.down(sx, sy);
    p.frame();
    p.move(sx + 3.0f, sy + 2.0f);   // a finger is never quite still
    p.frame();
    p.up();
    p.frames(4);
    CHECK(p.logIs("TouchSpell:LeftButton"));
    CHECK(p.is("GetCursorInfo() == nil"));
}

TEST_CASE("a finger held on a frame that is not dragged is a right click while held", "[replay][interface][touch]") {
    Phone p;
    float x = 0, y = 0;
    p.centre("TouchPlain", x, y);
    p.down(x, y);
    p.frames(40, 15);
    CHECK_FALSE(p.touch.isDragArmed());
    CHECK(p.logIs("TouchPlain:RightButton"));
    p.up();
    p.frames(3);
    CHECK(p.logIs("TouchPlain:RightButton"));
}

TEST_CASE("a spell dragged by a finger and let go over nothing stays on the cursor", "[replay][interface][touch]") {
    Phone p;
    float sx = 0, sy = 0;
    p.centre("TouchSpell", sx, sy);
    p.down(sx, sy);
    p.frame();
    p.slide(sx + 200.0f, sy + 150.0f, 10);
    p.up();
    p.frames(3);
    // As a mouse's: over the world nothing takes it, and it stays carried
    // until a click puts it somewhere.
    CHECK(p.logIs("drag"));
    CHECK(p.is("GetCursorInfo() == 'spell'"));
    p.run("ClearCursor()");
}

namespace {
/// A finger other than the harness's first: no mouse SDL makes of it.
SDL_Event otherFinger(SDL_EventType type, SDL_FingerID id, float x, float y) {
    SDL_Event e{};
    e.type = type;
    e.tfinger.touchID = kScreen;
    e.tfinger.fingerID = id;
    e.tfinger.x = x / kW;
    e.tfinger.y = y / kH;
    e.tfinger.pressure = type == SDL_EVENT_FINGER_UP ? 0.0f : 1.0f;
    return e;
}
}  // namespace

// User decision 2026-12-03: the jump button holds jump as the key does - the
// ascend control, driven as the stick's forward, back and strafes are - while
// a finger is on it, and its first finger's left press is nobody's: no click,
// no long press. Controls rather than keys since GitHub issue 1: the keyboard
// moves only by its bindings.
TEST_CASE("the jump button holds jump while a finger is on it and clicks nothing", "[replay][interface][touch]") {
    Phone p;
    auto& input = wowee::core::Input::getInstance();
    const auto& drive = wowee::core::moveDrive();
    const auto c = p.touch.jumpButtonIn(kW, kH);
    p.down(c.x, c.y);
    p.frame();
    input.update();
    CHECK(p.touch.isJumpHeld());
    CHECK(drive.held(wowee::core::MoveDrive::kAscend));
    CHECK(wowee::core::moveDrive().takeJump());
    CHECK_FALSE(p.touch.isLookStickHeld());
    // Held past a long press: still jump, no right click.
    p.frames(40, 15);
    input.update();
    CHECK(drive.held(wowee::core::MoveDrive::kAscend));
    CHECK_FALSE(ImGui::IsMouseDown(ImGuiMouseButton_Right));
    p.up();
    p.frames(2);
    input.update();
    CHECK_FALSE(p.touch.isJumpHeld());
    CHECK_FALSE(drive.held(wowee::core::MoveDrive::kAscend));
    CHECK(p.logIs(""));
    CHECK_FALSE(p.touch.anyFingerDown());
}

TEST_CASE("the move stick held while the jump button is tapped", "[replay][interface][touch]") {
    Phone p;
    auto& input = wowee::core::Input::getInstance();
    const auto& drive = wowee::core::moveDrive();
    // The left thumb on the world: the movement stick.
    p.down(150.0f, 600.0f);
    p.frame();
    REQUIRE(p.touch.isStickHeld());
    // The right thumb taps jump: a second finger, never a pinch.
    const auto c = p.touch.jumpButtonIn(kW, kH);
    p.queue.push_back(otherFinger(SDL_EVENT_FINGER_DOWN, 2, c.x, c.y));
    p.frame();
    input.update();
    CHECK(p.touch.isJumpHeld());
    CHECK(p.touch.isStickHeld());
    CHECK(drive.held(wowee::core::MoveDrive::kAscend));
    // The stick still walks while jump is held.
    p.move(150.0f, 450.0f);
    p.frame();
    input.update();
    CHECK(drive.held(wowee::core::MoveDrive::kForward));
    CHECK(drive.held(wowee::core::MoveDrive::kAscend));
    p.queue.push_back(otherFinger(SDL_EVENT_FINGER_UP, 2, c.x, c.y));
    p.frame();
    input.update();
    CHECK_FALSE(p.touch.isJumpHeld());
    CHECK_FALSE(drive.held(wowee::core::MoveDrive::kAscend));
    CHECK(p.touch.isStickHeld());
    CHECK(drive.held(wowee::core::MoveDrive::kForward));
    p.up();
    p.frames(2);
    input.update();
    CHECK_FALSE(drive.held(wowee::core::MoveDrive::kForward));
    CHECK(p.logIs(""));
    // The jump it pressed is nobody's to take after the test.
    wowee::core::moveDrive().releaseAll();
}

TEST_CASE("what a finger carries is drawn above it", "[touch]") {
    const wowee::ui::touch::Corner c = wowee::ui::touch::carriedIconCorner(200.0f, 300.0f, 40.0f);
    CHECK(c.x == 180.0f);
    // Its bottom edge above the fingertip, by more than half its size.
    CHECK(c.y + 40.0f < 300.0f - 20.0f);
}
