#pragma once

#include <cstdint>

namespace wowee {
namespace core {

/// UTF-16's surrogate pairs: a code point past the basic plane, less
/// kSupplementaryFirst, is ten bits after kHighSurrogateFirst and ten after
/// kLowSurrogateFirst. One spelling for the readers that turn UTF-8 into
/// the client's UTF-16 units (name rules, search folding).
inline constexpr uint32_t kSupplementaryFirst = 0x10000;
inline constexpr uint16_t kHighSurrogateFirst = 0xD800;
inline constexpr uint16_t kLowSurrogateFirst = 0xDC00;
inline constexpr uint16_t kLowSurrogateEnd = 0xE000;  ///< one past the last

}  // namespace core
}  // namespace wowee
