#include "core/input.hpp"

#include "core/app_clock.hpp"

namespace wowee {
namespace core {

Input& Input::getInstance() {
    static Input instance;
    return instance;
}

void Input::update() {
    // Copy current state to previous
    previousKeyState = currentKeyState;
    previousMouseState = currentMouseState;
    previousMousePosition = mousePosition;

    // Get current keyboard state
    // bool per key in SDL3, where SDL2 gave a byte.
    const bool* keyState = SDL_GetKeyboardState(nullptr);
    for (int i = 0; i < NUM_KEYS; ++i) {
        const bool held = keyState[i] || virtualKeyState[i];
        if (!held) spentKeyState[i] = false;
        currentKeyState[i] = held && !spentKeyState[i];
    }

    // Get current mouse state
    // Floats in SDL3: the pointer can sit between pixels on a scaled display.
    float mouseX = 0.0f;
    float mouseY = 0.0f;
    const SDL_MouseButtonFlags mouseState = SDL_GetMouseState(&mouseX, &mouseY);
    mousePosition = hasVirtualMousePos_ ? virtualMousePos_ : glm::vec2(mouseX, mouseY);

    // SDL_BUTTON_MASK(x) is defined as (1 << (x-1)), so button indices are 1-based.
    // SDL_BUTTON_MASK(0) is undefined behavior (negative shift). Start at 1.
    currentMouseState[0] = false;
    for (int i = 1; i < NUM_MOUSE_BUTTONS; ++i) {
        currentMouseState[i] = !spentMouseState[i] &&
                               ((((mouseState & SDL_BUTTON_MASK(i)) != 0 || emulatedDeviceMouseState[i]) &&
                                  !maskedMouseState[i]) ||
                                virtualMouseState[i]);
    }

    // Calculate mouse delta
    mouseDelta = mousePosition - previousMousePosition;

    if (currentKeyState != previousKeyState || currentMouseState != previousMouseState ||
        mousePosition != previousMousePosition)
        noteHardwareEvent();
}

void Input::noteHardwareEvent() { lastHardwareEvent_ = appTimeSeconds(); }

uint32_t Input::idleMs() const {
    return static_cast<uint32_t>((appTimeSeconds() - lastHardwareEvent_) * 1000.0);
}

void Input::setVirtualKey(SDL_Scancode key, bool held) {
    if (key < 0 || key >= NUM_KEYS) return;
    virtualKeyState[key] = held;
}

void Input::setKeySpent(SDL_Scancode key) {
    if (key < 0 || key >= NUM_KEYS) return;
    // The modifiers are asked about as they stand, whoever takes their press.
    if (key >= SDL_SCANCODE_LCTRL && key <= SDL_SCANCODE_RGUI) return;
    spentKeyState[key] = true;
    noteHardwareEvent();
}

void Input::setVirtualMouseButton(int button, bool held) {
    if (button < 0 || button >= NUM_MOUSE_BUTTONS) return;
    virtualMouseState[button] = held;
}

void Input::setMouseButtonMasked(int button, bool masked) {
    if (button < 0 || button >= NUM_MOUSE_BUTTONS) return;
    maskedMouseState[button] = masked;
}

void Input::setEmulatedDeviceMouseButton(int button, bool held) {
    if (button < 0 || button >= NUM_MOUSE_BUTTONS) return;
    emulatedDeviceMouseState[button] = held;
}

void Input::setMouseButtonSpent(int button, bool spent) {
    if (button < 0 || button >= NUM_MOUSE_BUTTONS) return;
    spentMouseState[button] = spent;
}

void Input::clearVirtualKeys() {
    virtualKeyState.fill(false);
}

bool Input::isKeyPressed(SDL_Scancode key) const {
    if (key < 0 || key >= NUM_KEYS) return false;
    return currentKeyState[key];
}

bool Input::isKeyJustPressed(SDL_Scancode key) const {
    if (key < 0 || key >= NUM_KEYS) return false;
    return currentKeyState[key] && !previousKeyState[key];
}
bool Input::isMouseButtonPressed(int button) const {
    if (button < 0 || button >= NUM_MOUSE_BUTTONS) return false;
    return currentMouseState[button];
}

bool Input::isMouseButtonJustPressed(int button) const {
    if (button < 0 || button >= NUM_MOUSE_BUTTONS) return false;
    return currentMouseState[button] && !previousMouseState[button];
}

bool Input::isMouseButtonJustReleased(int button) const {
    if (button < 0 || button >= NUM_MOUSE_BUTTONS) return false;
    return !currentMouseState[button] && previousMouseState[button];
}
} // namespace core
} // namespace wowee
