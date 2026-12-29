#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace wowee {
namespace core {

/// One UTF-16 unit to lower case as the client's search does: A-Z, the
/// Latin-1 capitals 0xC0-0xDE (0xD7, the multiplication sign, included - it
/// becomes 0xF7), Œ (0x152), the Cyrillic capitals 0x410-0x42F and Ё (0x401).
/// Nothing else, ß (0xDF) included.
[[nodiscard]] uint16_t searchLowerUnit(uint16_t unit);

/// A text folded the way the profession window's search folds both the word
/// typed and every line it looks in, by the client's language as it numbers
/// them (game::chat_profanity::localeIndex):
///   enUS      lower case (searchLowerUnit)
///   koKR, zhCN, zhTW  as it is - not even lower case
///   frFR      lower case, à â ä -> a, æ -> ae, ç -> c, è-ë -> e, î ï -> i,
///             ò-ö but õ -> o, œ -> oe, ù-ü -> u
///   deDE      lower case, ß -> ss
///   esES, esMX lower case, á -> a, é -> e, í -> i, ó -> o, ú ü -> u, ñ -> n
///   ruRU      lower case, ё -> е
/// Only the first 512 UTF-16 units are folded and kept, as the client's
/// buffer holds; a longer text is cut there.
[[nodiscard]] std::string searchFold(std::string_view utf8, int localeIndex);

}  // namespace core
}  // namespace wowee
