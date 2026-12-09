#include "nexus/core/config_manager.hpp"
#include "nexus/utils/atomic_write.hpp"
#include "nexus/utils/logger.hpp"
#include "nexus/utils/json.hpp"
#include "nexus/utils/shortcut.hpp"
#include "nexus/utils/xdg.hpp"
#include <fstream>
#include <sstream>
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <charconv>
#include <utility>

namespace nexus::core {

namespace {

// Exclusions are bare entry names, never paths.
bool valid_exclusion(const std::string& name) {
    return !name.empty() && name.find_first_of("\"\\/") == std::string::npos;
}

// Symlinks, `..` and a trailing slash resolved; a folder that doesn't exist yet is kept, lexically cleaned.
std::string normalise_directory(const std::string& expanded) {
    std::error_code ec;
    std::string canonical = std::filesystem::weakly_canonical(expanded, ec).string();
    if (canonical.empty()) return expanded;
    // weakly_canonical keeps the slash after a part that doesn't exist.
    if (canonical.size() > 1 && canonical.back() == '/') canonical.pop_back();
    return canonical;
}

// A relative entry in the file means relative to home, never to the folder nexus happened to start in.
// Without a usable home it stays as written, so nothing gets pinned to a launch-dependent path.
std::string resolve_file_entry(const std::string& expanded) {
    if (std::filesystem::path(expanded).is_absolute()) return normalise_directory(expanded);
    const std::filesystem::path home = utils::home_dir();
    if (home.empty()) return expanded;
    return normalise_directory((home / expanded).string());
}

bool already_listed(const std::vector<std::string>& dirs, const std::string& dir) {
    return std::find(dirs.begin(), dirs.end(), dir) != dirs.end();
}

}  // namespace

ConfigManager::ConfigManager(const std::string& config_path) : config_file_path_(config_path) {
    set_defaults();
    std::error_code ec;
    // No file yet is the normal first start; any other failure means the user's settings are not in use.
    const bool missing = !std::filesystem::exists(config_path, ec) && !ec;
    utils::Status loaded = load();
    if (!missing) load_status_ = std::move(loaded);
}

template <typename T> utils::Status ConfigManager::set_and_save(T& field, T value) {
    std::unique_lock<std::mutex> lock(mutex_);
    T previous = std::exchange(field, std::move(value));
    lock.unlock();
    utils::Status saved = save();
    if (!saved) {
        lock.lock();
        field = std::move(previous);
    }
    return saved;
}

std::string ConfigManager::resolve_config_path() {
    const std::filesystem::path base = utils::xdg_user_dir("XDG_CONFIG_HOME", ".config");
    if (base.empty()) {
        NEXUS_LOG_WARN("No usable config directory (HOME and XDG_CONFIG_HOME unset or relative); "
                       "using default settings, settings not saved");
        return "";
    }

    const std::filesystem::path dir = base / "nexus";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        NEXUS_LOG_WARN("Cannot create " + dir.string() + ": " + ec.message() +
                       "; using default settings, settings not saved");
        return "";
    }

    return (dir / "config.json").string();
}

std::vector<std::string> ConfigManager::default_file_exclusions() {
    return {"node_modules", "build", "target", "__pycache__", "venv", ".venv", "CMakeFiles", "Testing", "dist", "out"};
}

void ConfigManager::set_defaults() {
    file_exclusions_ = default_file_exclusions();
    result_count_ = kDefaultResultCount;
    clipboard_retention_ = kDefaultClipboardRetention;
    disabled_providers_.clear();
    enable_ctrl_np_navigation_ = true;
    history_enabled_ = true;
    theme_ = utils::ThemeMode::Dark;
    shortcut_ = "Alt+Space";
    search_directories_.clear();

    const std::filesystem::path home_path = utils::home_dir();
    if (!home_path.empty()) {
        std::error_code ec;

        std::vector<std::string> standard_dirs = {(home_path / "Documents").string(),
                                                  (home_path / "Downloads").string(), (home_path / "Desktop").string(),
                                                  (home_path / "Projects").string()};

        for (const auto& d : standard_dirs) {
            if (std::filesystem::exists(d, ec) && std::filesystem::is_directory(d, ec)) {
                search_directories_.push_back(d);
            }
        }

        // Add home itself as fallback if list is empty
        if (search_directories_.empty()) {
            search_directories_.push_back(home_path.string());
        }
    }
}

utils::Status ConfigManager::load(const std::string& custom_path) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!custom_path.empty()) {
        config_file_path_ = custom_path;
    }

    set_defaults();  // keys missing from the file must not keep values from a previous load

    std::ifstream file(config_file_path_);
    if (!file.is_open()) {
        return utils::Status::from_errno("can't read " + config_file_path_, errno);
    }
    std::stringstream buf;
    buf << file.rdbuf();

    utils::JsonValue root;
    std::string error;
    if (!utils::parse_json(buf.str(), root, &error) || !root.is_object()) {
        const std::string backup = utils::preserve_malformed_file(config_file_path_, buf.str());
        const std::string reason = error.empty() ? "top level is not an object" : error;
        const std::string kept_at = backup.empty() ? "nowhere (backup failed)" : backup;
        NEXUS_LOG_ERROR("Malformed config " + config_file_path_ + ": " + reason +
                        "; using defaults, original kept at " + kept_at);
        return utils::Status::error("can't use " + config_file_path_ + ": " + reason +
                                    " (using defaults, the original is kept at " + kept_at + ")");
    }

    if (const auto* v = root.find("enable_ctrl_np_navigation"); v && v->is_bool()) {
        enable_ctrl_np_navigation_ = v->boolean;
    }
    if (const auto* v = root.find("history_enabled"); v && v->is_bool()) {
        history_enabled_ = v->boolean;
    }
    if (const auto* v = root.find("theme"); v && v->is_string()) {
        if (const auto mode = utils::parse_theme_mode(v->string)) theme_ = *mode;
    }
    if (const auto* v = root.find("global_shortcut"); v && v->is_string() && utils::parse_shortcut(v->string)) {
        shortcut_ = v->string;
    }
    if (const auto* v = root.find("file_exclusions"); v && v->is_array()) {  // an empty list means "exclude nothing"
        file_exclusions_.clear();
        for (const auto& item : v->array) {
            if (item.is_string() && valid_exclusion(item.string)) file_exclusions_.push_back(item.string);
        }
    }
    if (const auto* v = root.find("result_count"); v && v->type == utils::JsonValue::Type::Number) {
        int n = 0;
        const auto& t = v->string;  // raw number text; "7.5" or "1e1" are not integers -> default
        const auto r = std::from_chars(t.data(), t.data() + t.size(), n);
        if (r.ec == std::errc() && r.ptr == t.data() + t.size()) {
            result_count_ = std::clamp(n, kMinResultCount, kMaxResultCount);
        } else if (r.ec == std::errc::result_out_of_range && !t.empty()) {
            result_count_ = t[0] == '-' ? kMinResultCount : kMaxResultCount;
        }
    }
    if (const auto* v = root.find("clipboard_retention"); v && v->type == utils::JsonValue::Type::Number) {
        int n = 0;
        const auto& t = v->string;  // raw number text, as for result_count
        const auto r = std::from_chars(t.data(), t.data() + t.size(), n);
        if (r.ec == std::errc() && r.ptr == t.data() + t.size()) {
            clipboard_retention_ = std::clamp(n, kMinClipboardRetention, kMaxClipboardRetention);
        } else if (r.ec == std::errc::result_out_of_range && !t.empty()) {
            clipboard_retention_ = t[0] == '-' ? kMinClipboardRetention : kMaxClipboardRetention;
        }
    }
    if (const auto* v = root.find("disabled_providers"); v && v->is_array()) {
        for (const auto& item : v->array) {
            if (item.is_string() && !item.string.empty()) disabled_providers_.push_back(item.string);
        }
    }
    if (const auto* v = root.find("search_directories"); v && v->is_array()) {
        std::vector<std::string> dirs;
        for (const auto& item : v->array) {
            if (!item.is_string() || item.string.empty()) continue;
            const std::optional<std::string> expanded = utils::expand_home(item.string);
            if (expanded) {
                // Same form as add_search_directory, so one folder is never listed or indexed twice.
                const std::string normalised = resolve_file_entry(*expanded);
                if (!already_listed(dirs, normalised)) dirs.push_back(normalised);
            } else {
                NEXUS_LOG_WARN("Skipping search directory " + item.string + ": HOME is unset or not absolute");
            }
        }
        if (!dirs.empty()) search_directories_ = std::move(dirs);
    }

    return {};
}

utils::Status ConfigManager::save() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (config_file_path_.empty()) {
        NEXUS_LOG_ERROR("No config directory; settings not saved");
        return utils::Status::error("can't save settings: there is no usable config directory");
    }
    std::ostringstream out;
    out << "{\n";
    out << "  \"enable_ctrl_np_navigation\": " << (enable_ctrl_np_navigation_ ? "true" : "false") << ",\n";
    out << "  \"history_enabled\": " << (history_enabled_ ? "true" : "false") << ",\n";
    out << "  \"theme\": " << utils::json_quote(utils::theme_mode_name(theme_)) << ",\n";
    out << "  \"global_shortcut\": " << utils::json_quote(shortcut_) << ",\n";
    out << "  \"result_count\": " << result_count_ << ",\n";
    out << "  \"clipboard_retention\": " << clipboard_retention_ << ",\n";
    out << "  \"disabled_providers\": [";
    for (size_t i = 0; i < disabled_providers_.size(); ++i) {
        out << (i ? ", " : "") << utils::json_quote(disabled_providers_[i]);
    }
    out << "],\n";
    out << "  \"search_directories\": [\n";
    for (size_t i = 0; i < search_directories_.size(); ++i) {
        out << "    " << utils::json_quote(search_directories_[i]);
        if (i + 1 < search_directories_.size()) {
            out << ",";
        }
        out << "\n";
    }
    out << "  ],\n";
    out << "  \"file_exclusions\": [\n";
    for (size_t i = 0; i < file_exclusions_.size(); ++i) {
        out << "    " << utils::json_quote(file_exclusions_[i]) << (i + 1 < file_exclusions_.size() ? "," : "") << "\n";
    }
    out << "  ]\n";
    out << "}\n";

    const utils::Status written = utils::write_file_atomically(config_file_path_, out.str());
    if (!written) NEXUS_LOG_ERROR(written.message());
    return written;
}

std::vector<std::string> ConfigManager::get_search_directories() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return search_directories_;
}

utils::Status ConfigManager::add_search_directory(const std::string& path, std::string* resolved) {
    const std::optional<std::string> home_expanded = utils::expand_home(path);
    if (!home_expanded) return utils::Status::error("can't add " + path + ": HOME is unset or not absolute");

    const std::string& expanded = *home_expanded;
    std::error_code ec;
    // `exists` is also false when the path can't be checked (EACCES); then `ec` holds the real reason.
    const bool found = std::filesystem::exists(expanded, ec);
    if (ec) return utils::Status::error("can't add " + path + ": " + ec.message());
    if (!found) return utils::Status::error("can't add " + path + ": no such directory");
    const bool is_dir = std::filesystem::is_directory(expanded, ec);
    if (ec) return utils::Status::error("can't add " + path + ": " + ec.message());
    if (!is_dir) return utils::Status::error("can't add " + path + ": not a directory");

    const std::string canonical = normalise_directory(expanded);

    std::vector<std::string> dirs = get_search_directories();
    if (!already_listed(dirs, canonical)) dirs.push_back(canonical);
    const utils::Status saved = set_and_save(search_directories_, std::move(dirs));
    if (saved && resolved) *resolved = canonical;
    return saved;
}

utils::Status ConfigManager::remove_search_directory(const std::string& path, std::string* resolved) {
    const std::string expanded = utils::expand_home(path).value_or(path);
    std::vector<std::string> dirs = get_search_directories();
    // A relative path means the shell's folder, like `dir add`; failing that, home, like an entry in the file.
    std::string canonical = normalise_directory(expanded);
    if (!already_listed(dirs, canonical)) canonical = resolve_file_entry(expanded);
    const auto matches = [&](const std::string& d) { return d == canonical || d == path || d == expanded; };
    const auto found = std::find_if(dirs.begin(), dirs.end(), matches);
    if (found == dirs.end()) return utils::Status::error(path + " is not in the search directory list");
    const std::string removed = *found;
    dirs.erase(std::remove_if(dirs.begin(), dirs.end(), matches), dirs.end());
    const utils::Status saved = set_and_save(search_directories_, std::move(dirs));
    if (saved && resolved) *resolved = removed;
    return saved;
}

std::vector<std::string> ConfigManager::get_file_exclusions() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return file_exclusions_;
}

utils::Status ConfigManager::set_file_exclusions(const std::vector<std::string>& names) {
    std::vector<std::string> kept;
    for (const auto& n : names) {
        if (valid_exclusion(n) && std::find(kept.begin(), kept.end(), n) == kept.end()) {
            kept.push_back(n);
        }
    }
    return set_and_save(file_exclusions_, std::move(kept));
}

int ConfigManager::get_result_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return result_count_;
}

int ConfigManager::get_clipboard_retention() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return clipboard_retention_;
}

utils::Status ConfigManager::set_result_count(int count) {
    return set_and_save(result_count_, std::clamp(count, kMinResultCount, kMaxResultCount));
}

bool ConfigManager::is_provider_enabled(const std::string& provider_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::find(disabled_providers_.begin(), disabled_providers_.end(), provider_id) == disabled_providers_.end();
}

utils::Status ConfigManager::set_provider_enabled(const std::string& provider_id, bool enabled) {
    std::vector<std::string> disabled;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        disabled = disabled_providers_;
    }
    const auto it = std::find(disabled.begin(), disabled.end(), provider_id);
    if (enabled && it != disabled.end()) disabled.erase(it);
    if (!enabled && it == disabled.end()) disabled.push_back(provider_id);
    return set_and_save(disabled_providers_, std::move(disabled));
}

bool ConfigManager::is_ctrl_np_navigation_enabled() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return enable_ctrl_np_navigation_;
}

utils::Status ConfigManager::set_ctrl_np_navigation_enabled(bool enabled) {
    return set_and_save(enable_ctrl_np_navigation_, enabled);
}

bool ConfigManager::is_history_enabled() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return history_enabled_;
}

utils::Status ConfigManager::set_history_enabled(bool enabled) { return set_and_save(history_enabled_, enabled); }

utils::ThemeMode ConfigManager::get_theme() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return theme_;
}

utils::Status ConfigManager::set_theme(utils::ThemeMode mode) { return set_and_save(theme_, mode); }

std::string ConfigManager::get_shortcut() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return shortcut_;
}

utils::Status ConfigManager::set_shortcut(const std::string& shortcut) {
    if (!utils::parse_shortcut(shortcut)) {
        const std::string hint = "use modifiers plus a key, like Alt+Space or Ctrl+Shift+K";
        return utils::Status::error("\"" + shortcut + "\" is not a valid shortcut: " + hint);
    }
    return set_and_save(shortcut_, shortcut);
}

}  // namespace nexus::core
