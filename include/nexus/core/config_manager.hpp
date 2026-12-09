#pragma once

#include "nexus/utils/status.hpp"
#include "nexus/utils/theme.hpp"
#include <string>
#include <vector>
#include <mutex>
#include <filesystem>

namespace nexus::core {

class ConfigManager {
public:
    // Loads `config_path` (defaults if missing). Production passes resolve_config_path(); tests pass a temp file.
    explicit ConfigManager(const std::string& config_path);
    static std::string resolve_config_path();

    // Each Status says why it failed (missing or unwritable file, bad directory, ...). Every setter keeps the old
    // value when the save fails.
    utils::Status load(const std::string& custom_path = "");
    utils::Status save();
    // Why the constructor could not use its file (malformed or unreadable); ok when it loaded or does not exist yet.
    [[nodiscard]] const utils::Status& load_status() const noexcept { return load_status_; }

    std::vector<std::string> get_search_directories() const;
    // On success `resolved` gets the folder as stored or removed, which can differ from `path` (`~`, `..`, symlinks).
    utils::Status add_search_directory(const std::string& path, std::string* resolved = nullptr);
    utils::Status remove_search_directory(const std::string& path, std::string* resolved = nullptr);

    // Names (not paths) the file indexer skips. Edited by hand in config.json ("file_exclusions").
    std::vector<std::string> get_file_exclusions() const;
    static std::vector<std::string> default_file_exclusions();
    // Replaces the list (entries that are not bare names, and duplicates, are dropped) and saves.
    utils::Status set_file_exclusions(const std::vector<std::string>& names);

    // "result_count": how many results the launcher shows. Default 7, clamped to [min, max].
    static constexpr int kMinResultCount = 1;
    static constexpr int kMaxResultCount = 15;
    static constexpr int kDefaultResultCount = 7;
    int get_result_count() const;
    utils::Status set_result_count(int count);

    // "clipboard_retention": entries clipboard history keeps (default 50, clamped). Edited in config.json only.
    static constexpr int kMinClipboardRetention = 1;
    static constexpr int kMaxClipboardRetention = 1000;
    static constexpr int kDefaultClipboardRetention = 50;
    int get_clipboard_retention() const;

    // "disabled_providers": ids of providers switched off (default none). Unknown ids are kept.
    bool is_provider_enabled(const std::string& provider_id) const;
    utils::Status set_provider_enabled(const std::string& provider_id, bool enabled);

    bool is_ctrl_np_navigation_enabled() const;
    utils::Status set_ctrl_np_navigation_enabled(bool enabled);

    // Usage and query history recording (default on). Turning it off does not delete existing history.
    bool is_history_enabled() const;
    utils::Status set_history_enabled(bool enabled);

    // "theme" in config.json: dark (default), light or system. Unknown values fall back to dark.
    utils::ThemeMode get_theme() const;
    utils::Status set_theme(utils::ThemeMode mode);

    std::string get_shortcut() const;
    // Fails (and changes nothing) if `shortcut` does not parse.
    utils::Status set_shortcut(const std::string& shortcut);

    std::string get_config_path() const { return config_file_path_; }

private:
    void set_defaults();
    // Sets `field` and saves; when the save fails, puts the old value back and returns why.
    template <typename T> utils::Status set_and_save(T& field, T value);

    mutable std::mutex mutex_;
    std::string config_file_path_;
    utils::Status load_status_;
    std::vector<std::string> search_directories_;
    std::vector<std::string> file_exclusions_;
    int result_count_{kDefaultResultCount};
    int clipboard_retention_{kDefaultClipboardRetention};
    std::vector<std::string> disabled_providers_;
    bool enable_ctrl_np_navigation_{true};
    bool history_enabled_{true};
    utils::ThemeMode theme_{utils::ThemeMode::Dark};
    std::string shortcut_{"Alt+Space"};
};

}  // namespace nexus::core
