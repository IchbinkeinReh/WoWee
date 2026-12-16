#pragma once

/// Which of a spell's two SpellVisuals the client shows: the second (Spell.dbc
/// +0x210) where it has one and violenceLevel is under 2, else the first
/// (+0x20c). Every visual the client takes for a spell - cast, missile, impact,
/// aura, dynamic object - comes through there.
///
/// violenceLevel ("Sets the violence level of the game") is kept: its number,
/// where that is below 0 or above the locale's limit, the limit - 2, but 1 for
/// koKR and zhCN. Its default is the limit. It is not spellEffectLevel ("Spell
/// Detail", default 9), which only scales a kit's falling models; 3.3.5a's
/// options panels expose neither.

#include <cstdint>
#include <cstdlib>
#include <string>

namespace wowee::game::spell_visual {

/// The locales' limit - all of this client's (enUS, deDE,...).
inline constexpr int kViolenceLevelLimit = 2;

/// The cvar's text as the level it keeps.
inline int violenceLevel(const std::string& text) {
    const int level = std::atoi(text.c_str());
    return level < 0 || level > kViolenceLevelLimit ? kViolenceLevelLimit : level;
}

/// The SpellVisual a spell shows.
constexpr uint32_t choose(uint32_t first, uint32_t second, int violenceLevel) {
    return violenceLevel < 2 && second != 0 ? second : first;
}

}  // namespace wowee::game::spell_visual
