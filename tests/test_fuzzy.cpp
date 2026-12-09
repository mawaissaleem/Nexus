#include "nexus/utils/fuzzy.hpp"
#include "check.hpp"
#include <atomic>
#include <cassert>
#include <clocale>
#include <cwctype>
#include <cstdlib>
#include <iostream>
#include <new>
#include <set>
#include <string>
#include <utility>
#include <vector>

// Sanitizer runtimes define their own operator new/delete, so replacing them here breaks linking.
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
#define NEXUS_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer) || __has_feature(memory_sanitizer)
#define NEXUS_SANITIZED 1
#endif
#endif

#ifndef NEXUS_SANITIZED
// Counts every heap allocation so a test can assert that a code path makes none.
static std::atomic<size_t> g_allocations{0};

void* operator new(size_t size) {
    ++g_allocations;
    void* p = std::malloc(size);
    if (!p) throw std::bad_alloc();
    return p;
}

void operator delete(void* p) noexcept { std::free(p); }

void operator delete(void* p, size_t) noexcept { std::free(p); }
#endif

int main() {
    using nexus::utils::FuzzyMatcher;

    // Test 1: Exact match
    {
        auto res = FuzzyMatcher::match("firefox", "firefox");
        assert(res.matched);
        assert(res.score >= 1000.0);
    }

    // Test 2: Case insensitivity
    {
        auto res = FuzzyMatcher::match("Firefox", "firefox");
        assert(res.matched);
        assert(res.score >= 1000.0);
    }

    // Test 3: Prefix match
    {
        auto res = FuzzyMatcher::match("fire", "Firefox");
        assert(res.matched);
        assert(res.score >= 600.0);
    }

    // Test 4: Acronym match (vsc -> Visual Studio Code)
    {
        assert(FuzzyMatcher::is_acronym_match("vsc", "Visual Studio Code"));
        auto res = FuzzyMatcher::match("vsc", "Visual Studio Code");
        assert(res.matched);
        assert(res.score > 0.0);
    }

    // Test 5: Substring match
    {
        auto res = FuzzyMatcher::match("studio", "Visual Studio Code");
        assert(res.matched);
        assert(res.score >= 400.0);
    }

    // Test 6: Fuzzy match
    {
        auto res = FuzzyMatcher::match("vscd", "Visual Studio Code");
        assert(res.matched);
    }

    // Test 7: Non-match
    {
        auto res = FuzzyMatcher::match("xyz123", "Visual Studio Code");
        assert(!res.matched);
    }

    // Test 8: Empty pattern
    {
        auto res = FuzzyMatcher::match("", "Any target");
        assert(res.matched);
    }

    // Mixed case gives the same score and indices as lower case (match compares case-insensitively in place)
    {
        const auto lower = FuzzyMatcher::match("vsc", "visual studio code");
        const auto mixed = FuzzyMatcher::match("VsC", "Visual Studio Code");
        assert(lower.matched && mixed.matched);
        CHECK_EQ(lower.score, mixed.score);
        assert(lower.matched_indices == mixed.matched_indices);
    }

    // want_indices=false keeps the score and match flag but returns no positions, on every match path
    for (const char* pattern : {"report", "rep", "port", "rpt"}) {
        const auto with = FuzzyMatcher::match(pattern, "report_final.txt");
        const auto without = FuzzyMatcher::match(pattern, "report_final.txt", false);
        assert(with.matched && without.matched);
        CHECK_EQ(with.score, without.score);
        assert(!with.matched_indices.empty());
        assert(without.matched_indices.empty());
    }

    // Mixed-case substring and prefix hits score and highlight like lower case
    const std::pair<const char*, const char*> case_pairs[] = {{"port", "PORT"}, {"rep", "Rep"}};
    for (const auto& [lower_pattern, mixed_pattern] : case_pairs) {
        const auto lower = FuzzyMatcher::match(lower_pattern, "report_final.txt");
        const auto mixed = FuzzyMatcher::match(mixed_pattern, "Report_Final.txt");
        assert(lower.matched && mixed.matched);
        CHECK_EQ(lower.score, mixed.score);
        assert(lower.matched_indices == mixed.matched_indices);
    }

    // Unicode case folding: Latin-1, Greek (incl. final sigma and accents), Cyrillic, mixed with ASCII
    {
        assert(FuzzyMatcher::match("über", "Über").score >= 1000.0);
        assert(FuzzyMatcher::match("Über", "über").score >= 1000.0);
        assert(FuzzyMatcher::match("ελλάδα", "Ελλάδα").score >= 1000.0);
        assert(FuzzyMatcher::match("ΕΛΛΆΔΑ", "ελλάδα").score >= 1000.0);
        assert(FuzzyMatcher::match("σ", "ς").matched);
        assert(FuzzyMatcher::match("привет", "Привет").score >= 1000.0);
        assert(FuzzyMatcher::match("ёж", "Ёж").score >= 1000.0);
        assert(FuzzyMatcher::match("ž", "Ž").matched);
        assert(FuzzyMatcher::iequals("ÀÉÎ", "àéî"));
        assert(FuzzyMatcher::istarts_with("Привет мир", "ПРИВЕТ"));
        assert(FuzzyMatcher::icontains("Grüße Über", "ÜBER"));
        CHECK_EQ(FuzzyMatcher::to_lower("ÜBER Привет ΕΛΛΆΔΑ Ž"), std::string("über привет ελλάδα ž"));
        // Multiplication sign is not a capital letter and does not fold.
        assert(!FuzzyMatcher::match("÷", "×").matched);
        // Mixed ASCII / UTF-8 title: substring hit, indices count characters
        const auto res = FuzzyMatcher::match("über", "Café Über Alles");
        assert(res.matched);
        assert((res.matched_indices == std::vector<size_t>{5, 6, 7, 8}));
        // Length-based score terms count characters: same shape, same score as the ASCII twin
        CHECK_EQ(FuzzyMatcher::match("при", "Привет").score, FuzzyMatcher::match("pri", "Privet").score);
        CHECK_EQ(FuzzyMatcher::match("пвт", "Привет").score, FuzzyMatcher::match("pvt", "Privet").score);
    }

    // Indices of a fuzzy hit in multi-byte text are character positions, never byte offsets
    {
        const auto res = FuzzyMatcher::match("пвт", "Привет");
        assert(res.matched);
        assert((res.matched_indices == std::vector<size_t>{0, 3, 5}));
    }

    // Letters outside Russian and modern Greek fold too: Ukrainian, Kazakh, Mongolian, Romanian, archaic Greek
    {
        assert(FuzzyMatcher::match("ґанок", "Ґанок").score >= 1000.0);
        assert(FuzzyMatcher::match("өглөө", "Өглөө").score >= 1000.0);
        assert(FuzzyMatcher::match("қазақ", "Қазақ").score >= 1000.0);
        assert(FuzzyMatcher::match("ӂ", "Ӂ").matched);
        assert(FuzzyMatcher::match("ștefan", "Ștefan").score >= 1000.0);
        assert(FuzzyMatcher::match("ͷ", "Ͷ").matched);
    }

    // Final sigma is a lowercase letter, not a camelCase boundary: scores like its Latin twin
    {
        assert(!FuzzyMatcher::is_acronym_match("εσ", "Ελλάδες"));
        assert(!FuzzyMatcher::is_acronym_match("ex", "Elladex"));
        CHECK_EQ(FuzzyMatcher::match("ελς", "Ελλάδες").score, FuzzyMatcher::match("elx", "Elladex").score);
    }

    // Folding agrees with the C library's lowercase mapping for every 2-byte character, except the few that would
    // change length or turn into ASCII; it never changes byte length, is idempotent and never yields ASCII.
    {
        const auto utf8 = [](char32_t cp) {
            std::string out;
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            return out;
        };
        const std::string saved_locale = std::setlocale(LC_ALL, nullptr);
        const bool have_utf8_locale = std::setlocale(LC_ALL, "C.UTF-8") != nullptr;
        const std::set<char32_t> not_like_libc = {0x130, 0x23A, 0x23E, 0x3C2};
        for (char32_t cp = 0x80; cp < 0x800; ++cp) {
            const std::string original = utf8(cp);
            const std::string lowered = FuzzyMatcher::to_lower(original);
            assert(lowered.size() == original.size());
            assert(static_cast<unsigned char>(lowered[0]) >= 0x80);
            CHECK_EQ(FuzzyMatcher::to_lower(lowered), lowered);
            if (have_utf8_locale && !not_like_libc.contains(cp)) {
                const auto expected = static_cast<char32_t>(std::towlower(static_cast<wint_t>(cp)));
                CHECK_EQ(lowered, utf8(expected));
            }
        }
        std::setlocale(LC_ALL, saved_locale.c_str());
    }

    // Invalid UTF-8 never crashes and never matches a partial sequence
    {
        // Lead byte of 'ü' (C3 BC) alone must not match inside 'Ü' (C3 9C)
        assert(!FuzzyMatcher::match("\xC3", "\xC3\x9C").matched);
        assert(!FuzzyMatcher::match("\x9C", "\xC3\x9C").matched);
        assert(!FuzzyMatcher::icontains("\xC3\x9C", "\x9C"));
        assert(!FuzzyMatcher::match("\xFF\xFE", "\xFF\xFE").matched);
        // Truncated, overlong and surrogate sequences are plain invalid bytes
        for (const char* bad : {"ab\xE2\x82", "\xC0\x80", "\xED\xA0\x80", "\xF4\x90\x80\x80", "\x80\x80"}) {
            assert(!FuzzyMatcher::match("x\xE2", bad).matched);
            FuzzyMatcher::match("ab", bad);
            FuzzyMatcher::is_acronym_match("ab", bad);
            CHECK_EQ(FuzzyMatcher::to_lower(bad), std::string(bad));
        }
        // Valid text next to a bad byte still matches
        assert(FuzzyMatcher::match("über", "x\xFF Über").matched);
    }

    // Non-matching query and candidate, both longer than the small-string buffer, cost no heap allocation.
    // The first call may size a reused buffer, so it runs once before counting.
    {
        const std::string_view pattern = "XYZ123-unmatched-query";
        const std::string_view target = "Visual Studio Code Insiders";
        FuzzyMatcher::match(pattern, target);
#ifndef NEXUS_SANITIZED
        const size_t before = g_allocations.load();
#endif
        const auto res = FuzzyMatcher::match(pattern, target);
        assert(!res.matched);
#ifndef NEXUS_SANITIZED
        CHECK_EQ(g_allocations.load(), before);
#endif
    }

    std::cout << "All fuzzy matching tests passed successfully!\n";
    return 0;
}
