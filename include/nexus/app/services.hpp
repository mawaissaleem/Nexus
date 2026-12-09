#pragma once

#include "nexus/core/alias_manager.hpp"
#include "nexus/core/config_manager.hpp"
#include "nexus/core/search_engine.hpp"
#include "nexus/index/app_indexer.hpp"
#include "nexus/index/database.hpp"
#include "nexus/index/file_indexer.hpp"
#include "nexus/index/file_watcher.hpp"
#include "nexus/providers/clipboard_provider.hpp"
#include "nexus/providers/plugin_loader.hpp"
#include "nexus/providers/plugin_provider.hpp"
#include <atomic>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace nexus::app {

// The database, indexers and search engine, shared by the CLI search commands and the GUI.
// Built only when a command needs them: `alias` and `dir` never get here.
struct Services {
    std::shared_ptr<index::Database> db;
    std::shared_ptr<index::AppIndexer> app_indexer;
    std::shared_ptr<index::FileIndexer> file_indexer;
    std::shared_ptr<core::SearchEngine> engine;
    std::shared_ptr<providers::ClipboardProvider> clipboard;  // also in `engine`; the GUI feeds it via add()
    std::vector<std::shared_ptr<providers::PluginProvider>>
        plugins;  // also registered in `engine`; nothing spawned until a search
};

// `config` and `aliases` must outlive the returned services (providers hold references).
// Plugins are discovered in `plugin_dirs` (default: the XDG plugin directories, user dir first).
[[nodiscard]] Services
make_services(core::ConfigManager& config, core::AliasManager& aliases,
              const std::vector<std::filesystem::path>& plugin_dirs = providers::plugin_search_dirs());

// Asks every plugin to exit and waits one shared `grace` for them, then kills the rest. Call it explicitly on
// teardown (not from a destructor); safe to call twice.
void shutdown_services(Services& s, std::chrono::milliseconds grace = std::chrono::milliseconds(500));

// What the GUI tells the user once at start: a config or aliases file it could not use, or a database that fell
// back to memory, then `shortcut_hint` if given. One per line, each problem naming the file; empty when there is
// nothing to say. One text for all, because a second tray balloon replaces the first.
[[nodiscard]] std::string startup_problems(const core::ConfigManager& config, const core::AliasManager& aliases,
                                           const index::Database& db, const std::string& shortcut_hint = "");

// Entries indexed per provider; empty when that provider is switched off and was not scanned.
struct IndexCounts {
    std::optional<size_t> apps;
    std::optional<size_t> files;
};

// One full index build for the providers that are switched on. A switched-off provider is not scanned and its
// watcher is stopped (rows already in the database stay); a switched-on one is watched again. Run it on one
// thread at a time: it starts and stops the watchers.
IndexCounts rebuild_indexes(Services& s, index::FileWatcher& file_watcher, const core::ConfigManager& config,
                            const index::FileIndexOptions& options, const std::atomic<bool>& cancel);

// True for the providers whose index and watcher `rebuild_indexes` manages.
[[nodiscard]] bool is_indexed_provider(const std::string& provider_id);

// What the file indexer needs, read on the calling thread so worker threads never race the Settings dialog.
[[nodiscard]] index::FileIndexOptions file_index_options(const core::ConfigManager& config);

}  // namespace nexus::app
