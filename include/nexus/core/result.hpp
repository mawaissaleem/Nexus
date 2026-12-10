#pragma once

#include <string>
#include <vector>
#include <unordered_map>
#include <cstddef>
#include <cstdint>

namespace nexus::core {

// What executing a result does. Plain data, so a result can be stored, replayed or sent across a process boundary.
enum class ActionKind {
    None,      // nothing to execute
    Launch,    // desktop Exec line in `execution_payload` (no shell); `terminal` runs it in a terminal
    Open,      // file or URL via the default handler
    Shell,     // run through the shell: only ShellProvider and `>` aliases may produce this
    Copy,      // text for the clipboard; the clipboard lives in the UI layer, so core does nothing
    Internal,  // handled by the provider with `provider_id` (ISearchProvider::on_executed)
};

struct SearchResult {
    std::string id;
    std::string title;
    std::string subtitle;
    std::string icon;
    std::string provider_id;
    double score{0.0};
    std::unordered_map<std::string, std::string> metadata;
    // Ranking signals: launches from a similar query and the newest one (Unix s); 0 = none.
    int usage_count{0};
    std::int64_t last_used{0};
    // Share (0-1) of those launches within 1 h of the current local hour of day.
    double time_of_day_share{0.0};
    // The title is the answer to the query (calculator), so it can never match the query text.
    bool direct_answer{false};
    std::vector<size_t> matched_indices;  // Character indices in title that matched

    ActionKind action_kind{ActionKind::None};
    std::string execution_payload;  // Exec line, shell command, path, URL or text; meaning set by action_kind
    bool terminal{false};           // Launch only
    bool confirm{false};  // UI asks yes/no before executing (destructive plugin actions, dangerous shell commands)
    std::string query;    // raw query that produced this result (usage history)
};

}  // namespace nexus::core
