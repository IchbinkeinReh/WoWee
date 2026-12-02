#pragma once

/// The minimap's zoom levels as the client has them (Minimap.cpp).

#include <array>
#include <string>

namespace wowee::rendering::minimap_zoom {

/// Minimap:GetZoomLevels (0x007f3b60): six, 0 furthest out.
constexpr int kLevels = 6;

/// The minimapZoom and minimapInsideZoom cvars' default (registered with "3"
/// in CVar__RegisterAll; 0x00af4e4c and 0x00af4e50 start at 3 too).
constexpr int kDefaultLevel = 3;

/// The outdoor map's width at each level in chunks of 33.33 yards
/// (0x00a41e04): 14, 12, 10, 8, 6, 4.
constexpr std::array<int, kLevels> kOutdoorChunks = {14, 12, 10, 8, 6, 4};

/// The indoor map's radius in yards at each level (0x00a41e1c).
constexpr std::array<float, kLevels> kIndoorRadius = {150.0f, 120.0f, 90.0f, 60.0f, 40.0f, 25.0f};

/// 0x007f3ae0: what Minimap:SetZoom keeps. Taken unsigned, so anything past 4
/// - a negative level included - becomes 5.
/// The CVar the client keeps a level in (0x007f3ae0 sets it, 0x007f4f60's
/// area reads it back): one for indoors, one for outside, each "3" at first.
constexpr const char* cvarName(bool indoors) {
    return indoors ? "minimapInsideZoom" : "minimapZoom";
}

constexpr int clampLevel(int level) {
    return static_cast<unsigned>(level) > 4u ? 5 : level;
}

/// The levels were kept under names of WoWee's own (wowee_minimapzoom,
/// wowee_minimapinsidezoom) until they moved to the client's (T348). A config
/// from before still put the old names' levels on the maps, while GetCVar
/// answered the client's names' default "3" (V469: a config with 5 and 0 had
/// the inn's map at 5 and Razor Hill's at 0 under minimapZoom "3"). So a store
/// read back takes each old level under the client's name where that is not
/// set; the old names stay and are passed over from then on. `store` maps
/// lower-case names to values; `adopted(name, value)` is told each one taken.
template <class Store, class Adopted>
void adoptLegacyLevels(Store& store, Adopted&& adopted) {
    for (const char* name : {"minimapzoom", "minimapinsidezoom"}) {
        const auto legacy = store.find(std::string("wowee_") + name);
        if (legacy == store.end() || store.find(name) != store.end()) continue;
        const std::string value = legacy->second;
        store[name] = value;
        adopted(name, value);
    }
}

/// 0x007f3b90: how far the map reaches from the player, in yards, at a
/// level: half its width outdoors (233 yards at 0 down to 67 at 5), the
/// table's indoors.
constexpr float radius(int level, bool indoors = false) {
    const int i = clampLevel(level);
    return indoors ? kIndoorRadius[i] : static_cast<float>(kOutdoorChunks[i]) * 0.5f * 33.333332f;
}

/// The Minimap frame's level against the map's (T368). The levels live in
/// the engine, one outdoor and one indoor (0x00af4e4c, 0x00af4e50), and
/// GetZoom answers the one in use (0x007f3b40); a /reload makes only the
/// frame anew. Each world entry (login, other map, /reload) sets both from
/// the CVars and says MINIMAP_UPDATE_ZOOM once (0x007f6730; see
/// Application::takeMinimapZoomOnEntry) - the saved levels are not handed on
/// a frame later. Here the frame only follows the map: Minimap:SetZoom sets
/// the map's level in use itself (0x007f3ae0) and GetZoom reads it, so a
/// level the frame kept never moves the map (V458: Orgrimmar's outdoor map
/// was left at the indoor level the frame still held). The event is due only
/// when the map goes in or out (0x007f5ba0: DAT_00d39434 against this
/// frame's indoor state; kept across entries and reloads, so a frame made
/// anew says nothing of its own). True when MINIMAP_UPDATE_ZOOM is due.
struct FrameZoom {
    int& level;          ///< the frame's level (GetZoom)
    bool& indoors;       ///< which map that level is of
};
inline bool syncFrame(FrameZoom frame, bool& wasIndoors, bool mapIndoors, int mapLevel) {
    const bool due = mapIndoors != wasIndoors;
    wasIndoors = mapIndoors;
    frame.indoors = mapIndoors;
    frame.level = mapLevel;
    return due;
}

/// How long after the player's place is first known an entry's held indoor
/// state waits at most for the world around the player (Minimap::holdIndoors).
inline constexpr double kEntryHoldSeconds = 10.0;

/// Whether an entry's held indoor state may go now (V812 (a)). Not before the
/// player's place is known - nothing is asked of the world while it loads or
/// settles behind the loading screen - and then once the player stands linked
/// to a building's group or no terrain tile is left to come (a building that
/// would link the player comes with its tile), or kEntryHoldSeconds after the
/// place became known. `placeSince` keeps that moment, below 0 before it.
inline bool releaseEntryHold(bool placeKnown, bool linked, bool tilesPending, double now, double& placeSince) {
    if (!placeKnown) {
        placeSince = -1.0;
        return false;
    }
    if (placeSince < 0.0) placeSince = now;
    return linked || !tilesPending || now - placeSince >= kEntryHoldSeconds;
}

}  // namespace wowee::rendering::minimap_zoom
