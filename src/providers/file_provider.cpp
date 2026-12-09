#include "nexus/providers/file_provider.hpp"
#include "nexus/core/executor.hpp"
#include "nexus/utils/fuzzy.hpp"
#include "nexus/utils/logger.hpp"
#include <filesystem>
#include <algorithm>
#include <string_view>
#include <vector>

namespace nexus::providers {

namespace {

// How many file hits reach the ranking engine; far above the visible count so the engine picks the order.
constexpr size_t kRetrievalLimit = 100;

std::string get_icon_for_path(const std::filesystem::path& p, bool is_dir) {
    if (is_dir) return "folder";

    std::string ext = p.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    struct IconGroup {
        const char* icon;
        std::vector<std::string_view> extensions;
    };
    static const std::vector<IconGroup> groups = {
        {"application-pdf", {".pdf"}},
        {"image-x-generic", {".png", ".jpg", ".jpeg", ".svg", ".webp"}},
        {"video-x-generic", {".mp4", ".mkv", ".avi", ".webm"}},
        {"audio-x-generic", {".mp3", ".wav", ".flac", ".ogg"}},
        {"package-x-generic", {".zip", ".tar", ".gz", ".xz", ".7z"}},
        {"text-x-script", {".cpp", ".hpp", ".c", ".h", ".py", ".rs", ".js", ".ts", ".html"}},
    };
    for (const auto& group : groups) {
        if (std::find(group.extensions.begin(), group.extensions.end(), ext) != group.extensions.end()) {
            return group.icon;
        }
    }

    return "text-x-generic";
}

}  // namespace

FileProvider::FileProvider(std::shared_ptr<index::Database> db) : db_(std::move(db)) {}

std::vector<core::SearchResult> FileProvider::search(const core::Query& query, const std::atomic<bool>& cancel_token) {
    std::vector<core::SearchResult> results;

    if (query.prefix() != "file " || !db_) {
        return results;
    }

    const std::string term = query.text();
    if (term.size() < 2) {
        return results;
    }

    struct Scored {
        double score;
        index::FileEntry entry;
    };
    std::vector<Scored> scored;

    for (auto& entry : db_->find_files(term)) {
        if (cancel_token.load()) return {};
        auto match = utils::FuzzyMatcher::match(term, entry.name, false);
        if (!match.matched) continue;

        // Search roots outrank everything; directories get a small boost over plain files.
        double boost = 300.0;
        if (entry.is_dir) boost += 40.0;
        if (entry.is_root) boost = 400.0;
        scored.push_back({match.score + boost, std::move(entry)});
    }

    // Relevance cut, not ranking: keep the strongest matches unsorted; the ranking engine orders them.
    if (scored.size() > kRetrievalLimit) {
        const auto cut = scored.begin() + static_cast<std::ptrdiff_t>(kRetrievalLimit);
        std::nth_element(scored.begin(), cut, scored.end(), [](const Scored& a, const Scored& b) {
            if (a.score != b.score) return a.score > b.score;
            return a.entry.path < b.entry.path;
        });
        scored.erase(cut, scored.end());
    }

    for (auto& [score, entry] : scored) {
        const std::filesystem::path path(entry.path);
        core::SearchResult res;
        res.id = (entry.is_dir ? "dir:" : "file:") + entry.path;
        res.title = entry.name;
        res.subtitle = entry.is_root ? entry.path : path.parent_path().string();
        res.icon = get_icon_for_path(path, entry.is_dir);
        res.provider_id = id();
        res.score = score;
        // Indices were skipped while scoring every candidate; compute them only for the kept ones.
        res.matched_indices = utils::FuzzyMatcher::match(term, entry.name).matched_indices;
        res.execution_payload = entry.path;
        res.action_kind = core::ActionKind::Open;
        results.push_back(std::move(res));
    }

    return results;
}

}  // namespace nexus::providers
