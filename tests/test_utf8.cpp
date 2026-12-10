// Code points are counted the way the fuzzy matcher counts them, so match indices fit the decoded title.
#include "nexus/utils/utf8.hpp"
#include "check.hpp"
#include <cassert>

using nexus::utils::utf8_code_points;

int main() {
    assert(utf8_code_points("") == U"");
    assert(utf8_code_points("xyz") == U"xyz");
    assert(utf8_code_points("\xC3\xBCx") == U"üx");
    assert(utf8_code_points("\xF0\x9F\x98\x80x") == U"\U0001F600x");

    // Every malformed byte is its own U+FFFD: truncated, stray continuation, surrogate, overlong, too big.
    assert(utf8_code_points("\xE2\x82x") == U"\uFFFD\uFFFDx");
    assert(utf8_code_points("\x80x") == U"\uFFFDx");
    assert(utf8_code_points("\xED\xA0\x80") == U"\uFFFD\uFFFD\uFFFD");
    assert(utf8_code_points("\xC0\x80") == U"\uFFFD\uFFFD");
    assert(utf8_code_points("\xF4\x90\x80\x80") == U"\uFFFD\uFFFD\uFFFD\uFFFD");
    assert(utf8_code_points("x\xF0\x9F\x98") == U"x\uFFFD\uFFFD\uFFFD");
    CHECK_EQ(utf8_code_points("\xFF\xFE").size(), size_t{2});
    return 0;
}
