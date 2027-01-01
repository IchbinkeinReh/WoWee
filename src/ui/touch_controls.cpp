#include "ui/touch_controls.hpp"

#include "core/input.hpp"
#include "core/move_drive.hpp"
#include "core/logger.hpp"
#include "rendering/camera_controller.hpp"
#include "ui/framexml_takeover.hpp"
#include "ui/safe_area.hpp"
#include "ui/touch_zones.hpp"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cmath>

namespace wowee {
namespace ui {

float TouchControls::stickRadius() const {
    if (cachedRadius_ > 0.0f) return cachedRadius_;
    // SDL3 dropped SDL_GetDisplayDPI for a content scale, which is the same
    // number this was deriving: dpi over Android's 160 baseline is 1x.
    float density = 2.0f;
    if (const float scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
        scale > 0.0f) {
        density = scale;
    }
    cachedRadius_ = kStickRadiusDp * std::max(density, 1.0f);
    return cachedRadius_;
}

bool TouchControls::held(float axis, float threshold, bool wasOn) {
    const float release = std::max(threshold - kReleaseHysteresis, 0.05f);
    return axis > (wasOn ? release : threshold);
}

TouchControls& touchControls() {
    static TouchControls instance;
    return instance;
}

void TouchControls::setInWorld(bool inWorld) {
    if (inWorld_ == inWorld) return;
    inWorld_ = inWorld;
    if (!inWorld_) reset();
}

void TouchControls::setMovementKeys(bool forward, bool back, bool left, bool right) const {
    // The movement controls themselves, not keys: the keyboard walks only by
    // what its keys are bound to, and the stick whatever they are.
    auto& drive = core::moveDrive();
    drive.hold(core::MoveDrive::Touch, core::MoveDrive::kForward, forward);
    drive.hold(core::MoveDrive::Touch, core::MoveDrive::kBackward, back);
    // Strafing rather than turning. With the right button up - which it always
    // is on a phone - a turn would swing the view as well as the feet, which is
    // not what a stick pushed sideways should do.
    drive.hold(core::MoveDrive::Touch, core::MoveDrive::kStrafeLeft, left);
    drive.hold(core::MoveDrive::Touch, core::MoveDrive::kStrafeRight, right);
}

touch::Circle TouchControls::jumpButtonIn(float windowW, float windowH) const {
    const safe_area::Insets& inset = safe_area::current();
    const touch::Area area =
        touch::usableArea(windowW, windowH, inset.left, inset.right, inset.top, inset.bottom);
    return touch::jumpButton(area, stickRadius());
}

void TouchControls::setJumpKey(bool held) const {
    // JumpOrAscendStart's control: the figure jumps as it goes down and swims
    // up while it is held, as the stick's are held.
    core::moveDrive().hold(core::MoveDrive::Touch, core::MoveDrive::kAscend, held);
}

bool TouchControls::pointOverInterface(float x, float y) {
    // This client's own windows, asked the way ImGui itself finds the hovered
    // one, at the point rather than where the cursor last was: the finger has
    // only just gone down, and ImGui has not yet seen it there. Between frames
    // the window list is last frame's, which is what is on the screen.
    if (ImGui::GetCurrentContext()) {
        ImGuiWindow* hovered = nullptr;
        ImGui::FindHoveredWindowEx(ImVec2(x, y), false, &hovered, nullptr);
        if (hovered) return true;
    }
    // FrameXML draws into ImGui's background list, so ImGui knows nothing of
    // its frames; the widget tree is asked about the same point.
    return frameXmlPointOwnsMouse(x, y);
}

bool TouchControls::handleEvent(const SDL_Event& event, int windowWidth, int windowHeight) {
    if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN || event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
        return handleTouchButton(event);
    }
    if (event.type != SDL_EVENT_FINGER_DOWN && event.type != SDL_EVENT_FINGER_MOTION &&
        event.type != SDL_EVENT_FINGER_UP && event.type != SDL_EVENT_FINGER_CANCELED) {
        return false;
    }

    const float w = static_cast<float>(std::max(windowWidth, 1));
    const float h = static_cast<float>(std::max(windowHeight, 1));
    const float x = event.tfinger.x * w;
    const float y = event.tfinger.y * h;
    const SDL_FingerID id = event.tfinger.fingerID;
    const bool down = event.type == SDL_EVENT_FINGER_DOWN;
    const bool up = event.type == SDL_EVENT_FINGER_UP || event.type == SDL_EVENT_FINGER_CANCELED;

    // Which finger SDL makes the mouse is tracked on every screen, so it is
    // right when the world appears with a finger already down.
    if (down && mouseFingerId_ == kNoFinger) mouseFingerId_ = id;
    if (up && id == mouseFingerId_) mouseFingerId_ = kNoFinger;

    if (!inWorld_) return false;

    if (down) {
        // However the finger is placed below, the left button SDL pressed for
        // it is then held for a long press or let through.
        struct Settle {
            TouchControls& controls;
            SDL_FingerID finger;
            ~Settle() { controls.settleMousePress(finger); }
        } settle{*this, id};

        // Each stick owns one half of the safe area, the full height of it.
        const safe_area::Insets& inset = safe_area::current();
        const touch::Area area =
            touch::usableArea(w, h, inset.left, inset.right, inset.top, inset.bottom);

        // A press outside the safe area - on the gesture bar, in the cutout's
        // corner - is the system's or nobody's. It is left to be a mouse, and
        // never becomes a stick, a tap the controls track or half of a pinch.
        if (!touch::inside(x, y, area)) {
            LOG_DEBUG("touch: finger down at ", x, ",", y, " outside the safe area");
            return false;
        }

        // The interface is asked first, so a bag, an action button or the
        // minimap under the thumb still gets the press. A stick that ate those
        // would be maddening. The press stays a tap or a long press.
        if (pointOverInterface(x, y)) {
            LOG_DEBUG("touch: finger down at ", x, ",", y, " over the interface");
            if (lookFingerId_ == kNoFinger) {
                lookFingerId_ = id;
                lookIsStick_ = false;
                lookX_ = x;
                lookY_ = y;
                lookMoved_ = false;
                lookTravel_ = 0.0f;
                lookDownMs_ = now_();
                longPressFired_ = false;
                dragAsked_ = dragArmed_ = false;
            }
            return false;
        }

        // The jump button, before the halves: its circle is no part of the
        // camera stick, and its finger never part of a pinch. Held, it is
        // Space held; its left press (when it is the mouse's finger) is
        // dropped unseen - no click on the world under it.
        if (jumpFingerId_ == kNoFinger && touch::inJumpButton(x, y, area, stickRadius())) {
            LOG_DEBUG("touch: jump at ", x, ",", y);
            jumpFingerId_ = id;
            jumpWasMouse_ = id == mouseFingerId_;
            if (jumpWasMouse_) leftPress_.fingerDownDropped();
            setJumpKey(true);
            return false;
        }

        const bool leftHalf = touch::halfAt(x, area) == touch::Half::Move;

        if (leftHalf && stickFingerId_ == kNoFinger) {
            LOG_DEBUG("touch: move stick at ", x, ",", y);
            stickFingerId_ = id;
            stickOriginX_ = stickAtX_ = x;
            stickOriginY_ = stickAtY_ = y;
            stickX_ = stickY_ = 0.0f;
            return false;
        }
        if (!leftHalf && lookFingerId_ == kNoFinger) {
            LOG_DEBUG("touch: camera stick at ", x, ",", y);
            lookFingerId_ = id;
            lookIsStick_ = true;
            lookX_ = x;
            lookY_ = y;
            lookMoved_ = false;
            lookTravel_ = 0.0f;
            lookDownMs_ = now_();
            longPressFired_ = false;
            dragAsked_ = dragArmed_ = false;
            return false;
        }

        // A second finger in a half whose stick is held: a pinch with that
        // stick's finger. Two thumbs, one in each half, are walking and
        // looking, never a pinch.
        if (pinchA_ == kNoFinger) {
            const bool withMove = leftHalf && stickFingerId_ != kNoFinger;
            const bool withLook = !leftHalf && isLookStickHeld();
            if (withMove || withLook) {
                pinchA_ = withMove ? stickFingerId_ : lookFingerId_;
                pinchOfMoveStick_ = withMove;
                pinchB_ = id;
                pinchBX_ = x;
                pinchBY_ = y;
                const float ax = withMove ? stickAtX_ : lookX_;
                const float ay = withMove ? stickAtY_ : lookY_;
                lastPinchSpacing_ = std::hypot(ax - x, ay - y);
                LOG_DEBUG("touch: pinch with the ", withMove ? "move" : "camera", " stick");
                // The camera stick's finger is no long press now.
                if (withLook && lookFingerId_ == mouseFingerId_ &&
                    leftPress_.moved() == touch::PressStep::Deliver) {
                    letHeldPressThrough();
                }
            }
        }
        return false;
    }

    if (up) {
        if (id == jumpFingerId_) {
            jumpFingerId_ = kNoFinger;
            setJumpKey(false);
            // Its press was dropped and masked from core::Input; SDL's
            // button is up with the finger.
            if (jumpWasMouse_) unmaskLeft();
            jumpWasMouse_ = false;
            return false;
        }
        if (id == pinchA_ || id == pinchB_) endPinch();
        if (id == stickFingerId_) {
            stickFingerId_ = kNoFinger;
            stickX_ = stickY_ = 0.0f;
            setMovementKeys(false, false, false, false);
        }
        if (id == lookFingerId_) {
            // Lifted still after a hold on a frame that is dragged: the right
            // click it would have been. SDL sends the button's release first,
            // which has done this already.
            liftArmedHold();
            dragArmed_ = dragAsked_ = false;
            lookFingerId_ = kNoFinger;
            lookIsStick_ = false;
            lookMoved_ = false;
            // The finger is off, so SDL has let go of its left button and
            // there is nothing left to read as up.
            unmaskLeft();
        }
        return false;
    }

    // SDL_EVENT_FINGER_MOTION
    const float radius = stickRadius();
    if (id == stickFingerId_) {
        stickAtX_ = x;
        stickAtY_ = y;
        if (pinchA_ != id) {
            stickX_ = std::clamp((x - stickOriginX_) / radius, -1.0f, 1.0f);
            stickY_ = std::clamp((y - stickOriginY_) / radius, -1.0f, 1.0f);
        }
    } else if (id == lookFingerId_) {
        // Distance travelled, not distance from where the finger went down: a
        // slow push arrives in many small steps and would never clear a
        // per-event threshold.
        if (!lookMoved_) {
            lookTravel_ += std::hypot(x - lookX_, y - lookY_);
            if (lookTravel_ >= kLookSlopPixels) lookMoved_ = true;
            // A push, not a tap: the press goes through and the finger drags.
            // On the interface the press goes where the finger went down, as a
            // mouse's does; after a hold on a frame that is dragged it is a drag
            // from its first frame, the mouse's travel already made.
            if (lookMoved_ && id == mouseFingerId_ &&
                leftPress_.moved() == touch::PressStep::Deliver) {
                if (lookIsStick_) {
                    letHeldPressThrough();
                } else {
                    if (dragArmed_) {
                        LOG_DEBUG("touch: held and moved at ", x, ",", y, " - drag");
                        frameXmlArmDrag();
                    }
                    dragArmed_ = false;
                    letHeldPressThroughWhereItWent(x, y);
                }
            }
        }
        // The view follows the finger one to one, the way a held mouse button
        // drags it: no rate, no centre to come back to. Only once it is a
        // push, so a tap on a target does not swing the view, and not while
        // the finger is half of a pinch, which zooms.
        if (lookIsStick_ && lookMoved_ && pinchA_ != id && inWorld_ && camera_) {
            const float dx = x - lookX_;
            const float dy = y - lookY_;
            if (dx != 0.0f || dy != 0.0f) camera_->applyLookDelta(dx, dy);
        }
        lookX_ = x;
        lookY_ = y;
    } else if (id == pinchB_) {
        pinchBX_ = x;
        pinchBY_ = y;
    } else {
        return false;
    }

    if (pinchA_ == kNoFinger || pinchB_ == kNoFinger || (id != pinchA_ && id != pinchB_)) return false;
    const float ax = pinchOfMoveStick_ ? stickAtX_ : lookX_;
    const float ay = pinchOfMoveStick_ ? stickAtY_ : lookY_;
    const float spacing = std::hypot(ax - pinchBX_, ay - pinchBY_);
    const float moved = spacing - lastPinchSpacing_;
    if (std::abs(moved) < kPinchPixelsPerNotch) return false;
    lastPinchSpacing_ = spacing;

    // Fingers spreading pulls the camera in, the way a wheel forward does. Sent
    // as a wheel event so it goes through the same clamping and the same
    // setting as a wheel, rather than reaching into the camera here.
    SDL_Event wheel{};
    wheel.type = SDL_EVENT_MOUSE_WHEEL;
    wheel.wheel.timestamp = SDL_GetTicks();
    // One float axis in SDL3: the integer y and the precise one were the
    // same measurement at two precisions, and only the finer one survived.
    wheel.wheel.y = moved / kPinchPixelsPerNotch;
    SDL_PushEvent(&wheel);
    return false;
}

bool TouchControls::handleTouchButton(const SDL_Event& event) {
    // The first finger's left button, and nothing else: a mouse, a pen and a
    // touch's other buttons go through untouched.
    if (event.button.which != SDL_TOUCH_MOUSEID || event.button.button != SDL_BUTTON_LEFT) return false;
    // One of ours, let through late.
    if (replaying_) {
        replaying_ = false;
        return false;
    }
    auto& input = core::Input::getInstance();
    if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
        if (leftPress_.buttonDown(inWorld_) != touch::PressStep::Swallow) return false;
        heldDown_ = event;
        // core::Input reads SDL's buttons rather than its events, so the press
        // is kept from it the same way.
        input.setMouseButtonMasked(SDL_BUTTON_LEFT, true);
        leftMasked_ = true;
        return true;
    }
    // A hold on a frame that is dragged, lifted without moving: the right
    // click, and the left press nobody saw stays unseen.
    liftArmedHold();
    switch (leftPress_.buttonUp()) {
    case touch::PressStep::DeliverClick:
        // A tap: the press and this release, one after the other - a click.
        LOG_DEBUG("touch: tap at ", lookX_, ",", lookY_, " - left click");
        replayHeldPress(&event);
        // SDL's button is already up, so core::Input is given the press for
        // the one frame (update() lets it go).
        unmaskLeft();
        input.setVirtualMouseButton(SDL_BUTTON_LEFT, true);
        tapPressed_ = true;
        return true;
    case touch::PressStep::Swallow:
        // The release of a press nobody saw: a long press's.
        return true;
    default:
        return false;
    }
}

bool TouchControls::takeReplay(SDL_Event& event) {
    if (replayNext_ >= replayCount_) return false;
    event = replay_[replayNext_++];
    if (replayNext_ >= replayCount_) replayCount_ = replayNext_ = 0;
    // Only a button is looked for again in handleTouchButton; the pointer's
    // moves around a press go through as they are.
    if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN || event.type == SDL_EVENT_MOUSE_BUTTON_UP) replaying_ = true;
    return true;
}

void TouchControls::replayHeldPress(const SDL_Event* release) {
    replay_[0] = heldDown_;
    replayCount_ = 1;
    if (release) replay_[replayCount_++] = *release;
    replayNext_ = 0;
}

void TouchControls::letHeldPressThrough() {
    replayHeldPress(nullptr);
    unmaskLeft();
}

void TouchControls::letHeldPressThroughWhereItWent(float nowX, float nowY) {
    // The pointer as SDL moves it for the finger: the touch mouse's.
    const auto motion = [this](float x, float y, SDL_MouseButtonFlags state) {
        SDL_Event m{};
        m.type = SDL_EVENT_MOUSE_MOTION;
        m.motion.timestamp = heldDown_.button.timestamp;
        m.motion.windowID = heldDown_.button.windowID;
        m.motion.which = SDL_TOUCH_MOUSEID;
        m.motion.state = state;
        m.motion.x = x;
        m.motion.y = y;
        return m;
    };
    replay_[0] = motion(heldDown_.button.x, heldDown_.button.y, 0);
    replay_[1] = heldDown_;
    replay_[2] = motion(nowX, nowY, SDL_BUTTON_LMASK);
    replayCount_ = 3;
    replayNext_ = 0;
    unmaskLeft();
}

void TouchControls::liftArmedHold() {
    if (!dragArmed_ || !leftPress_.held()) return;
    // Dropped: the release that follows is swallowed with it.
    leftPress_.longPress();
    dragArmed_ = false;
    rightClickOnLift_ = true;
    LOG_DEBUG("touch: hold lifted at ", lookX_, ",", lookY_, " - right click");
}

void TouchControls::pressRight() {
    // Both channels, as the gamepad presses its buttons: the world polls
    // core::Input, and every panel asks ImGui. core::Input still reads the
    // left button as up (it is masked until the finger lifts), so the world
    // does not take both buttons for walking forward, and its right click,
    // which only counts with the left one up, does count.
    core::Input::getInstance().setVirtualMouseButton(SDL_BUTTON_RIGHT, true);
    ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Right, true);
    rightHeld_ = true;
}

void TouchControls::unmaskLeft() {
    if (!leftMasked_) return;
    core::Input::getInstance().setMouseButtonMasked(SDL_BUTTON_LEFT, false);
    leftMasked_ = false;
}

void TouchControls::settleMousePress(SDL_FingerID id) {
    // The jump button's press is dropped already (fingerDownDropped).
    if (id != mouseFingerId_ || id == jumpFingerId_) return;
    // Long-pressable when it took the camera stick or a frame: the finger
    // updateLongPress() watches.
    if (leftPress_.fingerDown(lookFingerId_ == id) == touch::PressStep::Deliver) letHeldPressThrough();
}

void TouchControls::endPinch() {
    if (pinchA_ == stickFingerId_ && stickFingerId_ != kNoFinger) {
        stickOriginX_ = stickAtX_;
        stickOriginY_ = stickAtY_;
        stickX_ = stickY_ = 0.0f;
    }
    pinchA_ = pinchB_ = kNoFinger;
}

void TouchControls::updateLongPress() {
    auto& input = core::Input::getInstance();
    // Pressed last frame, let go this one: a click, which is what both the
    // world's targeting and the interface's OnClick wait for the release of.
    if (rightHeld_) {
        input.setVirtualMouseButton(SDL_BUTTON_RIGHT, false);
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Right, false);
        rightHeld_ = false;
    }
    // A hold on a frame that is dragged, lifted still: its right click now,
    // let go of at the next update as a long press's is.
    if (rightClickOnLift_) {
        rightClickOnLift_ = false;
        if (inWorld_) pressRight();
        return;
    }
    // Only the finger SDL is reporting as the mouse: the click lands where the
    // mouse is, and with the other thumb on the movement stick that is under
    // the other thumb.
    if (!inWorld_ || longPressFired_ || lookFingerId_ == kNoFinger || lookMoved_ ||
        lookFingerId_ != mouseFingerId_ || pinchA_ != kNoFinger) {
        return;
    }
    const uint64_t heldMs = now_() - lookDownMs_;
    // On a frame that is dragged - asked once, where the finger is - the hold
    // is a drag waiting to move, or a right click when it lifts still.
    if (heldMs >= kDragHoldMs && !dragAsked_ && !lookIsStick_ && leftPress_.held()) {
        dragAsked_ = true;
        if (frameXmlPointTakesDrag(lookX_, lookY_)) {
            LOG_DEBUG("touch: hold at ", lookX_, ",", lookY_, " on a frame that drags - move to drag it");
            dragArmed_ = true;
            longPressFired_ = true;
            return;
        }
    }
    if (heldMs < kLongPressMs) return;
    longPressFired_ = true;
    // The left button SDL pressed for the finger has been held back from
    // everything since it went down (touch::HeldPress), and now never goes
    // through: the long press is a right click and nothing else, as a
    // desktop's is. Letting the left button go here instead was a left click
    // to every frame and to the world - a unit frame targeted its unit before
    // its menu opened. A press already let through (the finger was not held)
    // makes no long press.
    if (!leftPress_.longPress()) return;
    LOG_DEBUG("touch: long press at ", lookX_, ",", lookY_, " - right click");
    pressRight();
}

void TouchControls::endLongPress() {
    auto& input = core::Input::getInstance();
    if (rightHeld_) {
        input.setVirtualMouseButton(SDL_BUTTON_RIGHT, false);
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Right, false);
        rightHeld_ = false;
    }
    unmaskLeft();
    // A press held with the finger down is forgotten, and a tap's press for
    // core::Input let go.
    leftPress_.reset();
    replayCount_ = replayNext_ = 0;
    replaying_ = false;
    if (tapPressed_) {
        input.setVirtualMouseButton(SDL_BUTTON_LEFT, false);
        tapPressed_ = false;
    }
    longPressFired_ = false;
    dragAsked_ = dragArmed_ = rightClickOnLift_ = false;
}

void TouchControls::update() {
    // A tap's press was core::Input's for the frame just read; this one reads
    // its release.
    if (tapPressed_) {
        core::Input::getInstance().setVirtualMouseButton(SDL_BUTTON_LEFT, false);
        tapPressed_ = false;
    }
    // A press whose finger never came: let through (taken ahead of next
    // frame's events).
    if (leftPress_.update() == touch::PressStep::Deliver) letHeldPressThrough();
    updateLongPress();

    if (!inWorld_ || stickFingerId_ == kNoFinger ||
        (pinchA_ != kNoFinger && pinchOfMoveStick_)) {
        wasForward_ = wasBack_ = wasLeft_ = wasRight_ = false;
        setMovementKeys(false, false, false, false);
        return;
    }
    // Up is forward, sideways is a strafe: the stick moves the character and
    // never the view, which is the other thumb's job.
    //
    // Sideways asks for more of the stick than forward, and each direction lets
    // go later than it took hold, so that holding a heading does not need the
    // thumb kept still to the pixel.
    wasForward_ = held(-stickY_, kWalkDeadzone, wasForward_);
    wasBack_    = held( stickY_, kWalkDeadzone, wasBack_);
    wasLeft_    = held(-stickX_, kStrafeDeadzone, wasLeft_);
    wasRight_   = held( stickX_, kStrafeDeadzone, wasRight_);
    setMovementKeys(wasForward_, wasBack_, wasLeft_, wasRight_);
}

void TouchControls::draw() const {
    if (!inWorld_) return;

    // A ring closing round a finger held still, so a long press can be seen
    // coming and the finger lifted in time if a right click was not meant. In
    // front of everything, because the finger is usually on a frame.
    if (lookFingerId_ != kNoFinger && lookFingerId_ == mouseFingerId_ && !lookMoved_ &&
        !longPressFired_ && pinchA_ == kNoFinger && leftPress_.held()) {
        const uint64_t heldMs = now_() - lookDownMs_;
        if (heldMs >= kLongPressHintMs) {
            if (ImDrawList* fg = ImGui::GetForegroundDrawList()) {
                const float t = std::min(1.0f, static_cast<float>(heldMs - kLongPressHintMs) /
                                                   static_cast<float>(kLongPressMs - kLongPressHintMs));
                const float r = stickRadius() * 0.35f;
                const ImVec2 c(lookX_, lookY_);
                constexpr float kTop = -1.5707963f;
                fg->PathArcTo(c, r, kTop, kTop + t * 6.2831853f, 40);
                fg->PathStroke(IM_COL32(255, 255, 255, 170), 0, 4.0f);
            }
        }
    }
    // The hold on a frame that is dragged has taken: a whole ring in gold, so
    // it shows that moving now carries what is held (and lifting is the right
    // click it otherwise is).
    if (dragArmed_ && lookFingerId_ != kNoFinger && !lookMoved_) {
        if (ImDrawList* fg = ImGui::GetForegroundDrawList()) {
            fg->AddCircle(ImVec2(lookX_, lookY_), stickRadius() * 0.35f, IM_COL32(255, 209, 0, 220), 40, 5.0f);
        }
    }

    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    if (!dl) return;
    const float radius = stickRadius();
    // Both sticks get the same two rings and knob, so the pair reads as one
    // control. The inner ring is where sideways starts on the movement stick
    // and where turning starts on the camera stick.
    auto ring = [&](float ox, float oy, float sx, float sy) {
        const ImVec2 origin(ox, oy);
        const ImVec2 knob(ox + sx * radius, oy + sy * radius);
        dl->AddCircle(origin, radius, IM_COL32(255, 255, 255, 60), 48, 3.0f);
        dl->AddCircle(origin, radius * kStrafeDeadzone, IM_COL32(255, 255, 255, 35), 40, 2.0f);
        dl->AddCircleFilled(knob, radius * 0.28f, IM_COL32(255, 255, 255, 95), 32);
    };
    // Only the movement stick: the right thumb drags the view directly and
    // has no stick to show.
    if (stickFingerId_ != kNoFinger) ring(stickOriginX_, stickOriginY_, stickX_, stickY_);

    // The jump button, always there in the world: a ring with an up chevron,
    // filled and brighter while a finger holds it.
    {
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        const touch::Circle c = jumpButtonIn(display.x, display.y);
        const bool pressed = jumpFingerId_ != kNoFinger;
        const ImVec2 centre(c.x, c.y);
        dl->AddCircleFilled(centre, c.r, pressed ? IM_COL32(255, 255, 255, 110) : IM_COL32(0, 0, 0, 60), 40);
        dl->AddCircle(centre, c.r, pressed ? IM_COL32(255, 255, 255, 200) : IM_COL32(255, 255, 255, 90), 40,
                      pressed ? 4.0f : 3.0f);
        const float a = c.r * 0.38f;
        const ImU32 mark = pressed ? IM_COL32(255, 255, 255, 240) : IM_COL32(255, 255, 255, 150);
        const ImVec2 chevron[3] = {ImVec2(c.x - a, c.y + a * 0.5f), ImVec2(c.x, c.y - a * 0.6f),
                                   ImVec2(c.x + a, c.y + a * 0.5f)};
        dl->AddPolyline(chevron, 3, mark, ImDrawFlags_None, pressed ? 5.0f : 4.0f);
    }
}

void TouchControls::reset() {
    stickFingerId_ = kNoFinger;
    lookFingerId_ = kNoFinger;
    lookIsStick_ = false;
    lookMoved_ = false;
    lookTravel_ = 0.0f;
    pinchA_ = pinchB_ = kNoFinger;
    stickX_ = stickY_ = 0.0f;
    wasForward_ = wasBack_ = wasLeft_ = wasRight_ = false;
    jumpFingerId_ = kNoFinger;
    jumpWasMouse_ = false;
    endLongPress();
    // Everything the stick could be holding, not just the four it uses now.
    core::Input::getInstance().clearVirtualKeys();
    core::moveDrive().release(core::MoveDrive::Touch);
}

}  // namespace ui
}  // namespace wowee
