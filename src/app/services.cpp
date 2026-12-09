#include "nexus/app/services.hpp"
#include "nexus/providers/alias_provider.hpp"
#include "nexus/providers/app_provider.hpp"
#include "nexus/providers/calc_provider.hpp"
#include "nexus/providers/clipboard_provider.hpp"
#include "nexus/providers/file_provider.hpp"
#include "nexus/providers/shell_provider.hpp"
#include "nexus/providers/url_provider.hpp"
#include "nexus/providers/unit_provider.hpp"
#include "nexus/providers/plugin_loader.hpp"
#include "nexus/utils/logger.hpp"
#include <algorithm>
#include <set>

namespace nexus::app {

Services make_services(core::ConfigManager& config, core::AliasManager& aliases,
                       const std::vector<std::filesystem::path>& plugin_dirs) {
    Services s;
    s.db = std::make_shared<index::Database>();
    const utils::Status opened = s.db->open();
    if (!opened) {
        NEXUS_LOG_WARN(opened.message() + ". Running without a database.");
    }
    s.app_indexer = std::make_shared<index::AppIndexer>(s.db);
    // A switched-off app provider must not scan .desktop files; switching it on rebuilds the index.
    if (config.is_provider_enabled("applications")) s.app_indexer->initialize();
    s.file_indexer = std::make_shared<index::FileIndexer>(s.db);

    s.engine = std::make_shared<core::SearchEngine>();
    s.engine->register_provider(std::make_shared<providers::AliasProvider>(aliases));
    s.engine->register_provider(std::make_shared<providers::ApplicationProvider>(
        s.app_indexer, s.db, [&config] { return config.is_history_enabled(); }));
    s.engine->register_provider(std::make_shared<providers::FileProvider>(s.db));
    s.engine->register_provider(std::make_shared<providers::CalculatorProvider>());
    s.engine->register_provider(std::make_shared<providers::UrlProvider>());
    s.engine->register_provider(std::make_shared<providers::UnitProvider>());
    s.engine->register_provider(std::make_shared<providers::ShellProvider>());
    s.clipboard = std::make_shared<providers::ClipboardProvider>(
        static_cast<std::size_t>(config.get_clipboard_retention()), [&config] { return config.is_history_enabled(); });
    s.engine->register_provider(s.clipboard);

    // Built-in ids, plus the names the Settings UI uses, can never be taken by a plugin.
    std::set<std::string> reserved{"settings", "aliases"};
    for (const auto& p : s.engine->providers()) reserved.insert(p->id());
    for (auto& manifest : providers::discover_plugins(plugin_dirs, reserved)) {
        auto plugin = std::make_shared<providers::PluginProvider>(std::move(manifest));
        s.plugins.push_back(plugin);
        s.engine->register_provider(plugin);
    }

    // Providers switched off in Settings are skipped per search, so the toggle needs no restart.
    s.engine->set_provider_filter([&config](const std::string& id) { return config.is_provider_enabled(id); });
    return s;
}

void shutdown_services(Services& s, std::chrono::milliseconds grace) {
    for (auto& p : s.plugins) p->request_shutdown();
    const auto until = std::chrono::steady_clock::now() + grace;
    for (auto& p : s.plugins) {
        p->finish_shutdown(std::max(std::chrono::milliseconds(0), std::chrono::duration_cast<std::chrono::milliseconds>(
                                                                      until - std::chrono::steady_clock::now())));
    }
}

IndexCounts rebuild_indexes(Services& s, index::FileWatcher& file_watcher, const core::ConfigManager& config,
                            const index::FileIndexOptions& options, const std::atomic<bool>& cancel) {
    IndexCounts counts;
    if (config.is_provider_enabled("applications")) {
        // Watch first, scan second: an app installed mid-scan is caught by one or the other.
        s.app_indexer->start_watching();
        counts.apps = s.app_indexer->rebuild_index();
    } else {
        s.app_indexer->stop_watching();
    }
    if (config.is_provider_enabled("files")) {
        file_watcher.arm(options, cancel);
        counts.files = s.file_indexer->rebuild(options, cancel);
        file_watcher.resume();
    } else {
        file_watcher.stop();
    }
    return counts;
}

bool is_indexed_provider(const std::string& provider_id) {
    return provider_id == "applications" || provider_id == "files";
}

std::string startup_problems(const core::ConfigManager& config, const core::AliasManager& aliases,
                             const index::Database& db, const std::string& shortcut_hint) {
    std::vector<std::string> lines;
    if (!config.load_status()) lines.push_back(config.load_status().message());
    if (!aliases.load_status()) lines.push_back(aliases.load_status().message());
    const utils::Status persisted = db.persistence();
    if (!db.is_open()) {
        lines.push_back("Nexus can't open its database (" + db.open_error().message() + "); history is not saved");
    } else if (!persisted) {
        lines.push_back(persisted.message() + "; history is not saved until Nexus can use it");
    }
    if (!shortcut_hint.empty()) lines.push_back(shortcut_hint);

    std::string text;
    for (const auto& line : lines) {
        if (!text.empty()) text += '\n';
        text += line;
    }
    return text;
}

index::FileIndexOptions file_index_options(const core::ConfigManager& config) {
    return index::FileIndexOptions{config.get_search_directories(), config.get_file_exclusions()};
}

}  // namespace nexus::app
