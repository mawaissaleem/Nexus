#include "nexus/utils/fuzzy.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <iterator>
#include <numeric>
#include <string>

namespace nexus::utils {

namespace {

constexpr char32_t kInvalid = 0xFFFFFFFF;

struct Decoded {
    char32_t cp;
    size_t len;
};

// Strict UTF-8 decode of one character. Anything malformed (stray, truncated, overlong, surrogate, too big) is
// one kInvalid byte, so a partial sequence never reaches the comparisons.
Decoded decode(std::string_view s, size_t i) {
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
        return {kInvalid, 1};
    }
    if (i + len > s.size()) return {kInvalid, 1};

    for (size_t k = 1; k < len; ++k) {
        const auto cont = static_cast<unsigned char>(s[i + k]);
        if ((cont & 0xC0) != 0x80) return {kInvalid, 1};
        cp = (cp << 6) | (cont & 0x3Fu);
    }
    const bool surrogate = cp >= 0xD800 && cp <= 0xDFFF;
    if (cp < min_cp || cp > 0x10FFFF || surrogate) return {kInvalid, 1};
    return {cp, len};
}

// One lowercase rule per run: code points first..last, every `stride`-th one, map to c + delta.
struct FoldRange {
    char32_t first;
    char32_t last;
    int32_t delta;
    char32_t stride;
};

// glibc towlower for every 2-byte character (U+0080-U+07FF), minus İ (lowercases to ASCII) and Ⱥ Ⱦ (lowercase is
// 3 bytes), plus final sigma. Every target is a 2-byte lowercase letter, so folding keeps byte length.
// shortcut: 3-byte scripts (Georgian, Latin Extended Additional, fullwidth) compare exactly, add rows if needed.
constexpr FoldRange kFoldRanges[] = {
    // Latin-1 Supplement and Latin Extended-A
    {0xC0, 0xD6, 32, 1},
    {0xD8, 0xDE, 32, 1},
    {0x100, 0x12E, 1, 2},
    {0x132, 0x136, 1, 2},
    {0x139, 0x147, 1, 2},
    {0x14A, 0x176, 1, 2},
    {0x178, 0x178, -121, 1},  // Ÿ → ÿ
    {0x179, 0x17D, 1, 2},
    // Latin Extended-B: regular pairs plus capitals whose lowercase sits in the IPA block
    {0x181, 0x181, 210, 1},
    {0x182, 0x184, 1, 2},
    {0x186, 0x186, 206, 1},
    {0x187, 0x187, 1, 1},
    {0x189, 0x18A, 205, 1},
    {0x18B, 0x18B, 1, 1},
    {0x18E, 0x18E, 79, 1},
    {0x18F, 0x18F, 202, 1},
    {0x190, 0x190, 203, 1},
    {0x191, 0x191, 1, 1},
    {0x193, 0x193, 205, 1},
    {0x194, 0x194, 207, 1},
    {0x196, 0x196, 211, 1},
    {0x197, 0x197, 209, 1},
    {0x198, 0x198, 1, 1},
    {0x19C, 0x19C, 211, 1},
    {0x19D, 0x19D, 213, 1},
    {0x19F, 0x19F, 214, 1},
    {0x1A0, 0x1A4, 1, 2},
    {0x1A6, 0x1A6, 218, 1},
    {0x1A7, 0x1A7, 1, 1},
    {0x1A9, 0x1A9, 218, 1},
    {0x1AC, 0x1AC, 1, 1},
    {0x1AE, 0x1AE, 218, 1},
    {0x1AF, 0x1AF, 1, 1},
    {0x1B1, 0x1B2, 217, 1},
    {0x1B3, 0x1B5, 1, 2},
    {0x1B7, 0x1B7, 219, 1},
    {0x1B8, 0x1B8, 1, 1},
    {0x1BC, 0x1BC, 1, 1},
    {0x1C4, 0x1C4, 2, 1},  // Ǆ → ǆ; the next row folds titlecase ǅ → ǆ
    {0x1C5, 0x1C5, 1, 1},
    {0x1C7, 0x1C7, 2, 1},
    {0x1C8, 0x1C8, 1, 1},
    {0x1CA, 0x1CA, 2, 1},
    {0x1CB, 0x1DB, 1, 2},
    {0x1DE, 0x1EE, 1, 2},
    {0x1F1, 0x1F1, 2, 1},
    {0x1F2, 0x1F4, 1, 2},
    {0x1F6, 0x1F6, -97, 1},
    {0x1F7, 0x1F7, -56, 1},
    {0x1F8, 0x21E, 1, 2},
    {0x220, 0x220, -130, 1},
    {0x222, 0x232, 1, 2},
    {0x23B, 0x23B, 1, 1},
    {0x23D, 0x23D, -163, 1},
    {0x241, 0x241, 1, 1},
    {0x243, 0x243, -195, 1},
    {0x244, 0x244, 69, 1},
    {0x245, 0x245, 71, 1},
    {0x246, 0x24E, 1, 2},
    // Greek and Coptic
    {0x370, 0x372, 1, 2},
    {0x376, 0x376, 1, 1},
    {0x37F, 0x37F, 116, 1},  // Ϳ → ϳ
    {0x386, 0x386, 38, 1},   // Ά → ά
    {0x388, 0x38A, 37, 1},   // Έ Ή Ί → έ ή ί
    {0x38C, 0x38C, 64, 1},   // Ό → ό
    {0x38E, 0x38F, 63, 1},   // Ύ Ώ → ύ ώ
    {0x391, 0x3A1, 32, 1},
    {0x3A3, 0x3AB, 32, 1},
    {0x3C2, 0x3C2, 1, 1},  // final ς matches σ
    {0x3CF, 0x3CF, 8, 1},
    {0x3D8, 0x3EE, 1, 2},
    {0x3F4, 0x3F4, -60, 1},  // ϴ → θ
    {0x3F7, 0x3F7, 1, 1},
    {0x3F9, 0x3F9, -7, 1},  // Ϲ → ϲ
    {0x3FA, 0x3FA, 1, 1},
    {0x3FD, 0x3FF, -130, 1},  // Ͻ Ͼ Ͽ → ͻ ͼ ͽ
    // Cyrillic and Cyrillic Supplement
    {0x400, 0x40F, 80, 1},
    {0x410, 0x42F, 32, 1},
    {0x460, 0x480, 1, 2},
    {0x48A, 0x4BE, 1, 2},
    {0x4C0, 0x4C0, 15, 1},  // Ӏ → ӏ
    {0x4C1, 0x4CD, 1, 2},
    {0x4D0, 0x52E, 1, 2},
    // Armenian
    {0x531, 0x556, 48, 1},
};

// Every 1- and 2-byte character's folded form, expanded from the ranges at compile time so `fold` is one load.
constexpr std::array<char16_t, 0x800> make_fold_table() {
    std::array<char16_t, 0x800> table{};
    for (size_t c = 0; c < table.size(); ++c) table[c] = static_cast<char16_t>(c);
    for (char32_t c = 'A'; c <= 'Z'; ++c) table[c] = static_cast<char16_t>(c + 32);
    for (const FoldRange& range : kFoldRanges) {
        for (char32_t c = range.first; c <= range.last; c += range.stride) {
            table[c] = static_cast<char16_t>(c + static_cast<char32_t>(range.delta));
        }
    }
    return table;
}
constexpr auto kFoldTable = make_fold_table();

// Single place that decides how a character is case-folded.
char32_t fold(char32_t c) { return c < kFoldTable.size() ? kFoldTable[c] : c; }

bool fold_equal(char32_t a, char32_t b) { return a != kInvalid && fold(a) == fold(b); }

// Letters and digits. Non-ASCII counts from U+00C0 on, except × ÷, U+2000-U+2BFF (punctuation, arrows, maths,
// box drawing and other symbols) and the ideographic space.
bool is_word(char32_t c) {
    if (c < 0x80) return std::isalnum(static_cast<int>(c)) != 0;
    if (c == kInvalid || c < 0xC0) return false;
    if (c >= 0x2000 && c <= 0x2BFF) return false;

    constexpr char32_t kSeparators[] = {0xD7, 0xF7, 0x3000};
    return std::find(std::begin(kSeparators), std::end(kSeparators), c) == std::end(kSeparators);
}

// Final ς folds to σ but is a lowercase letter, so it must not look like a camelCase boundary.
bool is_upper(char32_t c) { return fold(c) != c && c != 0x3C2; }

bool is_lower(char32_t c) {
    if (c < 0x80) return c >= 'a' && c <= 'z';
    return is_word(c) && !is_upper(c);
}

// Bytes of `target` (from pos) that `sub` matches character by character, or npos.
size_t match_at(std::string_view target, size_t pos, std::string_view sub) {
    size_t sub_pos = 0;
    while (sub_pos < sub.size()) {
        if (pos >= target.size()) return std::string_view::npos;
        const Decoded t = decode(target, pos);
        const Decoded p = decode(sub, sub_pos);
        if (!fold_equal(t.cp, p.cp)) return std::string_view::npos;
        pos += t.len;
        sub_pos += p.len;
    }
    return pos;
}

// Reused across calls so a search over many candidates does not allocate per candidate.
void decode_all(std::string_view s, std::u32string& out) {
    out.clear();
    for (size_t i = 0; i < s.size();) {
        const Decoded d = decode(s, i);
        out.push_back(d.cp);
        i += d.len;
    }
}

bool acronym_hit(const std::u32string& pattern, const std::u32string& target) {
    if (pattern.empty() || target.empty()) return false;

    thread_local std::u32string acronym;
    acronym.clear();
    bool in_word = false;

    for (size_t i = 0; i < target.size(); ++i) {
        const char32_t c = target[i];
        const bool word_char = is_word(c);

        // Start of word: alphanumeric following non-alnum, or uppercase camelCase
        bool boundary = false;
        if (word_char) {
            if (!in_word) {
                boundary = true;
            } else if (is_upper(c) && i > 0 && is_lower(target[i - 1])) {
                boundary = true;
            }
        }
        if (boundary) acronym.push_back(c);

        in_word = word_char;
    }

    return std::search(acronym.begin(), acronym.end(), pattern.begin(), pattern.end(), fold_equal) != acronym.end();
}

}  // namespace

std::string FuzzyMatcher::to_lower(std::string_view s) {
    std::string result;
    result.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const Decoded d = decode(s, i);
        const char32_t folded = d.cp == kInvalid ? kInvalid : fold(d.cp);
        if (folded == d.cp) {
            // Unchanged characters and invalid bytes keep their original bytes.
            result.append(s.substr(i, d.len));
        } else if (folded < 0x80) {
            result.push_back(static_cast<char>(folded));
        } else {
            // Every folded character here is below U+0800: two bytes.
            result.push_back(static_cast<char>(0xC0 | (folded >> 6)));
            result.push_back(static_cast<char>(0x80 | (folded & 0x3F)));
        }
        i += d.len;
    }
    return result;
}

bool FuzzyMatcher::iequals(std::string_view a, std::string_view b) { return match_at(a, 0, b) == a.size(); }

bool FuzzyMatcher::istarts_with(std::string_view target, std::string_view prefix) {
    return match_at(target, 0, prefix) != std::string_view::npos;
}

bool FuzzyMatcher::icontains(std::string_view target, std::string_view sub) {
    if (sub.empty()) return true;
    if (sub.size() > target.size()) return false;

    for (size_t pos = 0; pos < target.size(); pos += decode(target, pos).len) {
        if (match_at(target, pos, sub) != std::string_view::npos) return true;
    }
    return false;
}

bool FuzzyMatcher::is_acronym_match(std::string_view pattern, std::string_view target) {
    thread_local std::u32string pattern_cps;
    thread_local std::u32string target_cps;
    decode_all(pattern, pattern_cps);
    decode_all(target, target_cps);
    return acronym_hit(pattern_cps, target_cps);
}

FuzzyMatchResult FuzzyMatcher::match(std::string_view pattern, std::string_view target, bool want_indices) {
    FuzzyMatchResult res;
    if (pattern.empty()) {
        res.matched = true;
        res.score = 0.0;
        return res;
    }

    // Folding keeps every character's byte length, so a longer pattern can never match.
    if (target.empty() || pattern.size() > target.size()) {
        res.matched = false;
        return res;
    }

    // Work on code points: indices, gaps and length ratios count characters, never bytes.
    thread_local std::u32string pat;
    thread_local std::u32string tgt;
    decode_all(pattern, pat);
    decode_all(target, tgt);
    if (pat.size() > tgt.size()) {
        res.matched = false;
        return res;
    }

    // 1. Exact Match
    if (pat.size() == tgt.size() && std::equal(pat.begin(), pat.end(), tgt.begin(), fold_equal)) {
        res.matched = true;
        res.score = 1000.0;
        if (want_indices) {
            res.matched_indices.resize(pat.size());
            std::iota(res.matched_indices.begin(), res.matched_indices.end(), size_t{0});
        }
        return res;
    }

    // 2. Prefix Match
    if (std::equal(pat.begin(), pat.end(), tgt.begin(), fold_equal)) {
        res.matched = true;
        double ratio = static_cast<double>(pat.size()) / static_cast<double>(tgt.size());
        res.score = 600.0 + (150.0 * ratio);
        if (want_indices) {
            res.matched_indices.resize(pat.size());
            std::iota(res.matched_indices.begin(), res.matched_indices.end(), size_t{0});
        }
        return res;
    }

    // 3. Acronym Match (e.g., 'vsc' -> 'Visual Studio Code')
    bool has_acronym = acronym_hit(pat, tgt);

    // 4. Substring Match check
    const auto substr_it = std::search(tgt.begin(), tgt.end(), pat.begin(), pat.end(), fold_equal);
    if (substr_it != tgt.end()) {
        const auto substr_pos = static_cast<size_t>(substr_it - tgt.begin());
        res.matched = true;
        double score = 400.0;
        // Word boundary bonus for substring
        if (substr_pos == 0 || !is_word(tgt[substr_pos - 1])) {
            score += 100.0;
        }
        double ratio = static_cast<double>(pat.size()) / static_cast<double>(tgt.size());
        res.score = score + (50.0 * ratio);
        if (want_indices) {
            res.matched_indices.resize(pat.size());
            std::iota(res.matched_indices.begin(), res.matched_indices.end(), substr_pos);
        }
        if (has_acronym) res.score += 50.0;
        return res;
    }

    // 5. Fuzzy character scan
    size_t pattern_idx = 0;
    size_t last_matched_target_idx = 0;
    bool prev_matched = false;
    double score = 0.0;

    for (size_t target_idx = 0; target_idx < tgt.size() && pattern_idx < pat.size(); ++target_idx) {
        if (fold_equal(pat[pattern_idx], tgt[target_idx])) {
            if (want_indices) res.matched_indices.push_back(target_idx);

            // Base point for char match
            score += 10.0;

            // Check word boundary
            bool is_boundary = (target_idx == 0) || !is_word(tgt[target_idx - 1]) ||
                               (is_upper(tgt[target_idx]) && is_lower(tgt[target_idx - 1]));
            if (is_boundary) {
                score += 35.0;
            }

            // Consecutive match bonus
            if (prev_matched && (target_idx == last_matched_target_idx + 1)) {
                score += 25.0;
            } else if (pattern_idx > 0) {
                // Gap penalty
                size_t gap = target_idx - last_matched_target_idx - 1;
                score -= std::min(static_cast<double>(gap) * 1.5, 20.0);
            }

            prev_matched = true;
            last_matched_target_idx = target_idx;
            ++pattern_idx;
        } else {
            prev_matched = false;
        }
    }

    if (pattern_idx == pat.size()) {
        res.matched = true;
        if (has_acronym) {
            score += 100.0;
        }
        // Normalize length ratio penalty
        double length_ratio = static_cast<double>(pat.size()) / static_cast<double>(tgt.size());
        res.score = std::max(1.0, score + (50.0 * length_ratio));
        return res;
    }

    // If not all matched but acronym matches
    if (has_acronym) {
        res.matched = true;
        res.score = 150.0;
        return res;
    }

    res.matched = false;
    res.score = 0.0;
    res.matched_indices.clear();
    return res;
}

}  // namespace nexus::utils
