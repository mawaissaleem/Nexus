#include "nexus/providers/clipboard_provider.hpp"
#include "nexus/utils/fuzzy.hpp"
#include <algorithm>

namespace nexus::providers {

namespace {
constexpr const char* kClearId = "clip:clear";

// Entry text on one line, cut to at most max_bytes; the full text stays in the payload.
// Line breaks and tabs become single spaces, 1:1, so the title and the search filter see the same text.
std::string one_line(const std::string& s, std::size_t max_bytes) {
    std::size_t cut = std::min(s.size(), max_bytes);
    // Back off to a character start so the title never ends in half a UTF-8 character.
    // At most 3 steps: a longer run of continuation bytes is invalid text, not one character.
    auto is_continuation = [&s](std::size_t pos) { return (static_cast<unsigned char>(s[pos]) & 0xC0) == 0x80; };
    for (int back = 0; back < 3 && cut > 0 && cut < s.size() && is_continuation(cut); ++back) {
        --cut;
    }
    std::string t = s.substr(0, cut);
    std::replace_if(t.begin(), t.end(), [](char c) { return c == '\n' || c == '\r' || c == '\t'; }, ' ');
    return t;
}

constexpr std::size_t kTitleBytes = 200;
// Search looks at the first 1 MiB of an entry; a huge paste stays whole but is not scanned to the end.
constexpr std::size_t kSearchBytes = 1024 * 1024;
}  // namespace

ClipboardProvider::ClipboardProvider(std::size_t retention, std::function<bool()> recording_enabled)
    : retention_(std::max<std::size_t>(1, retention)), recording_enabled_(std::move(recording_enabled)) {}

void ClipboardProvider::add(const std::string& text, bool secret) {
    if (secret || text.empty() || (recording_enabled_ && !recording_enabled_())) return;
    std::lock_guard<std::mutex> lock(mutex_);
    auto same_text = [&text](const std::shared_ptr<const std::string>& e) { return *e == text; };
    if (auto it = std::find_if(entries_.begin(), entries_.end(), same_text); it != entries_.end()) entries_.erase(it);
    entries_.push_front(std::make_shared<const std::string>(text));
    if (entries_.size() > retention_) entries_.pop_back();
}

std::vector<core::SearchResult> ClipboardProvider::search(const core::Query& query,
                                                          const std::atomic<bool>& cancel_token) {
    std::vector<core::SearchResult> results;
    if (cancel_token.load() || query.prefix() != "clip ") return results;

    // Pointers only: a snapshot must not deep-copy huge entries on every keystroke.
    std::deque<std::shared_ptr<const std::string>> snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        snapshot = entries_;
    }

    if (query.text() == "clear") {
        core::SearchResult r;
        r.id = kClearId;
        r.title = "Clear clipboard history";
        r.subtitle = std::to_string(snapshot.size()) + " entries";
        r.icon = "edit-clear";
        r.provider_id = id();
        r.score = 1000.0;
        r.action_kind = core::ActionKind::Internal;
        results.push_back(std::move(r));
    }

    for (std::size_t i = 0; i < snapshot.size(); ++i) {
        if (cancel_token.load()) return {};
        // A hit past the title cut still counts, so match the flattened entry up to the search limit.
        const std::string& entry = *snapshot[i];
        const std::string flat = one_line(entry, kSearchBytes);
        if (!utils::FuzzyMatcher::match(query.text(), flat, false).matched) continue;
        core::SearchResult r;
        r.id = "clip:" + std::to_string(i);
        r.title = one_line(entry, kTitleBytes);
        r.subtitle = "Enter to copy";
        r.icon = "edit-paste";
        r.provider_id = id();
        r.score = 500.0 / (1.0 + static_cast<double>(i));  // newest first
        // Indices must point into the one-line title the user sees, not the raw entry.
        r.matched_indices = utils::FuzzyMatcher::match(query.text(), r.title).matched_indices;
        r.action_kind = core::ActionKind::Copy;
        r.execution_payload = entry;
        results.push_back(std::move(r));
    }
    return results;
}

utils::Status ClipboardProvider::on_executed(const core::SearchResult& result) {
    if (result.id != kClearId) return {};  // Copy results need nothing here
    clear();
    return {};
}

void ClipboardProvider::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
}

}  // namespace nexus::providers
