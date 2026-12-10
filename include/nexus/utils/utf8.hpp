#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace nexus::utils {

// Marks a malformed byte; never equal to a real code point.
constexpr char32_t kInvalidUtf8 = 0xFFFFFFFF;

struct Utf8Char {
    char32_t cp;
    size_t len;
};

// Strict UTF-8 decode of the character at `i`. Anything malformed (stray, truncated, overlong, surrogate, too big)
// is one kInvalidUtf8 byte, so a partial sequence never reaches comparisons. Inline: the matcher's hot loop.
inline Utf8Char decode_utf8(std::string_view s, size_t i) {
    const auto lead = static_cast<unsigned char>(s[i]);
    if (lead < 0x80) return {lead, 1};

    size_t len = 0;
    char32_t cp = 0;
    char32_t min_cp = 0;
    if (lead >= 0xC2 && lead <= 0xDF) {
        len = 2;
        cp = lead & 0x1Fu;
        min_cp = 0x80;
    } else if (lead >= 0xE0 && lead <= 0xEF) {
        len = 3;
        cp = lead & 0x0Fu;
        min_cp = 0x800;
    } else if (lead >= 0xF0 && lead <= 0xF4) {
        len = 4;
        cp = lead & 0x07u;
        min_cp = 0x10000;
    } else {
        return {kInvalidUtf8, 1};
    }
    if (i + len > s.size()) return {kInvalidUtf8, 1};

    for (size_t k = 1; k < len; ++k) {
        const auto cont = static_cast<unsigned char>(s[i + k]);
        if ((cont & 0xC0) != 0x80) return {kInvalidUtf8, 1};
        cp = (cp << 6) | (cont & 0x3Fu);
    }
    const bool surrogate = cp >= 0xD800 && cp <= 0xDFFF;
    if (cp < min_cp || cp > 0x10FFFF || surrogate) return {kInvalidUtf8, 1};
    return {cp, len};
}

// Code points as the fuzzy matcher counts them, each malformed byte shown as U+FFFD, so match indices line up.
inline std::u32string utf8_code_points(std::string_view s) {
    std::u32string out;
    for (size_t i = 0; i < s.size();) {
        const Utf8Char c = decode_utf8(s, i);
        out.push_back(c.cp == kInvalidUtf8 ? U'\uFFFD' : c.cp);
        i += c.len;
    }
    return out;
}

}  // namespace nexus::utils
