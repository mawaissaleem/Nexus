// ClipboardProvider: Qt-free in-memory history. Covers filter order, dedup, retention, clear, switch, secret skip.
#include "nexus/providers/clipboard_provider.hpp"
#include "check.hpp"
#include <atomic>
#include <cassert>
#include <iostream>
#include <vector>

using namespace nexus;
using providers::ClipboardProvider;

// Entries below contain an x only by habit; the bare "clip " (empty text) case is tested explicitly further down.
static std::vector<core::SearchResult> clip(ClipboardProvider& p, const std::string& text, bool cancel = false) {
    std::atomic<bool> c{cancel};
    return p.search(core::Query("clip " + text, "clip "), c);
}

int main() {
    // Newest first, fuzzy filter, Copy payload
    {
        ClipboardProvider p(50);
        p.add("xalpha one");
        p.add("xbeta two");
        p.add("xalpha three");
        auto all = clip(p, "x");
        assert(all.size() == 3);
        assert(all[0].execution_payload == "xalpha three" && all[2].execution_payload == "xalpha one");
        assert(all[0].score > all[1].score && all[1].score > all[2].score);
        assert(all[0].action_kind == core::ActionKind::Copy && all[0].provider_id == "clipboard");
        auto f = clip(p, "alph");
        assert(f.size() == 2 && f[0].execution_payload == "xalpha three");
        assert(clip(p, "zzzz").empty());
        // Bare "clip " (empty text) lists the whole history newest first
        auto bare = clip(p, "");
        assert(bare.size() == 3 && bare[0].execution_payload == "xalpha three" &&
               bare[2].execution_payload == "xalpha one");
        assert(clip(p, "x", true).empty());  // cancelled
        // Another prefix never reaches this provider's results
        std::atomic<bool> c{false};
        assert(p.search(core::Query("alpha", ""), c).empty());
    }
    // Consecutive duplicates collapse; copying an older entry back moves it to the front, no duplicate
    {
        ClipboardProvider p(50);
        p.add("xa");
        p.add("xa");
        assert(clip(p, "x").size() == 1);
        p.add("xb");
        p.add("xc");
        p.add("xa");  // what the clipboard signal does after Enter on an old entry
        auto r = clip(p, "x");
        assert(r.size() == 3 && r[0].execution_payload == "xa" && r[1].execution_payload == "xc");
    }
    // Retention drops the oldest
    {
        ClipboardProvider p(2);
        p.add("xone");
        p.add("xtwo");
        p.add("xthree");
        auto r = clip(p, "x");
        assert(r.size() == 2 && r[0].execution_payload == "xthree" && r[1].execution_payload == "xtwo");
    }
    // clip clear: Internal result, executing empties the list; ordinary queries show no clear result
    {
        ClipboardProvider p(50);
        p.add("xclearly kept");
        assert(clip(p, "clipp").empty() || clip(p, "clipp")[0].action_kind != core::ActionKind::Internal);
        auto r = clip(p, "clear");
        assert(r.size() == 2 && r[0].action_kind == core::ActionKind::Internal && r[0].provider_id == "clipboard");
        assert(p.on_executed(r[1]));  // a Copy result leaves the history alone
        assert(clip(p, "x").size() == 1);
        assert(p.on_executed(r[0]));
        assert(clip(p, "x").empty());
    }
    // History switch off records nothing; secret-flagged and empty text are skipped
    {
        bool on = false;
        ClipboardProvider p(50, [&on] { return on; });
        p.add("xhidden");
        assert(clip(p, "x").empty());
        on = true;
        p.add("xvisible");
        p.add("xhunter2", true);
        p.add("");
        auto r = clip(p, "x");
        assert(r.size() == 1 && r[0].execution_payload == "xvisible");
        on = false;  // turning it off keeps what is already there, like usage history
        assert(clip(p, "x").size() == 1);
    }
    // Multi-line entries show on one line, full text in the payload
    {
        ClipboardProvider p(5);
        p.add("xline1\nline2");
        auto r = clip(p, "x");
        assert(r[0].title == "xline1 line2" && r[0].execution_payload == "xline1\nline2");
    }
    // Non-ASCII multi-line entry: indices are characters of the one-line title, never past its end
    {
        ClipboardProvider p(5);
        p.add("héllo\nwörld");
        auto r = clip(p, "wör");
        assert(r.size() == 1 && r[0].title == "héllo wörld");
        const std::vector<size_t> want{6, 7, 8};
        assert(r[0].matched_indices == want);
        for (auto idx : r[0].matched_indices) assert(idx < 11);  // 11 characters in the title
    }
    // Match beyond the 200-byte title cut: result stays, but no index may point past the title
    {
        ClipboardProvider p(5);
        std::string zhe;
        for (int i = 0; i < 100; ++i) zhe += "ж";  // 100 characters, exactly 200 bytes
        p.add(zhe + "\nabc");
        auto r = clip(p, "abc");
        assert(r.size() == 1 && r[0].title == zhe);
        for (auto idx : r[0].matched_indices) assert(idx < 100);
    }
    // The 200-byte cut never splits a multi-byte character
    {
        ClipboardProvider p(5);
        std::string zhe;
        for (int i = 0; i < 100; ++i) zhe += "ж";
        p.add("a" + zhe);  // byte 200 is the second half of the last "ж"
        auto r = clip(p, "a");
        assert(r.size() == 1);
        CHECK_EQ(r[0].title, "a" + zhe.substr(0, 198));
    }
    // The filter sees the same single spaces the title shows
    {
        ClipboardProvider p(5);
        p.add("foo\nwar");
        p.add("tab\tsep");
        auto r = clip(p, "o w");
        CHECK_EQ(r.size(), 1u);
        CHECK_EQ(r[0].title, "foo war");
        CHECK_EQ(clip(p, "b s").size(), 1u);
    }
    // Invalid UTF-8 (a long run of continuation bytes) never collapses the title to nothing
    {
        ClipboardProvider p(5);
        p.add("a" + std::string(300, '\x80'));
        auto r = clip(p, "a");
        CHECK_EQ(r.size(), 1u);
        CHECK_EQ(r[0].title.size(), 200u - 3u);
    }
    // Only the first 1 MiB of an entry is searched; copy-back still returns the whole text
    {
        ClipboardProvider p(5);
        const std::string mib(1024 * 1024, 'q');
        p.add("early" + mib + mib);
        p.add(mib + mib + "late");
        auto early = clip(p, "early");
        CHECK_EQ(early.size(), 1u);
        CHECK_EQ(early[0].execution_payload.size(), 5 + 2 * mib.size());
        CHECK_EQ(clip(p, "late").size(), 0u);
    }
    std::cout << "All clipboard provider tests passed\n";
    return 0;
}
