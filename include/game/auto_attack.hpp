#pragma once

#include "game/click_to_move.hpp"

#include <cstdint>

// The player's own attack, as the client keeps it and nothing of its own: the
// swing is asked for at any distance, goes on until the server or a change of
// target ends it, and being out of reach is said when the server says so.
namespace wowee::game {

/// The player's swing state.
struct AutoAttack {
    uint64_t target = 0;        ///< whom it is swung at
    bool startPending = false;  ///< CMSG_ATTACKSWING not answered
    bool stopPending = false;   ///< CMSG_ATTACKSTOP not answered

    [[nodiscard]] bool attacking() const { return target != 0; }
    /// Whether a CMSG_ATTACKSWING goes out - none while one is on or asked for,
    /// unless its stop is.
    [[nodiscard]] bool maySwing() const { return stopPending || (target == 0 && !startPending); }
    /// Whether there is anything to stop with CMSG_ATTACKSTOP.
    [[nodiscard]] bool mayStop() const { return attacking() || startPending; }
    /// CMSG_ATTACKSWING sent.
    void swingSent(uint64_t guid) {
        target = guid;
        startPending = true;
    }
    /// CMSG_ATTACKSTOP sent.
    void stopSent() { stopPending = true; }
    /// SMSG_ATTACKSTART.
    void started(uint64_t guid) {
        startPending = false;
        target = guid;
    }
    /// SMSG_ATTACKSTOP, and the player object's end.
    void stopped() { *this = AutoAttack{}; }
};

/// What the server refused the last swing for and when that is said next.
class SwingRefusal {
public:
    enum class Why : uint8_t { None, Distance, Facing };
    static constexpr int64_t kRepeatMs = 4000;

    /// SMSG_ATTACKSWING_NOTINRANGE and _BADFACING.
    void refused(Why why, int64_t nowMs) {
        why_ = why;
        dueMs_ = nowMs;
    }
    /// A swing of the player's that came off, and a new world.
    void clear(int64_t nowMs) { refused(Why::None, nowMs); }
    /// Each frame: said at once and every four seconds after it, for as long as
    /// the attack is on and no swing came off.
    [[nodiscard]] Why due(bool attacking, int64_t nowMs) {
        if (!attacking || why_ == Why::None || nowMs < dueMs_) return Why::None;
        dueMs_ = nowMs + kRepeatMs;
        return why_;
    }

private:
    Why why_ = Why::None;
    int64_t dueMs_ = 0;
};

/// A swing of the player's that came off at a unit four times the melee reach
/// away, or more, is the attack's last (CMSG_ATTACKSTOP).
inline bool swingLeftBehind(float distanceSq, float reachA, float reachB) {
    const float reach = click_to_move::meleeReach(reachA, reachB);
    return reach * 4.0f * reach * 4.0f <= distanceSq;
}

}  // namespace wowee::game
