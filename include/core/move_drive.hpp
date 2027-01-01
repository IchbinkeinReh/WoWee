#pragma once

#include <SDL3/SDL.h>

#include <array>
#include <cstddef>
#include <cstdint>

namespace wowee::core {

/// Movement held by something that is not a keyboard: a pad's stick and
/// buttons, the on-screen stick, a VR controller, the MCP server's walking.
///
/// In the client the keyboard moves the figure only by its bindings
/// (MoveForwardStart and the rest, set from bindings.xml), so the keys a
/// player has bound are the only ones that walk. These others have no key of
/// their own to bind, and drive the same input controls directly, whatever
/// the keyboard is bound to.
///
/// The bits are the client's input controls, as the binding commands hold
/// them.
class MoveDrive {
public:
    static constexpr uint32_t kForward = 0x10, kBackward = 0x20, kStrafeLeft = 0x40, kStrafeRight = 0x80,
                              kTurnLeft = 0x100, kTurnRight = 0x200, kAutoRun = 0x1000, kAscend = 0x2000,
                              kDescend = 0x4000;

    enum Source : size_t { Pad, Touch, Vr, Tool, kSources };

    /// Holds or lets go of `bits` for one source. Each source is its own, so
    /// one letting go leaves another's hold alone.
    ///
    /// Three act on the press as their commands do: ascend is
    /// JumpOrAscendStart, which jumps as it goes down; descend is
    /// SitStandOrDescendStart, which sits or stands; autorun is
    /// ToggleAutoRun.
    void hold(Source source, uint32_t bits, bool held) {
        const uint32_t before = this->held();
        uint32_t& mine = held_[source];
        mine = held ? (mine | bits) : (mine & ~bits);
        const uint32_t pressed = this->held() & ~before;
        if (pressed & kAscend) jump_ = true;
        if (pressed & kDescend) sitStand_ = true;
        if (pressed & kAutoRun) autoRun_ = true;
    }
    void release(Source source) { hold(source, held_[source], false); }
    void releaseAll() {
        for (size_t s = 0; s < kSources; ++s) release(static_cast<Source>(s));
        jump_ = sitStand_ = autoRun_ = false;
    }

    /// Everything held, by any source.
    [[nodiscard]] uint32_t held() const {
        uint32_t all = 0;
        for (const uint32_t bits : held_) all |= bits;
        return all;
    }
    [[nodiscard]] bool held(uint32_t bit) const { return (held() & bit) != 0; }

    /// The presses, each taken once by the figure's next frame.
    bool takeJump() { return take(jump_); }
    bool takeSitStand() { return take(sitStand_); }
    bool takeAutoRun() { return take(autoRun_); }

    /// The control a movement command's default key stands for, for the
    /// schemes written as keys (the pad's table, the on-screen stick): W, S,
    /// A, D, Q, E, Space, X and NumLock. Zero for any other key.
    static constexpr uint32_t controlForDefaultKey(SDL_Scancode key) {
        switch (key) {
            case SDL_SCANCODE_W: return kForward;
            case SDL_SCANCODE_S: return kBackward;
            case SDL_SCANCODE_A: return kTurnLeft;
            case SDL_SCANCODE_D: return kTurnRight;
            case SDL_SCANCODE_Q: return kStrafeLeft;
            case SDL_SCANCODE_E: return kStrafeRight;
            case SDL_SCANCODE_SPACE: return kAscend;
            case SDL_SCANCODE_X: return kDescend;
            case SDL_SCANCODE_NUMLOCKCLEAR: return kAutoRun;
            default: return 0;
        }
    }

private:
    static bool take(bool& flag) {
        const bool was = flag;
        flag = false;
        return was;
    }
    std::array<uint32_t, kSources> held_{};
    bool jump_ = false;
    bool sitStand_ = false;
    bool autoRun_ = false;
};

/// The one the figure reads.
inline MoveDrive& moveDrive() {
    static MoveDrive drive;
    return drive;
}

}  // namespace wowee::core
