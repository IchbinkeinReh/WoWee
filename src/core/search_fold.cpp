// The profession window's search folding, as the 3.3.5a client has it.
#include "core/search_fold.hpp"
#include "core/utf16.hpp"

#include <array>

namespace wowee {
namespace core {

namespace {

constexpr size_t kUnits = 0x200;

// UTF-8 to UTF-16 units, at most kUnits; an ill-formed byte is taken as
// Latin-1, as a lenient reader would.
std::array<uint16_t, kUnits> toUnits(std::string_view s) {
    std::array<uint16_t, kUnits> out{};
    size_t n = 0;
    for (size_t i = 0; i < s.size() && n < kUnits;) {
        const auto b = static_cast<unsigned char>(s[i]);
        uint32_t cp = b;
        size_t len = 1;
        if (b >= 0xF0 && i + 3 < s.size()) {
            cp = ((b & 0x07u) << 18) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 12) |
                 ((static_cast<unsigned char>(s[i + 2]) & 0x3Fu) << 6) | (static_cast<unsigned char>(s[i + 3]) & 0x3Fu);
            len = 4;
        } else if (b >= 0xE0 && i + 2 < s.size()) {
            cp = ((b & 0x0Fu) << 12) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
                 (static_cast<unsigned char>(s[i + 2]) & 0x3Fu);
            len = 3;
        } else if (b >= 0xC0 && i + 1 < s.size()) {
            cp = ((b & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu);
            len = 2;
        }
        i += len;
        if (cp >= kSupplementaryFirst) {
            cp -= kSupplementaryFirst;
            out[n++] = static_cast<uint16_t>(kHighSurrogateFirst + (cp >> 10));
            if (n < kUnits) out[n++] = static_cast<uint16_t>(kLowSurrogateFirst + (cp & 0x3FF));
        } else {
            out[n++] = static_cast<uint16_t>(cp);
        }
    }
    return out;
}

std::string fromUnits(const std::array<uint16_t, kUnits>& u) {
    std::string out;
    for (size_t i = 0; i < kUnits && u[i] != 0; ++i) {
        uint32_t cp = u[i];
        if (cp >= kHighSurrogateFirst && cp < kLowSurrogateFirst && i + 1 < kUnits &&
            u[i + 1] >= kLowSurrogateFirst && u[i + 1] < kLowSurrogateEnd) {
            cp = kSupplementaryFirst + ((cp - kHighSurrogateFirst) << 10) + (u[i + 1] - kLowSurrogateFirst);
            ++i;
        }
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < kSupplementaryFirst) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }
    return out;
}

}  // namespace

uint16_t searchLowerUnit(uint16_t c) {
    if (c >= 0x41 && c <= 0x5A) return static_cast<uint16_t>(c + 0x20);
    if (c >= 0xC0 && c <= 0xDE) return static_cast<uint16_t>(c + 0x20);
    if (c == 0x152) return 0x153;
    if (c >= 0x410 && c <= 0x42F) return static_cast<uint16_t>(c + 0x20);
    if (c == 0x401) return 0x451;
    return c;
}

std::string searchFold(std::string_view utf8, int localeIndex) {
    std::array<uint16_t, kUnits> in = toUnits(utf8);
    std::array<uint16_t, kUnits> out{};
    switch (localeIndex) {
        case 1:
        case 4:
        case 5:
            // Left as typed, the case too.
            return fromUnits(in);
        case 2: {
            // French. The output runs ahead of the input after an æ or œ, and
            // æ is looked for at the output's place in the input, as the
            // client does: an æ after an earlier æ or œ is missed.
            size_t o = 0;
            for (size_t i = 0; o < kUnits; ++i, ++o) {
                const uint16_t c = i < kUnits ? searchLowerUnit(in[i]) : 0;
                if (i < kUnits) in[i] = c;
                const auto put = [&](uint16_t v) { if (o < kUnits) out[o] = v; };
                if (c == 0xE0 || c == 0xE2 || c == 0xE4) {
                    put('a');
                } else if (in[o] == 0xE6) {
                    put('a');
                    ++o;
                    put('e');
                } else if (c == 0xE7) {
                    put('c');
                } else if (c >= 0xE8 && c <= 0xEB) {
                    put('e');
                } else if (c == 0xEE || c == 0xEF) {
                    put('i');
                } else if (c >= 0xF2 && c <= 0xF6 && c != 0xF5) {
                    put('o');
                } else if (c == 0x153) {
                    put('o');
                    ++o;
                    put('e');
                } else if (c >= 0xF9 && c <= 0xFC) {
                    put('u');
                } else {
                    put(c);
                }
            }
            return fromUnits(out);
        }
        case 3: {
            size_t o = 0;
            for (size_t i = 0; o < kUnits; ++i, ++o) {
                const uint16_t c = i < kUnits ? searchLowerUnit(in[i]) : 0;
                if (c == 0xDF) {
                    out[o] = 's';
                    if (++o < kUnits) out[o] = 's';
                } else {
                    out[o] = c;
                }
            }
            return fromUnits(out);
        }
        case 6:
        case 7:
            for (size_t i = 0; i < kUnits; ++i) {
                const uint16_t c = searchLowerUnit(in[i]);
                out[i] = c == 0xE1 ? 'a' : c == 0xE9 ? 'e' : c == 0xED ? 'i' : c == 0xF3 ? 'o'
                       : (c == 0xFA || c == 0xFC) ? 'u' : c == 0xF1 ? 'n' : c;
            }
            return fromUnits(out);
        case 8:
            for (size_t i = 0; i < kUnits; ++i) {
                const uint16_t c = searchLowerUnit(in[i]);
                out[i] = c == 0x451 ? 0x435 : c;
            }
            return fromUnits(out);
        default:
            for (size_t i = 0; i < kUnits; ++i) out[i] = searchLowerUnit(in[i]);
            return fromUnits(out);
    }
}

}  // namespace core
}  // namespace wowee
