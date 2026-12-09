#pragma once

// Another player kept out of sight until its first dress is on (T661).
//
// A player's model came in naked and its clothes a few frames later: the
// body was drawn as soon as it was made (EntitySpawner::spawnOnlinePlayer),
// its equipment went through a queue that decodes the textures off the main
// thread (processDeferredEquipmentQueue, two at a time), and an item the
// cache did not know yet was left off until its CMSG_ITEM_QUERY_SINGLE
// answer came back (emitOtherPlayerEquipment). One that teleported in next to
// the player stood there in its underwear first.
//
// The client draws a player dressed from its first frame: the visible-item
// fields (0x006de360) are read into the character component, its items
// layered onto the skin (0x004f2880) as the model is set up. Here the body
// waits, held back as a rider waits for its mount, until the dress made from
// its visible items is applied and no item of it is still being asked
// about; a player wearing nothing is shown at once, and none waits longer
// than kMaxWaitSeconds - an answer that never comes leaves it shown as it is.

namespace wowee {
namespace core {
namespace player_dress_wait {

/// The longest a player is held back for its clothes.
constexpr float kMaxWaitSeconds = 3.0f;

enum class Decision { Hold, Show, ShowTimedOut };

struct Input {
    bool wearsAnything = false;   ///< a visible-item field not zero
    bool itemsAsked = false;      ///< an item of it still being queried
    bool dressApplied = false;    ///< its dress has been put on the model
    float waitedSeconds = 0.0f;
};

constexpr Decision decide(const Input& in) {
    if (!in.wearsAnything) return Decision::Show;
    if (in.dressApplied && !in.itemsAsked) return Decision::Show;
    if (in.waitedSeconds >= kMaxWaitSeconds) return Decision::ShowTimedOut;
    return Decision::Hold;
}

constexpr bool shown(Decision d) { return d != Decision::Hold; }

}  // namespace player_dress_wait
}  // namespace core
}  // namespace wowee
