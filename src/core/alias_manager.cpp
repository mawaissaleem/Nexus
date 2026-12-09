#include "nexus/core/alias_manager.hpp"
#include "nexus/core/executor.hpp"
#include "nexus/utils/atomic_write.hpp"
#include "nexus/utils/json.hpp"
#include "nexus/utils/logger.hpp"
#include "nexus/utils/xdg.hpp"
#include <fstream>
#include <sstream>
#include <filesystem>
#include <cerrno>
#include <cstdlib>
#include <algorithm>
#include <utility>
#include <unistd.h>

namespace nexus::core {

std::string exec_quoted(std::string_view text) {
    std::string out = "\"";
    for (const char c : text) {
        if (c == '\\') {
            out += "\\\\\\\\";
        } else if (c == '"' || c == '`' || c == '$') {
            out += "\\\\";
            out += c;
        } else if (c == '%') {
            out += "%%";
        } else {
            out += c;
        }
    }
    out += '"';
    return out;
}

namespace {

// Compact JSON text of a value, for the entry fields Nexus only carries along.
void write_json(std::ostream& out, const utils::JsonValue& value) {
    using Type = utils::JsonValue::Type;
    switch (value.type) {
        case Type::Null:
            out << "null";
            break;
        case Type::Bool:
            out << (value.boolean ? "true" : "false");
            break;
        case Type::Number:
            out << value.string;
            break;
        case Type::String:
            out << utils::json_quote(value.string);
            break;
        case Type::Array:
            out << "[";
            for (size_t i = 0; i < value.array.size(); ++i) {
                if (i > 0) out << ", ";
                write_json(out, value.array[i]);
            }
            out << "]";
            break;
        case Type::Object:
            out << "{";
            for (size_t i = 0; i < value.object.size(); ++i) {
                if (i > 0) out << ", ";
                out << utils::json_quote(value.object[i].first) << ": ";
                write_json(out, value.object[i].second);
            }
            out << "}";
            break;
    }
}

// The x-bit alone is common on documents (copied files, FAT/NTFS mounts); a program also starts with an ELF or `#!`
// header.
bool is_program(const std::string& path) {
    if (access(path.c_str(), X_OK) != 0) return false;
    char head[4] = {};
    std::ifstream(path, std::ios::binary).read(head, sizeof head);
    const std::string_view magic(head, sizeof head);
    const bool elf = magic == std::string_view("\177ELF", 4);
    const bool script = magic.substr(0, 2) == "#!";
    return elf || script;
}

}  // namespace

std::optional<std::string> quoted_single_path(std::string_view target) {
    const bool quoted_path = target.rfind("\"~/", 0) == 0 || target.rfind("\"/", 0) == 0;
    if (!quoted_path) return std::nullopt;
    const auto argv = Executor::parse_desktop_exec(target);
    if (!argv || argv->size() != 1) return std::nullopt;
    return argv->front();
}

AliasType AliasManager::detect_type(std::string_view target) {
    if (!target.empty() && target.front() == '>') return AliasType::Shell;
    for (const std::string_view prefix : {"http://", "https://", "www."}) {
        if (target.rfind(prefix, 0) == 0) return AliasType::Url;
    }

    // `~` with no usable HOME can't name a file: stays a plain command rather than a cwd-relative path.
    const std::optional<std::string> quoted = quoted_single_path(target);
    const std::optional<std::string> expanded = utils::expand_home(quoted ? *quoted : target);
    if (!expanded) return AliasType::Command;

    std::error_code ec;
    if (std::filesystem::is_directory(*expanded, ec)) {
        return AliasType::Directory;
    }
    if (std::filesystem::is_regular_file(*expanded, ec)) {
        // Only a path `nexus alias add` quoted may name a program: saved plain paths keep opening as documents.
        const bool program = quoted && is_program(*expanded);
        return program ? AliasType::Command : AliasType::File;
    }

    return AliasType::Command;
}

AliasManager::AliasManager(const std::string& aliases_path) : file_path_(aliases_path) {
    set_defaults();
    std::error_code ec;
    // No file yet is the normal first start (built-in aliases); any other failure means the user's are not in use.
    const bool missing = !std::filesystem::exists(aliases_path, ec) && !ec;
    utils::Status loaded = load();
    if (!missing) load_status_ = std::move(loaded);
}

std::string AliasManager::resolve_aliases_path() {
    const std::filesystem::path base = utils::xdg_user_dir("XDG_CONFIG_HOME", ".config");
    if (base.empty()) {
        NEXUS_LOG_WARN("No usable config directory (HOME and XDG_CONFIG_HOME unset or relative); "
                       "using built-in aliases, aliases not saved");
        return "";
    }

    const std::filesystem::path dir = base / "nexus";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        NEXUS_LOG_WARN("Cannot create " + dir.string() + ": " + ec.message() +
                       "; using built-in aliases, aliases not saved");
        return "";
    }

    return (dir / "aliases.json").string();
}

void AliasManager::set_defaults() {
    aliases_.clear();

    const std::string home_str = utils::home_dir().string();

    aliases_.push_back({"gh", "https://github.com", AliasType::Url});
    aliases_.push_back({"google", "https://google.com", AliasType::Url});

    if (!home_str.empty()) {
        aliases_.push_back({"docs", home_str + "/Documents", AliasType::Directory});
        aliases_.push_back({"downloads", home_str + "/Downloads", AliasType::Directory});
    }
}

utils::Status AliasManager::load(const std::string& custom_path) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!custom_path.empty()) {
        file_path_ = custom_path;
    }

    std::ifstream file(file_path_);
    if (!file.is_open()) {
        return utils::Status::from_errno("can't read " + file_path_, errno);
    }

    std::stringstream buf;
    buf << file.rdbuf();
    utils::JsonValue root;
    std::string error;
    if (!utils::parse_json(buf.str(), root, &error) || !root.is_array()) {
        const std::string backup = utils::preserve_malformed_file(file_path_, buf.str());
        const std::string reason = error.empty() ? "top level is not an array" : error;
        const std::string kept_at = backup.empty() ? "nowhere (backup failed)" : backup;
        NEXUS_LOG_ERROR("Malformed aliases file " + file_path_ + ": " + reason + "; using defaults, original kept at " +
                        kept_at);
        return utils::Status::error("can't use " + file_path_ + ": " + reason +
                                    " (using built-in aliases, the original is kept at " + kept_at + ")");
    }

    std::vector<AliasEntry> loaded;
    for (const auto& item : root.array) {
        const auto* name = item.is_object() ? item.find("name") : nullptr;
        const auto* target = item.is_object() ? item.find("target") : nullptr;
        if (!name || !target || !name->is_string() || !target->is_string()) continue;
        if (name->string.empty() || target->string.empty()) continue;
        AliasEntry entry;
        entry.name = name->string;
        entry.target = target->string;
        entry.type = detect_type(entry.target);
        for (const auto& [key, value] : item.object) {
            if (key != "name" && key != "target") entry.extra.emplace_back(key, value);
        }
        loaded.push_back(std::move(entry));
    }

    // A saved empty list is the user's choice; only an unreadable list falls back to the defaults.
    const bool use_loaded = !loaded.empty() || root.array.empty();
    const size_t skipped = root.array.size() - loaded.size();
    if (use_loaded) {
        aliases_ = std::move(loaded);
    }
    if (skipped == 0) return {};

    // The next save writes only what was read, so keep the file with the skipped entries first.
    const std::string backup = utils::preserve_malformed_file(file_path_, buf.str());
    const std::string kept_at = backup.empty() ? "nowhere (backup failed)" : backup;
    std::string in_use = "the readable aliases";
    if (!use_loaded) in_use = "built-in aliases";
    const char* noun = skipped == 1 ? " entry" : " entries";
    const std::string reason = std::to_string(skipped) + noun + " without a usable name and target";
    NEXUS_LOG_ERROR("Aliases file " + file_path_ + " has " + reason + "; original kept at " + kept_at);
    return utils::Status::error("can't use " + reason + " in " + file_path_ + " (using " + in_use +
                                ", the original is kept at " + kept_at + ")");
}

utils::Status AliasManager::save() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (file_path_.empty()) {
        NEXUS_LOG_ERROR("No config directory; aliases not saved");
        return utils::Status::error("can't save aliases: there is no usable config directory");
    }
    std::ostringstream out;
    out << "[\n";
    for (size_t i = 0; i < aliases_.size(); ++i) {
        out << "  {\n";
        out << "    \"name\": " << utils::json_quote(aliases_[i].name) << ",\n";
        out << "    \"target\": " << utils::json_quote(aliases_[i].target);
        for (const auto& [key, value] : aliases_[i].extra) {
            out << ",\n    " << utils::json_quote(key) << ": ";
            write_json(out, value);
        }
        out << "\n";
        out << "  }";
        if (i + 1 < aliases_.size()) {
            out << ",";
        }
        out << "\n";
    }
    out << "]\n";

    const utils::Status written = utils::write_file_atomically(file_path_, out.str());
    if (!written) NEXUS_LOG_ERROR(written.message());
    return written;
}

std::vector<AliasEntry> AliasManager::get_aliases() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return aliases_;
}

utils::Status AliasManager::add_alias(const std::string& name, const std::string& target) {
    if (name.empty() || target.empty()) return utils::Status::error("an alias needs both a name and a target");

    std::vector<AliasEntry> before;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        before = aliases_;
        auto it = std::find_if(aliases_.begin(), aliases_.end(), [&](const AliasEntry& a) { return a.name == name; });

        if (it != aliases_.end()) {
            it->target = target;
            it->type = detect_type(target);
        } else {
            AliasEntry entry;
            entry.name = name;
            entry.target = target;
            entry.type = detect_type(target);
            aliases_.push_back(std::move(entry));
        }
    }

    return save_or_restore(std::move(before));
}

utils::Status AliasManager::remove_alias(const std::string& name) {
    std::vector<AliasEntry> before;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        before = aliases_;
        auto it = std::remove_if(aliases_.begin(), aliases_.end(), [&](const AliasEntry& a) { return a.name == name; });
        if (it != aliases_.end()) {
            aliases_.erase(it, aliases_.end());
        } else {
            return utils::Status::error("there is no alias named \"" + name + "\"");
        }
    }
    return save_or_restore(std::move(before));
}

utils::Status AliasManager::rename_alias(const std::string& old_name, const std::string& new_name,
                                         const std::string& target) {
    if (new_name.empty() || target.empty()) return utils::Status::error("an alias needs both a name and a target");

    std::vector<AliasEntry> before;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        before = aliases_;
        auto has_old_name = [&](const AliasEntry& a) { return a.name == old_name; };
        if (std::none_of(aliases_.begin(), aliases_.end(), has_old_name)) {
            return utils::Status::error("there is no alias named \"" + old_name + "\"");
        }

        // Replace any other alias that already used the new name, as add_alias does.
        if (new_name != old_name) std::erase_if(aliases_, [&](const AliasEntry& a) { return a.name == new_name; });

        auto old_it = std::find_if(aliases_.begin(), aliases_.end(), has_old_name);
        old_it->name = new_name;
        old_it->target = target;
        old_it->type = detect_type(target);
    }
    return save_or_restore(std::move(before));
}

// A failed save must not leave the change in memory, or the list shown would differ from the file.
utils::Status AliasManager::save_or_restore(std::vector<AliasEntry> before) {
    utils::Status saved = save();
    if (!saved) {
        std::lock_guard<std::mutex> lock(mutex_);
        aliases_ = std::move(before);
    }
    return saved;
}

}  // namespace nexus::core
