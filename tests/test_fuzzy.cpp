#include "nexus/utils/fuzzy.hpp"
#include "check.hpp"
#include <atomic>
#include <cassert>
#include <cstdlib>
#include <iostream>
#include <new>
#include <utility>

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

    // Non-matching query and candidate, both longer than the small-string buffer, cost no heap allocation.
    // The first call may size a reused buffer, so it runs once before counting.
    {
        const std::string_view pattern = "XYZ123-unmatched-query";
        const std::string_view target = "Visual Studio Code Insiders";
        FuzzyMatcher::match(pattern, target);
        const size_t before = g_allocations.load();
        const auto res = FuzzyMatcher::match(pattern, target);
        assert(!res.matched);
        CHECK_EQ(g_allocations.load(), before);
    }

    std::cout << "All fuzzy matching tests passed successfully!\n";
    return 0;
}
