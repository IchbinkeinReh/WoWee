#pragma once

// The client's own text-to-number reader, SStrToFloat (0x0076fb80): what
// EditBox:GetNumber (0x00976010) and the console's float arguments read with.
// Not strtod: no leading blanks, no '+', no hex, inf or nan; an optional '-',
// digits, a '.' and digits, then 'e'/'E' with an optional '+' and the client's
// integer reader (0x0076f0d0: an optional '-' and digits). Whatever follows is
// left unread, and text that starts with none of it reads as 0 (".5" is 0.5,
// "12abc" 12, "+5" and " 5" 0).
//
// The sums are the client's, in its order: the whole part gathered in an
// unsigned 32-bit run and folded into a double each time it passes
// 0x19999998, each fraction digit added on its own from the table of
// d * 10^-(k+1) (0x0076f970) for its first 20 places, the exponent's power
// by squaring. In doubles, as the x87 under the C runtime's 53-bit precision
// does them.

#include <cstdint>

namespace wowee::core {

namespace client_str_to_float_detail {

/// 0x0076f930 / the inline copies: base^e by squaring, 1 / that for e < 0.
inline double powBySquaring(double base, int32_t e) {
    uint32_t n = e < 0 ? static_cast<uint32_t>(-static_cast<int64_t>(e)) : static_cast<uint32_t>(e);
    double result = 1.0;
    while (true) {
        if (n & 1u) result *= base;
        n >>= 1;
        if (n == 0) break;
        base *= base;
    }
    return e < 0 ? 1.0 / result : result;
}

/// 0x0076f0d0: an optional '-', then digits, wrapping as an unsigned 32-bit sum.
inline int32_t clientStrToInt(const char* s) {
    if (!s) return 0;
    const bool negative = *s == '-';
    if (negative) ++s;
    uint32_t v = 0;
    while (static_cast<uint32_t>(static_cast<unsigned char>(*s)) - '0' < 10u) {
        v = v * 10u + static_cast<uint32_t>(*s - '0');
        ++s;
    }
    if (negative) v = 0u - v;
    return static_cast<int32_t>(v);
}

}  // namespace client_str_to_float_detail

inline double clientStrToFloat(const char* s) {
    using namespace client_str_to_float_detail;
    if (!s) return 0.0;
    const bool negative = *s == '-';
    if (negative) ++s;
    const auto digit = [](char c) {
        return static_cast<uint32_t>(static_cast<unsigned char>(c)) - static_cast<uint32_t>('0');
    };
    double value = 0.0;
    const char* p = s;
    uint32_t run = digit(*p);
    if (run < 10u) {
        const char* runStart = s;
        double high = 0.0;
        ++p;
        while (digit(*p) < 10u) {
            run = digit(*p) + run * 10u;
            ++p;
            if (run > 0x19999998u) {
                high = static_cast<double>(run) +
                       powBySquaring(10.0, static_cast<int32_t>(p - runStart)) * high;
                run = 0;
                runStart = p;
            }
        }
        value = high != 0.0
            ? static_cast<double>(run) + powBySquaring(10.0, static_cast<int32_t>(p - runStart)) * high
            : static_cast<double>(run);
    } else {
        p = s;
        value = 0.0;
    }
    if (*p == '.') {
        ++p;
        for (int place = 0; digit(*p) < 10u; ++place, ++p) {
            const double d = static_cast<double>(digit(*p));
            const double part = place < 20 ? powBySquaring(10.0, -(place + 1)) * d
                                           : d * powBySquaring(10.0, -(place + 1));
            value = part + value;
        }
    }
    if (*p == 'e' || *p == 'E') {
        const char* e = p + 1;
        if (*e == '+') ++e;
        value = powBySquaring(10.0, clientStrToInt(e)) * value;
    }
    return negative ? -value : value;
}

}  // namespace wowee::core
