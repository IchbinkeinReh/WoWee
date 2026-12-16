#pragma once

// The world's ambience, as the client picks it.
//
// The client keeps eleven sound slots (nine words each), each with
// a day and a night ambience sound - SoundEntries ids, -1 for none - among
// other things. Five of them carry ambience:
//   0 the place: AreaTable's or WMOAreaTable's SoundAmbience;
//   1 a world state's: WorldStateZoneSounds.dbc;
//   8 the weather: Weather.dbc's AmbienceID on SMSG_WEATHER;
//   9  under liquid: SoundEntries 4209, "Underwater", while the camera is in
//      any;
//  10 the screen effect: ScreenEffect.dbc's SoundAmbience.
// Every frame the highest slot with a sound for the time of day plays
// the weather's is passed over indoors. A slot
// filled from a SoundAmbience row takes the row's +4 by day and +8 by night
// a row that is not there leaves the slot empty.
//
// It plays on one channel pair, as a loop on the listener: a new sound rises
// over five seconds while the one before falls over five; one that comes as the
// camera enters or leaves liquid cuts both at once and starts at full. Nothing
// left to play stops what plays at once.
//
// The one other ambient sound is the liquid's, below.
//
// The client has nothing else: no birds or crickets of its own (they are in the
// SoundAmbience files), no bells (a capital's hourly bell is the server's
// SMSG_PLAY_SOUND - 0x19c2 and its kin appear nowhere in the client), and no
// SoundEmitters.dbc sounds - it loads that table and reads nothing from it.

#include <algorithm>
#include <array>
#include <climits>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <vector>

#include <glm/glm.hpp>
#include <glm/vector_relational.hpp>

namespace wowee::audio::zone_ambience {

inline constexpr int kSlotCount = 11;
inline constexpr int kSlotPlace = 0, kSlotWorldState = 1, kSlotWeather = 8, kSlotUnderwater = 9,
                     kSlotScreenEffect = 10;

/// (liquid != 0 & 0x1072) - 1.
inline constexpr int32_t kUnderwaterSound = 4209;

/// The rise and the fall of a change of sound.
inline constexpr float kCrossfadeSeconds = 5.0f;

/// A slot's day and night sound, -1 for none. 0 is a sound that plays
/// nothing: it holds the lower slots back all the same.
struct SlotSound {
    int32_t day = -1;
    int32_t night = -1;
    constexpr int32_t at(bool isDay) const { return isDay ? day : night; }
};
using Slots = std::array<SlotSound, kSlotCount>;

/// What plays: the slot and its sound.
struct Pick {
    int slot = 0;
    int32_t sound = -1;
    constexpr bool operator==(const Pick&) const = default;
};

/// From slot 10 down, the first with a sound for the time, passing over the
/// weather's (8) indoors. None when every slot is empty.
constexpr std::optional<Pick> pick(const Slots& slots, bool isDay, bool indoors) {
    for (int slot = kSlotCount - 1; slot >= 0; --slot) {
        const int32_t sound = slots[static_cast<size_t>(slot)].at(isDay);
        if (sound < 0 || (slot == kSlotWeather && indoors)) continue;
        return Pick{slot, sound};
    }
    return std::nullopt;
}

/// The SoundAmbience row of a place - the building group's WMOAreaTable row,
/// then the building's own (group -1), then, outside only, the area's AreaTable
/// row and its zone's. 0 for none. A row not there counts as 0. The place's
/// ZoneMusic and intro take the same chain (audio/zone_music.hpp).
constexpr uint32_t placeAmbience(uint32_t zone, uint32_t area, uint32_t buildingRow, uint32_t groupRow,
                                 bool indoors) {
    if (groupRow != 0) return groupRow;
    if (buildingRow != 0) return buildingRow;
    if (indoors) return 0;
    return area != 0 ? area : zone;
}

/// A WorldStateZoneSounds.dbc row: +0 the world state, +4 the value it wants,
/// +8 an AreaTable id, +0xc a WMOAreaTable id, +0x10 the ZoneIntroMusicTable
/// row, +0x14 the ZoneMusic row, +0x18 the SoundAmbience row.
struct WorldStateSound {
    uint32_t worldState = 0;
    uint32_t value = 0;
    uint32_t area = 0;
    uint32_t wmoArea = 0;
    uint32_t ambience = 0;
    uint32_t intro = 0;
    uint32_t music = 0;
    uint32_t reverb = 0;  // +0x1c, the SoundProviderPreferences row (slot 1)
    bool operator==(const WorldStateSound&) const = default;
};

/// Where the player is, as the ambience and the music ask: the zone and the
/// area its place name is from - the area 0 where it is a zone - and, linked to
/// a building's group, the group's and the building's own WMOAreaTable rows -
/// their ids, SoundAmbience, ZoneMusic and IntroSound, 0 for none - and whether
/// the group is inside.
struct Place {
    uint32_t zone = 0;
    uint32_t area = 0;
    uint32_t buildingRow = 0;
    uint32_t groupRow = 0;
    uint32_t buildingAmbience = 0;
    uint32_t groupAmbience = 0;
    uint32_t buildingMusic = 0;
    uint32_t groupMusic = 0;
    uint32_t buildingIntro = 0;
    uint32_t groupIntro = 0;
    // The reverb presets (SoundProviderPreferences rows, WMOAreaTable +0x10 and
    // underwater +0x14).
    uint32_t buildingReverb = 0;
    uint32_t groupReverb = 0;
    uint32_t buildingReverbUnderwater = 0;
    uint32_t groupReverbUnderwater = 0;
    bool indoors = false;
    constexpr bool operator==(const Place&) const = default;
};

/// The row whose world state has its value (0 for a state never
/// sent) and which names the place; its SoundAmbience goes to
/// slot 1, its ZoneMusic to the music's slot 1 and its intro to slot 6,
/// none emptying them.
///   Inside: a row for the building or the group, the group's ending it.
///   Outside with a building: the best of the group (first), the area, the
///     zone - the building's own row is not asked.
///   Outside: a row for the zone or the area, in order, the area's ending
///     it.
inline std::optional<WorldStateSound> worldStateRow(const std::vector<WorldStateSound>& rows, const Place& at,
                                                   const std::function<uint32_t(uint32_t)>& stateValue) {
    std::optional<WorldStateSound> found;
    const auto matches = [&](const WorldStateSound& r) { return stateValue(r.worldState) == r.value; };
    if (at.indoors) {
        for (const auto& r : rows) {
            const bool names = (at.buildingRow > 0 && r.wmoArea == at.buildingRow) ||
                               (at.groupRow > 0 && r.wmoArea == at.groupRow);
            if (!names || !matches(r)) continue;
            found = r;
            if (r.wmoArea == at.groupRow) return found;
        }
        return found;
    }
    if (at.buildingRow > 0 || at.groupRow > 0) {
        unsigned best = 4;
        for (const auto& r : rows) {
            unsigned rank = 4;
            if (at.zone > 0 && r.area == at.zone) rank = 3;
            if (at.area > 0 && r.area == at.area) rank = 2;
            if (at.groupRow > 0 && r.wmoArea == at.groupRow) rank = 0;
            if (rank >= best || !matches(r)) continue;
            found = r;
            best = rank;
            if (rank == 0) return found;
        }
        return found;
    }
    for (const auto& r : rows) {
        const bool names = (at.zone > 0 && r.area == at.zone) || (at.area > 0 && r.area == at.area);
        if (!names || !matches(r)) continue;
        found = r;
        if (r.area == at.area) return found;
    }
    return found;
}

/// The SoundAmbience of the client's row.
inline std::optional<uint32_t> worldStateAmbience(const std::vector<WorldStateSound>& rows, const Place& at,
                                                  const std::function<uint32_t(uint32_t)>& stateValue) {
    const auto row = worldStateRow(rows, at, stateValue);
    if (!row) return std::nullopt;
    return row->ambience;
}

// ---------------------------------------------------------------------------
// The liquid's sound (every frame).
//
// Not while the camera is in liquid: then nothing is asked and what plays goes
// on. Otherwise at most every half second, and only once the player has moved,
// the liquid about the player is asked for: from the building groups the portal
// walk meets, each LiquidType's nearest tile however far (searchBuildingLiquid),
// placed by adding the way to it in the building's space to the player's place,
// unturned; and from the ground, every liquid cell whose middle - its centre at
// half way between the liquid's lowest and highest - is within 60 yards. A liquid
// whose LiquidType has flag 0x80 is passed over with the player indoors. Of what
// is left, the cell nearest across the ground wins, and its LiquidType's SoundID
// plays there: a 3D loop rising over a second, at the sound's own volume and
// distances. While the same sound wins within 20 yards of where it plays it moves
// there; a different one, or one further off, fades the last out over a second
// and starts anew. With nothing found the sound wanted is none (sound 0), and
// what plays fades out.

inline constexpr float kLiquidQueryRadius = 60.0f;
inline constexpr float kLiquidRecheckSeconds = 0.5f;
inline constexpr float kLiquidFollowDistance = 20.0f;
inline constexpr float kLiquidFadeSeconds = 1.0f;
inline constexpr uint32_t kLiquidTypeQuietIndoors = 0x80;

/// One liquid cell as the query finds it: its LiquidType row and where.
struct LiquidCell {
    uint32_t liquidType = 0;
    glm::vec3 position{0.0f};
};

/// Every liquid cell within a radius of a point.
using LiquidQuery = std::function<std::vector<LiquidCell>(const glm::vec3&, float)>;

/// A building's group as the liquid's walk reads it: its box in the building's
/// space (MOGI +4), its flags (MOGP +0x30, none for a group not loaded), and
/// the groups past its portals (MOPR), 0xffff for none.
struct WalkGroup {
    glm::vec3 min{0.0f};
    glm::vec3 max{0.0f};
    uint32_t flags = 0;
    bool loaded = false;
    std::vector<uint32_t> past;
};
/// MOGP's flag for a group open to the sky.
inline constexpr uint32_t kGroupOpenToSky = 0x8;
/// How many portals deep the walk goes.
inline constexpr uint32_t kLiquidPortalDepth = 2;
/// The depth of a group open to the sky before one is met.
inline constexpr uint32_t kNoOpenDepth = 9999;

/// The walk from `group`, reached from `from`, `depth` portals in. A loaded
/// group whose box holds `local` - the player in the building's space - has its
/// liquid asked for (`ask(group)`), lowers `openDepth` to its depth where it is
/// open to the sky, and the walk goes on past its portals, not back through the
/// one it came by, to two deep. A group may be met more than once.
template <typename Ask>
void walkLiquidGroups(const std::vector<WalkGroup>& groups, uint32_t group, uint32_t from, uint32_t depth,
                      const glm::vec3& local, uint32_t& openDepth, Ask&& ask) {
    if (depth > kLiquidPortalDepth || group >= groups.size()) return;
    const WalkGroup& g = groups[group];
    if (!(glm::all(glm::lessThanEqual(g.min, local)) && glm::all(glm::lessThanEqual(local, g.max)))) return;
    if (!g.loaded) return;
    if ((g.flags & kGroupOpenToSky) != 0 && depth < openDepth) openDepth = depth;
    ask(group);
    for (const uint32_t next : g.past) {
        if (next == 0xffffu || next == from) continue;
        walkLiquidGroups(groups, next, group, depth + 1, local, openDepth, ask);
    }
}

/// The ground's liquid is asked for unless the player is linked to a building
/// and no group open to the sky was met within a portal of them.
constexpr bool groundLiquidAsked(bool linkedToBuilding, uint32_t openDepth) {
    return !linkedToBuilding || openDepth < 2;
}

/// A building group's liquid as its search reads it: the group's LiquidType
/// (+0x144), its tiles across and along (+0x11c, +0x120), its corner in the
/// building's space (+0x124, +0x128), each vertex's height ((tilesX + 1) per
/// row, +0x134) and each tile's flags (+0x138).
struct BuildingLiquid {
    uint32_t liquidType = 0;
    int tilesX = 0;
    int tilesY = 0;
    glm::vec2 corner{0.0f};
    std::span<const float> heights;
    std::span<const uint8_t> tileFlags;
};
/// What the search keeps: one entry per LiquidType, the way from the player to
/// the nearest tile's corner, in the building's space.
struct BuildingLiquidFound {
    uint32_t liquidType = 0;
    glm::vec3 offset{0.0f};
};
/// A building liquid's tile and its inverse.
inline constexpr float kBuildingLiquidTile = 4.1666665f;
inline constexpr float kBuildingLiquidTileInverse = 0.24f;
/// The discs' radii in tiles: to 10 by one, to 20 by two, to 60 by four - some
/// 250 yards.
inline constexpr std::array<float, 26> kBuildingLiquidRings{0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 12, 14,
                                                            16, 18, 20, 24, 28, 32, 36, 40, 44, 48, 52, 56, 60};

/// A building group's liquid about `local` - the player in the building's space
/// - into `found`, which every group asked for, and then the ground, add to. A
/// disc of tiles about the player's grows ring by ring until a ring keeps
/// something; each row's tiles are visited once. A tile with liquid (flags' low
/// nibble not 0xf) is kept for its LiquidType unless what the type has is no
/// further than the tile's height above the player and the ring's radius make -
/// the tile's own distance across the ground is not asked.
inline void searchBuildingLiquid(const BuildingLiquid& liquid, const glm::vec3& local,
                                 std::vector<BuildingLiquidFound>& found) {
    const int w = liquid.tilesX, h = liquid.tilesY;
    if (liquid.liquidType == 0 || w <= 0 || h <= 0) return;
    // The x87 keeps the differences unrounded for the tile and stores them as
    // floats for the offsets; the client truncates.
    const double dx = static_cast<double>(local.x) - static_cast<double>(liquid.corner.x);
    const double dy = static_cast<double>(local.y) - static_cast<double>(liquid.corner.y);
    const auto lx = static_cast<float>(dx), ly = static_cast<float>(dy);
    const int cx = static_cast<int>(dx * static_cast<double>(kBuildingLiquidTileInverse));
    const int cy = static_cast<int>(dy * static_cast<double>(kBuildingLiquidTileInverse));

    bool kept = false;     // +0x30
    float ringSq = 0.0f;   // +0x2c
    const auto tiles = [&](int x0, int x1, int y) {
        for (int x = x0; x <= x1; ++x) {
            const size_t t = static_cast<size_t>(w) * static_cast<size_t>(y) + static_cast<size_t>(x);
            if (t >= liquid.tileFlags.size() || (liquid.tileFlags[t] & 0xf) == 0xf) continue;
            const size_t v = static_cast<size_t>(w + 1) * static_cast<size_t>(y) + static_cast<size_t>(x);
            const float dz = (v < liquid.heights.size() ? liquid.heights[v] : 0.0f) - local.z;
            auto it = std::find_if(found.begin(), found.end(), [&](const BuildingLiquidFound& f) {
                return f.liquidType == liquid.liquidType;
            });
            if (it == found.end()) {
                found.push_back({});
                it = std::prev(found.end());
            } else if (glm::dot(it->offset, it->offset) <= dz * dz + ringSq) {
                continue;
            }
            it->liquidType = liquid.liquidType;
            it->offset = {static_cast<float>(x) * kBuildingLiquidTile - lx,
                          static_cast<float>(y) * kBuildingLiquidTile - ly, dz};
            kept = true;
        }
    };
    // Each row's visited span, none yet.
    std::vector<std::pair<int, int>> spans(static_cast<size_t>(h), {INT_MAX, INT_MIN});
    const auto row = [&](int x0, int x1, int y) {
        if (y < 0 || y >= h || x1 < 0 || x0 >= w) return;
        const int a = std::clamp(x0, 0, w - 1);
        const int b = std::clamp(x1, 0, w - 1);
        auto& span = spans[static_cast<size_t>(y)];
        int from = a;
        if (span.first <= span.second) {
            tiles(a, span.first - 1, y);
            from = span.second + 1;
        }
        tiles(from, b, y);
        span = {std::min(span.first, a), std::max(span.second, b)};
    };
    // The disc of radius r - 1 about (x, y), its rows by the midpoint circle; 0
    // is the tile, 1 the nine about it.
    const auto disc = [&](int x, int y, int r) {
        if (r == 0) {
            row(x, x, y);
            return;
        }
        if (r == 1) {
            row(x - 1, x + 1, y);
            row(x - 1, x + 1, y - 1);
            row(x - 1, x + 1, y + 1);
            return;
        }
        const int d = r - 1;
        row(x - d, x + d, y);
        int err = d, odd = 1, step = 1 - 2 * d, across = d, i = 0;
        do {
            ++i;
            err -= odd;
            odd += 2;
            if (err < 0) {
                --across;
                err -= step;
                step += 2;
            }
            row(x - across, x + across, y - i);
            row(x - across, x + across, y + i);
            row(x - i, x + i, y - across);
            row(x - i, x + i, y + across);
        } while (i <= across);
    };
    for (const float r : kBuildingLiquidRings) {
        if (kept) break;
        const double radius = static_cast<double>(kBuildingLiquidTile) * static_cast<double>(r);
        ringSq = static_cast<float>(radius * radius);
        disc(cx, cy, static_cast<int>(r));
    }
}

/// The cell whose sound plays: the nearest across the ground, the first of
/// equals.
inline std::optional<LiquidCell> nearestLiquid(const std::vector<LiquidCell>& cells, const glm::vec3& player) {
    std::optional<LiquidCell> best;
    float bestDist = 0.0f;
    for (const auto& c : cells) {
        const glm::vec2 d(c.position.x - player.x, c.position.y - player.y);
        const float dist = glm::dot(d, d);
        if (best && bestDist <= dist) continue;
        best = c;
        bestDist = dist;
    }
    return best;
}

/// What becomes of the playing liquid sound when a sound is wanted at a place.
/// Sound 0 is none.
enum class LiquidChange { Keep, Move, Restart };
constexpr LiquidChange liquidChange(int32_t playingSound, const glm::vec3& playingAt, int32_t wantedSound,
                                    const glm::vec3& wantedAt) {
    if (playingSound != wantedSound) return LiquidChange::Restart;
    if (playingAt == wantedAt) return LiquidChange::Keep;
    const glm::vec3 d = playingAt - wantedAt;
    return glm::dot(d, d) < kLiquidFollowDistance * kLiquidFollowDistance ? LiquidChange::Move
                                                                         : LiquidChange::Restart;
}

}  // namespace wowee::audio::zone_ambience
