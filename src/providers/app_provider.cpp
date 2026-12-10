#include "nexus/providers/app_provider.hpp"
#include "nexus/utils/fuzzy.hpp"
#include <ctime>

namespace nexus::providers {

namespace {

// "TerminalEmulator" -> "Terminal Emulator", so a multi-word query can match a Categories entry.
// Splits only where a lowercase letter meets a capital, so acronyms like "GTK" stay one word.
std::string split_camel_case(const std::string& category) {
    std::string words;
    char prev = '\0';
    for (const char c : category) {
        const bool upper = c >= 'A' && c <= 'Z';
        const bool prev_lower = prev >= 'a' && prev <= 'z';
        if (upper && prev_lower) {
            words += ' ';
        }
        words += c;
        prev = c;
    }
    return words;
}

// Local time of a Unix time in the process TZ.
std::tm local_time(std::int64_t unix_seconds) {
    const std::time_t t = static_cast<std::time_t>(unix_seconds);
    std::tm local{};
    localtime_r(&t, &local);
    return local;
}

}  // namespace

ApplicationProvider::ApplicationProvider(std::shared_ptr<index::AppIndexer> indexer,
                                         std::shared_ptr<index::Database> db, std::function<bool()> history_enabled,
                                         std::function<std::int64_t()> clock)
    : indexer_(std::move(indexer)), db_(std::move(db)), history_enabled_(std::move(history_enabled)),
      clock_(std::move(clock)) {}

utils::Status ApplicationProvider::on_executed(const core::SearchResult& result) {
    if (result.action_kind != core::ActionKind::Launch) return {};  // only real app launches count as usage
    if (db_ && db_->is_open() && (!history_enabled_ || history_enabled_())) {
        db_->record_usage(result.id, result.query);
        db_->record_query(result.query, result.id, "applications");
    }
    return {};
}

std::vector<core::SearchResult> ApplicationProvider::search(const core::Query& query,
                                                            const std::atomic<bool>& cancel_token) {
    std::vector<core::SearchResult> results;
    if (!indexer_ || !query.prefix().empty()) {
        return results;
    }

    const auto& search_term = query.normalized();
    if (search_term.empty()) {
        return results;
    }

    auto apps = indexer_->get_applications();

    for (const auto& app : *apps) {
        if (cancel_token.load()) {
            return {};
        }

        // Fuzzy match on Name
        auto name_match = utils::FuzzyMatcher::match(search_term, app.name);
        double best_score = name_match.matched ? name_match.score : 0.0;
        std::vector<size_t> matched_indices = name_match.matched_indices;

        // Also check GenericName
        if (!app.generic_name.empty()) {
            auto gen_match = utils::FuzzyMatcher::match(search_term, app.generic_name);
            if (gen_match.matched && (gen_match.score * 0.8) > best_score) {
                best_score = gen_match.score * 0.8;
            }
        }

        // Also check Keywords
        for (const auto& kw : app.keywords) {
            auto kw_match = utils::FuzzyMatcher::match(search_term, kw);
            if (kw_match.matched && (kw_match.score * 0.75) > best_score) {
                best_score = kw_match.score * 0.75;
            }
        }

        // Also check Categories: often the only field that says "WebBrowser" or "FileManager"
        for (const auto& category : app.categories) {
            auto cat_match = utils::FuzzyMatcher::match(search_term, split_camel_case(category));
            if (cat_match.matched && (cat_match.score * 0.7) > best_score) {
                best_score = cat_match.score * 0.7;
            }
        }

        // Also check Comment
        if (best_score == 0.0 && !app.comment.empty()) {
            auto comment_match = utils::FuzzyMatcher::match(search_term, app.comment);
            if (comment_match.matched) {
                best_score = comment_match.score * 0.5;
            }
        }

        if (best_score > 0.0) {
            core::SearchResult res;
            res.id = app.id;
            res.title = app.name;
            res.subtitle = !app.generic_name.empty() ? app.generic_name : app.comment;
            res.icon = app.icon;
            res.provider_id = id();
            res.score = best_score;
            res.matched_indices = std::move(matched_indices);
            res.execution_payload = app.exec;
            res.action_kind = core::ActionKind::Launch;
            res.terminal = app.terminal;
            res.query = query.text();

            res.metadata["desktop_file"] = app.desktop_file;
            results.push_back(std::move(res));
        }
    }

    // One usage query per search, and none when nothing matched. Counts only launches from similar queries.
    if (results.empty() || !db_ || !db_->is_open()) {
        return results;
    }

    const std::tm now_local = local_time(clock_());
    const auto usage_counts =
        db_->get_usage_counts(search_term, now_local.tm_hour, static_cast<int>(now_local.tm_gmtoff));
    for (auto& res : results) {
        const auto it = usage_counts.find(res.id);
        if (it != usage_counts.end() && it->second.count > 0) {
            res.usage_count = it->second.count;
            res.last_used = it->second.last_used;
            res.time_of_day_share = static_cast<double>(it->second.near_hour_count) / it->second.count;
        }
    }

    return results;
}

}  // namespace nexus::providers
