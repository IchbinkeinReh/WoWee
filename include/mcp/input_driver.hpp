#pragma once

// The MCP server's keyboard and mouse.
//
// What it presses goes the two ways a device's press goes: an event in SDL's
// queue, which the interface, the edit boxes, the key bindings and the camera
// take from there, and the held state core::Input reads once a frame, which is
// what moves the character and clicks the world. Both before the frame's
// events are read, so one press is one press to everything that looks at it.
// Nothing is called that a key would have called.

#include <deque>
#include <string>
#include <string_view>
#include <vector>

#include <SDL3/SDL.h>
#include <glm/glm.hpp>

namespace wowee::mcp {

class Origin;

/// A key by the name the key bindings give it ("W", "SPACE", "F1", "NUMPAD3",
/// "ESCAPE"); SDL_SCANCODE_UNKNOWN for none. By what is printed on the key,
/// whatever the layout: a character first by the key that types it without
/// modifiers (as the bindings name keys), else by the key and the modifiers
/// that type it - '=' on a German board is Shift and 0 - put in `needs`.
SDL_Scancode scancodeNamed(std::string_view wowName, SDL_Keymod* needs = nullptr);
/// "CTRL-SHIFT-F1" to its key and modifiers. False for what is none.
bool parseChord(std::string_view chord, SDL_Scancode& key, SDL_Keymod& mods);

class InputDriver {
public:
    /// Marks an event as this driver's: in `which`, and in a text event's
    /// reserved field.
    static constexpr Uint32 kDevice = 0x4D435057u;

    void setWindow(SDL_Window* window) { window_ = window; }
    void setOrigin(Origin* origin) { origin_ = origin; }

    void keyDown(SDL_Scancode key, SDL_Keymod mods = SDL_KMOD_NONE);
    void keyUp(SDL_Scancode key, SDL_Keymod mods = SDL_KMOD_NONE);
    /// Modifier keys pressed, or let go of, as keys of their own.
    void modifiers(SDL_Keymod mods, bool down);
    [[nodiscard]] bool keyHeld(SDL_Scancode key) const;
    /// A movement control (core::MoveDrive's bits) held or let go of, as a
    /// pad's stick holds it: the figure's own, whatever the keys are bound to.
    void control(uint32_t bits, bool held);
    /// A control held for `seconds` and let go of, as a press: a jump, a
    /// sit, autorun.
    /// Text as a keyboard's, one event.
    void type(std::string_view utf8);

    /// The pointer, in window coordinates from the top left.
    void moveTo(const glm::vec2& at);
    /// The pointer put there with no motion event: nothing a drag turns
    /// moves, but a release is judged from there.
    void placeAt(const glm::vec2& at);
    /// A step of the mouse with the pointer where it is, which is how the
    /// camera is turned by a drag.
    void nudge(float dx, float dy);
    void button(int sdlButton, bool down, int clicks = 1);
    void wheel(float clicks);
    [[nodiscard]] bool pointerHeld() const { return pointerHeld_; }
    [[nodiscard]] glm::vec2 pointer() const { return pointer_; }
    /// The pointer back to the device.
    void releasePointer();

    /// One finger on a touch screen, in window coordinates from the top
    /// left, sent as SDL sends a real one: the mouse it makes of the first
    /// finger (`which` SDL_TOUCH_MOUSEID, left button) and then the finger
    /// event. Turns the client's touch controls on for the rest of the run
    /// (ui::TouchControls::setEmulated), so the press is held back, made a
    /// tap, a push, a long press or a drag as on a phone.
    enum class Touch { Down, Move, Up };
    void touch(Touch phase, const glm::vec2& at);
    [[nodiscard]] bool touching() const { return touching_; }
    [[nodiscard]] glm::vec2 touchPoint() const { return touchAt_; }

    /// Every key, button and control let go of.
    void releaseAll();

    /// Looks at an event off the queue before anything else does. True when it
    /// is to be dropped: a real mouse while the pointer is the server's.
    /// `handsBusy`: a call that presses something is under way.
    bool filter(const SDL_Event& event, bool handsBusy);

    /// Once a frame: typed text that has been read is let go of.
    void tick();

private:
    void push(SDL_Event& event);

    SDL_Window* window_ = nullptr;
    Origin* origin_ = nullptr;
    std::vector<SDL_Scancode> held_;
    std::vector<int> buttons_;
    SDL_Keymod mods_ = SDL_KMOD_NONE;
    bool pointerHeld_ = false;
    glm::vec2 pointer_{0.0f};
    /// The finger: down or not, where it is, and whether a touch screen has
    /// been driven at all (its mouse events are then this driver's).
    bool touching_ = false;
    bool touchUsed_ = false;
    glm::vec2 touchAt_{0.0f};
    /// An SDL text event points at its text; kept until it has been read.
    struct Typed {
        std::string text;
        int frames = 0;
    };
    std::deque<Typed> typed_;
};

}  // namespace wowee::mcp
