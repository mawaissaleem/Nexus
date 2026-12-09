#pragma once

#include "nexus/utils/json.hpp"
#include "nexus/utils/status.hpp"
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <mutex>

namespace nexus::core {

enum class AliasType {
    Url,
    Directory,
    File,
    Command,  // run directly, no shell
    Shell     // target starts with ">": the only alias type that runs through /bin/sh
};

struct AliasEntry {
    std::string name;    // Nickname (e.g. "gh", "music", "docs")
    std::string target;  // Target link, path, or command
    AliasType type{AliasType::Command};
    // Fields of the file entry Nexus does not use (e.g. "comment"), written back unchanged on save.
    std::vector<std::pair<std::string, utils::JsonValue>> extra{};
};

// One literal word of an Exec-style command line. Each escaped character carries two backslashes: the string-escape
// pass and the quote pass each strip one.
std::string exec_quoted(std::string_view text);

// The path inside a target that is one quoted `~/` or absolute word (what `nexus alias add` stores for a path with
// spaces), `~` still unexpanded. Nullopt for any other target, including a quoted word followed by arguments.
std::optional<std::string> quoted_single_path(std::string_view target);

class AliasManager {
public:
    // Loads `aliases_path` (defaults if missing). Production passes resolve_aliases_path(); tests pass a temp file.
    explicit AliasManager(const std::string& aliases_path);
    static std::string resolve_aliases_path();

    // Each of these returns a Status whose message says why it failed (missing or unwritable file, unknown alias, ...).
    utils::Status load(const std::string& custom_path = "");
    utils::Status save();
    // Why the constructor could not use all of its file (malformed, unreadable, or entries skipped); ok when it
    // loaded fully or does not exist yet.
    [[nodiscard]] const utils::Status& load_status() const noexcept { return load_status_; }

    std::vector<AliasEntry> get_aliases() const;
    utils::Status add_alias(const std::string& name, const std::string& target);
    utils::Status remove_alias(const std::string& name);
    // Renames `old_name` to `new_name` with `target` in one save; on a failed save the old alias stays as it was.
    // An existing alias already called `new_name` is replaced.
    utils::Status rename_alias(const std::string& old_name, const std::string& new_name, const std::string& target);

    static AliasType detect_type(std::string_view target);

private:
    void set_defaults();
    utils::Status save_or_restore(std::vector<AliasEntry> before);

    mutable std::mutex mutex_;
    std::string file_path_;
    utils::Status load_status_;
    std::vector<AliasEntry> aliases_;
};

}  // namespace nexus::core
