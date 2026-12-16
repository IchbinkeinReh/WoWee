#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <utility>
#include <vector>

#include "game/protocol_constants.hpp"

namespace wowee::game::go_interaction {

/// A game object's animation states, the object's index into the table:
/// Spawn, Closed, Open, Opened, Close, Destroy, Destroyed, Rebuild, then
/// Custom0..3 and Despawn (AnimationData 145..157).
inline constexpr uint8_t kStateClosed = 1;
inline constexpr uint8_t kStateOpen = 2;
inline constexpr uint8_t kStateOpened = 3;
inline constexpr uint8_t kStateClose = 4;
inline constexpr uint8_t kStateDestroy = 5;
inline constexpr uint8_t kStateDestroyed = 6;
inline constexpr uint8_t kStateRebuild = 7;
inline constexpr uint8_t kStateCustom0 = 8;
inline constexpr uint8_t kStateDespawn = 12;

/// The states' animations (AnimationData).
inline constexpr uint32_t kStateAnimation[13] = {145, 147, 148, 149, 146, 150, 151, 152, 153, 154, 155, 156, 157};

/// The state a transition leads to as its sequence ends - none for the rest.
[[nodiscard]] constexpr std::optional<uint8_t> stateAfter(uint8_t state) {
    switch (state) {
        case kStateOpen: return kStateOpened;
        case kStateClose:
        case kStateRebuild: return kStateClosed;
        case kStateDestroy: return kStateDestroyed;
        default: return std::nullopt;
    }
}

/// The animation a state asks its model for - the state's own, or the one that stands in
/// for it on a model without, `held` on its first frame where it is asked for at speed 0.
/// `has` answers for the model's sequences.
struct StateAnimation {
    uint32_t anim = 0;
    bool held = false;
};
template <class Has>
[[nodiscard]] StateAnimation stateAnimation(uint8_t state, const Has& has) {
    constexpr uint32_t kStand = 0, kClose = 146, kClosed = 147, kOpen = 148, kOpened = 149, kDestroy = 150,
                       kDestroyed = 151;
    const uint32_t anim = state < std::size(kStateAnimation) ? kStateAnimation[state] : kStand;
    if (has(anim)) return {anim};
    switch (anim) {
        case kClose: return {has(kOpen) ? kClose : kClosed};
        case kClosed:
            if (has(kClose)) return {kClosed};
            return has(kOpen) ? StateAnimation{kOpen, true} : StateAnimation{kStand};
        case kOpen:
            if (has(kClose)) return {kOpen};
            return {has(kDestroy) ? kDestroy : kOpened};
        case kOpened:
            if (has(kOpen)) return {kOpened};
            return has(kClose) ? StateAnimation{kClose, true} : StateAnimation{kDestroyed};
        default: return {anim};
    }
}

/// What the type's handler does with its animation.
enum class Action : uint8_t {
    None,
    /// Enter `state`.
    Enter,
    /// Enter `state` only if the model has its animation.
    EnterIfModelHas,
    /// A custom animation: as EnterIfModelHas, or, while the model is still
    /// loading, noted and played as it arrives.
    PlayCustom,
    /// Enter `state` only if the model is not showing its Open already - Open,
    /// or what AnimationData falls back to without one.
    EnterUnlessShowingOpen,
};

struct Step {
    Action action = Action::None;
    uint8_t state = 0;
};

/// A QUESTGIVER's customAnim: of type 2's data fields, the one of kind 0x16 -
/// data4. 0 when the template is not cached.
[[nodiscard]] inline uint32_t questGiverCustomAnim(const uint32_t* data) {
    return data ? data[4] : 0u;
}

/// The object became the interaction object.
///   type 2   with no customAnim, Open unless it shows it already;
///            with one, the custom animation for customAnim + 1 -
///            Custom0..3 and Despawn for 1..5 -
///            which a model still loading gets when it arrives
///   type 9   Open
///   19, 34   (mailbox, guild bank): Custom0
/// Every other type does nothing.
[[nodiscard]] inline Step onOpen(uint32_t goType, const uint32_t* data) {
    switch (goType) {
        case 2: {
            const uint32_t custom = questGiverCustomAnim(data);
            if (custom == 0) return {Action::EnterUnlessShowingOpen, kStateOpen};
            // Past 5 the table holds something that is not a state.
            if (custom > 5) return {};
            return {Action::PlayCustom, static_cast<uint8_t>(kStateCustom0 + custom - 1)};
        }
        case 9:
            return {Action::Enter, kStateOpen};
        case 19:
        case 34:
            return {Action::EnterIfModelHas, kStateCustom0};
        default:
            return {};
    }
}

/// Whether the type handler's slot 0x4c, through which a custom animation is
/// played, is: enter the state if the model has its animation. The handlers
/// for types 4, 7, 11, 13, 14, 15, 31, 32, 33 and 35, and the base one for a
/// type with no case of its own (20, 21, 28 and past 35), do nothing there.
[[nodiscard]] inline bool playsCustomAnimation(uint32_t goType) {
    switch (goType) {
        case 4: case 7: case 11: case 13: case 14: case 15:
        case 20: case 21: case 28:
        case 31: case 32: case 33: case 35:
            return false;
        default:
            return goType < 35;
    }
}

/// Whether a game object of the type is in a mover's way at all - not a door to
/// a player's ghost.
[[nodiscard]] constexpr bool inTheWay(uint32_t goType, bool ghost) { return !ghost || goType != 0; }

/// The state a change of the server's GOState (0 ACTIVE, 1 READY, 2
/// ACTIVE_ALTERNATIVE) from `from` to `to` is played as. The client also asks
/// an animation progress it is sent; it is unset (0xFFFF) outside a transition
/// under way, which is what this assumes.
[[nodiscard]] constexpr uint8_t stateForChange(uint8_t from, uint8_t to) {
    switch (to) {
        case 0:  return from != 1 ? kStateOpened : kStateOpen;
        case 1:  return from == 0 ? kStateClose : (from == 2 ? kStateRebuild : kStateClosed);
        default: return from != 1 ? kStateDestroyed : kStateDestroy;
    }
}

/// A door's (type 0) state entry also sets whether it collides: only in Closed
/// (1), so not while it plays a
/// custom animation or Despawn. Other types' entry leaves it as it is
/// (nullopt).
[[nodiscard]] inline std::optional<bool> collidesAfterEntering(uint32_t goType, uint8_t state) {
    if (goType != 0) return std::nullopt;
    return state == 1;
}

/// SMSG_GAMEOBJECT_CUSTOM_ANIM: an index under 4 plays custom animation 0..3;
/// any other is ignored.
[[nodiscard]] inline std::optional<uint8_t> customAnimState(uint32_t index) {
    if (index >= 4) return std::nullopt;
    return static_cast<uint8_t>(kStateCustom0 + index);
}

/// As a custom animation ends: Custom0..3 take the server state's pose again
/// (slot 0x30, unless taken away meanwhile). Despawn has no case - the model
/// goes on with its sequence as the M2 plays it on.
[[nodiscard]] inline bool customAnimEndRestoresPose(uint8_t state) {
    return state >= kStateCustom0 && state < kStateDespawn;
}

/// The interaction object was cleared.
///   type 2   Close, with no customAnim and the object in Open
///            or Opened
///   type 9   Close
/// Every other type's slot does nothing.
[[nodiscard]] inline Step onClose(uint32_t goType, const uint32_t* data, uint8_t current) {
    switch (goType) {
        case 2:
            if (questGiverCustomAnim(data) == 0 &&
                (current == kStateOpen || current == kStateOpened)) {
                return {Action::Enter, kStateClose};
            }
            return {};
        case 9:
            return {Action::Enter, kStateClose};
        default:
            return {};
    }
}

/// Entering `to` from `from` reverses a transition - Open and Close, Destroy
/// and Rebuild - which then starts where the other got to.
[[nodiscard]] inline bool reversesTransition(uint8_t from, uint8_t to) {
    return (from == kStateOpen && to == kStateClose) || (from == kStateClose && to == kStateOpen) ||
           (from == kStateDestroy && to == kStateRebuild) || (from == kStateRebuild && to == kStateDestroy);
}

/// How far into the reversed transition it starts, in 65535ths (written to
/// GAMEOBJECT_DYNAMIC's high half, +0x22): what is left of the one playing, 1 -
/// elapsed / length over the client's start and end. Those span the sequence's
/// length at its speed, its time counted from the start, so elapsed / length is
/// time / duration. None when that has no length (a speed of 0 starts and ends
/// it at once) or is past its end.
[[nodiscard]] inline std::optional<uint16_t> reversedStartProgress(float timeMs, float durationMs,
                                                                   float speed) {
    if (speed == 0.0f || !(durationMs > 0.0f) || timeMs < 0.0f) return std::nullopt;
    const float done = timeMs / durationMs;
    if (done > 1.0f) return std::nullopt;
    return static_cast<uint16_t>(std::lrint((1.0f - done) * 65535.0f));
}

/// The sequence time (ms) a transition starts at for a progress in 65535ths -
/// duration * progress / 65535, rounded.
[[nodiscard]] inline uint32_t progressStartTime(uint16_t progress, uint32_t durationMs) {
    return static_cast<uint32_t>(std::lrint(static_cast<float>(durationMs) *
                                            static_cast<float>(progress) * 1.5259022e-05f));
}

/// Entering a state takes a hold on the object that the client lets go as the
/// state ends - any state but Closed, Opened and Destroyed. One the server
/// takes away meanwhile is kept, marked as removed, until
/// the last hold goes.
[[nodiscard]] inline bool stateHoldsObject(uint8_t state) {
    return state != 1 && state != kStateOpened && state != 6;
}

/// Whether a window opening with `guid` makes it the interaction object. Most
/// windows always do; the trainer's and the stable's not while already open
/// with it (`openWith`), and the trainer's not for the player itself (`self`, 0
/// for any).
[[nodiscard]] inline bool windowSetsInteraction(uint64_t guid, uint64_t openWith, uint64_t self = 0) {
    if (guid == openWith) return false;
    return self == 0 || guid != self;
}

/// The windows that set the interaction object, in the order the client
/// asks them as it lets the object go: the first open with it closes.
///   Trade
///   Book
///   Gossip
///   Quest
///   Merchant
///   Taxi
///   Trainer
///   Bank
///   GuildBank
///   Registrar     (the guild's; the arena's comes after the stable - wowee
///                 keeps one for both)
///   Tabard
///   Mailbox
///   AuctionHouse
///   Stable
/// The battlemaster, which wowee does not open, is left out.
enum class Window : uint8_t {
    Trade, Book, Gossip, Quest, Merchant, Taxi, Trainer, Bank, GuildBank,
    Registrar, Tabard, Mailbox, AuctionHouse, Stable, Count
};
inline constexpr size_t kWindowCount = static_cast<size_t>(Window::Count);

/// As the client replaces `released`: the first window in its order open with
/// it (`openWith`, 0 for one not open), which closes. Not the window being
/// opened (`opening`): the client asks before that one takes its object, wowee
/// after.
[[nodiscard]] inline std::optional<Window> windowClosedWith(const std::array<uint64_t, kWindowCount>& openWith,
                                                            uint64_t released,
                                                            std::optional<Window> opening = std::nullopt) {
    if (released == 0) return std::nullopt;
    for (size_t i = 0; i < kWindowCount; ++i) {
        const auto window = static_cast<Window>(i);
        if (opening && *opening == window) continue;
        if (openWith[i] == released) return window;
    }
    return std::nullopt;
}

/// The windows UNIT_NPC_FLAGS opens, each with the flag that keeps it open, in
/// the order the client asks them: gossip 0x1, the quest giver's 0x2, the flight
/// master's 0x2000, the trainer's 0x10, the banker's 0x20000, the guild banker's
/// 0x00800000 and the postmaster's 0x04000000. The flight master comes before
/// the trainer here, where the letting-go order above has them the other way
/// round, and no other window is in it: a merchant, an auction house, a stable,
/// a registrar or a tabard vendor whose flag goes away keeps its window open.
inline constexpr std::pair<uint32_t, Window> kWindowKeptByNpcFlag[] = {
    {NPC_FLAG_GOSSIP,        Window::Gossip},
    {NPC_FLAG_QUESTGIVER,    Window::Quest},
    {NPC_FLAG_FLIGHT_MASTER, Window::Taxi},
    {NPC_FLAG_TRAINER,       Window::Trainer},
    {NPC_FLAG_BANKER,        Window::Bank},
    {NPC_FLAG_GUILD_BANKER,  Window::GuildBank},
    {NPC_FLAG_POSTMASTER,    Window::Mailbox},
};

/// On a unit whose UNIT_NPC_FLAGS went from `before` to `after`: every window
/// whose flag went away with the bit, and only one open with this very unit
/// (`with` - the same per-window guids as the list above, 0 for a window not
/// open, and `guid` 0 for a unit no window can be open with).
///
/// More than one can answer for one change, and the client closes everything
/// that matches rather than stopping at the first: a quest giver who stops being
/// a gossip as well loses the gossip frame and then the quest frame, in that
/// order.
///
/// Not the object's own refresh, which the client also runs whenever the quest giver's
/// or the flight master's bit changes either way: that redraws the unit, and the
/// marks over a quest giver come from the status query wowee already sends when
/// a unit becomes one (quest_status_requery).
[[nodiscard]] inline std::vector<Window> npcFlagWindowsLost(uint32_t before, uint32_t after,
                                                            uint64_t guid,
                                                            const std::array<uint64_t, kWindowCount>& with) {
    std::vector<Window> lost;
    if (guid == 0) return lost;
    for (const auto& [flag, window] : kWindowKeptByNpcFlag) {
        if ((before & flag) != 0 && (after & flag) == 0 && with[static_cast<size_t>(window)] == guid)
            lost.push_back(window);
    }
    return lost;
}

/// SMSG_TRADE_STATUS codes after which the trade manager forgets its partner
/// and who asked - the partner a trade window sets as the interaction object.
/// Not 1, 2, 4, 7, 9 or 22 and on.
[[nodiscard]] inline bool tradeStatusEndsTrade(uint32_t status) {
    switch (status) {
        case 0: case 3: case 5: case 6: case 8: case 10: case 11: case 12: case 13:
            return true;
        default:
            return status >= 14 && status <= 21;
    }
}

/// What the client does with a trade request (CMSG_INITIATE_TRADE).
enum class TradeInitiate : uint8_t {
    /// A partner is set: ERR_ALREADY_TRADING, nothing sent.
    AlreadyTrading,
    /// Within a second of the last request sent: nothing.
    TooSoon,
    /// Sent, and the next one allowed a second on.
    Send,
};

/// `partner` is the trade manager's partner; `resendAtMs` when the next
/// request may go (0 before the first), compared with `nowMs` as the client
/// compares its millisecond clock.
[[nodiscard]] inline TradeInitiate tradeInitiate(uint64_t partner, uint32_t nowMs, uint32_t resendAtMs) {
    if (partner != 0) return TradeInitiate::AlreadyTrading;
    if (resendAtMs != 0 && static_cast<int32_t>(nowMs - resendAtMs) < 0) return TradeInitiate::TooSoon;
    return TradeInitiate::Send;
}

} // namespace wowee::game::go_interaction
