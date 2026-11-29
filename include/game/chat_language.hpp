#pragma once

// Speech in a language the listener does not know, as the reference client
// renders it (0x00505930, called from the chat handler 0x00509dd0).
//
// The realm sends what was said as it was said, with the language it was said
// in; the client is what turns "Well met, friend" into "Lon ash, nud" for a
// listener who does not speak Common. Each word is hashed (Storm's
// case-insensitive string hash, 0x0076f340); a listener whose comprehension
// (the language's skill, 300 for one the character speaks) is at or below the
// hash modulo 300 hears a LanguageWords.dbc word of the same byte length -
// picked by the same hash, taking the next shorter length where the language
// has none - written in the case pattern of the word it replaces. A run of
// anything between words collapses to one space. Links, colours and textures
// are stripped first (0x007e1680).

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace wowee::game::chat_language {

/// 0x0076f340 with its defaults: seed 0x7fed7fed, a-z folded to A-Z and '/'
/// to '\\'; never 0. Without `foldCase` (its second argument's bit 1, as
/// the aimed shot's stamp asks, 0x007fe520) the bytes are taken as they are.
uint32_t stringHash(std::string_view s, bool foldCase = true);

/// 0x007e1680: |c and its eight digits, |r, |H...|h link data, the brackets
/// of a link's shown text, |h and |T...|t textures go; any other |x stays.
std::string stripEscapes(std::string_view text);

/// The words a language has of exactly `length` bytes, in file order, or
/// null when it has none.
using WordsOfLength = std::function<const std::vector<std::string>*(uint32_t length)>;

/// What a listener with `comprehension` hears of `text` (0x00505930 as the
/// chat handler calls it: no <...> passthrough, separators collapsed). Above
/// 299 the text is untouched. `locale` is the client's locale index (0 enUS,
/// 1 koKR, 4 zhCN, 5 zhTW...): zhCN and zhTW cut a long word into pieces of
/// 2, 3, 4, 5, 2... characters, each heard as a word of its own, and koKR,
/// zhCN and zhTW copy the case byte by byte (0x004fb410).
/// `keepTags` (its sixth argument) copies a <...> met between words as it is,
/// '>' and all; `keepSeparators` (its seventh) copies what is between words
/// instead of one space. A book's page asks for both (0x00589e90).
std::string garble(std::string_view text, uint32_t comprehension, const WordsOfLength& words, int locale = 0,
                   bool keepTags = false, bool keepSeparators = false);

/// The language a game object's pages are written in (0x007102c0): the
/// template data field its type gives property 0x10 (0x00746190 over the
/// table at 0x00a36f34) - data1 of a TEXT (9), data8 of a GOOBER (10); 0 for
/// any other type.
inline uint32_t gameObjectPageLanguage(uint32_t goType, const uint32_t (&data)[24]) {
    if (goType == 9) return data[1];
    if (goType == 10) return data[8];
    return 0;
}

}  // namespace wowee::game::chat_language
