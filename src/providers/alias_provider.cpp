#include "nexus/providers/alias_provider.hpp"
#include "nexus/core/alias_manager.hpp"
#include "nexus/core/executor.hpp"
#include "nexus/providers/dangerous_command.hpp"
#include "nexus/utils/fuzzy.hpp"
#include "nexus/utils/xdg.hpp"
#include <sstream>

namespace nexus::providers {

namespace {

std::string get_icon_for_type(core::AliasType type) {
    switch (type) {
        case core::AliasType::Url:
            return "web-browser";
        case core::AliasType::Directory:
            return "folder";
        case core::AliasType::File:
            return "text-x-generic";
        case core::AliasType::Command:
        case core::AliasType::Shell:
            return "utilities-terminal";
    }
    return "emblem-favorite";
}

// `~` becomes the real home: passed on literally it would resolve against the cwd. Nullopt when there is no usable
// home. A shell alias keeps its text, since the shell expands `~` itself.
std::optional<std::string> resolve_target(const core::AliasEntry& alias) {
    if (alias.type == core::AliasType::Shell) return alias.target;

    // A file or directory alias stored as one quoted word: xdg-open gets the bare path.
    if (alias.type != core::AliasType::Command) {
        const auto quoted = core::quoted_single_path(alias.target);
        if (quoted) return utils::expand_home(*quoted);
    }

    // `nexus alias add x "~/My Dir/app"` stores the path quoted, so the `~` is not leading. Splice the home in front.
    if (alias.type == core::AliasType::Command && alias.target.rfind("\"~/", 0) == 0) {
        const auto home = utils::expand_home("~");
        if (!home) return std::nullopt;
        return core::exec_quoted(*home) + "\"" + alias.target.substr(2);
    }

    const auto expanded = utils::expand_home(alias.target);
    const bool home_expanded = expanded && *expanded != alias.target;
    if (alias.type != core::AliasType::Command || !home_expanded) return expanded;

    // A command is re-read as an Exec line, so a space, quote or `%` in the home must stay part of the path.
    return core::exec_quoted(utils::home_dir().string()) + alias.target.substr(1);
}

}  // namespace

utils::Status AliasProvider::on_executed(const core::SearchResult& result) {
    if (result.action_kind != core::ActionKind::Internal) return {};
    const auto name = result.metadata.find("alias_name");
    if (name == result.metadata.end()) return utils::Status::error("can't save the alias: it has no name");
    return aliases_.add_alias(name->second, result.execution_payload);
}

std::vector<core::SearchResult> AliasProvider::search(const core::Query& query, const std::atomic<bool>& cancel_token) {
    std::vector<core::SearchResult> results;
    // Any other prefix (>, file, calc, ...) states intent; aliases only answer unprefixed or "alias " queries.
    const bool creating = query.prefix() == "alias ";
    if (cancel_token.load() || query.empty() || (!creating && !query.prefix().empty())) {
        return results;
    }

    // 1. Inline creation mode: "alias <name> <target>" (text() is trimmed and case-preserving)
    if (creating) {
        std::istringstream iss(query.text());
        std::string name, target;
        if (iss >> name) {
            std::getline(iss >> std::ws, target);  // whole rest of the line, so "up >sudo apt update" works
        }
        if (!name.empty() && !target.empty()) {
            core::SearchResult create_res;
            create_res.id = "alias:create:" + name;
            create_res.title = "Save alias '" + name + "' → " + target;
            create_res.subtitle = "Press Enter to create this nickname shortcut";
            create_res.icon = "emblem-favorite";
            create_res.provider_id = id();
            create_res.score = 2500.0;
            create_res.action_kind = core::ActionKind::Internal;
            create_res.execution_payload = target;
            create_res.metadata["alias_name"] = name;
            results.push_back(std::move(create_res));
        }
        return results;  // "alias <name>" without a target offers nothing
    }

    // 2. Normal matching against existing aliases
    const auto& search_term = query.normalized();
    auto aliases = aliases_.get_aliases();

    for (const auto& alias : aliases) {
        if (cancel_token.load()) return {};

        std::string alias_name_lower = utils::FuzzyMatcher::to_lower(alias.name);
        double score = 0.0;
        // Exact and prefix hits reuse the fuzzy indices so highlights count characters, not bytes.
        auto match = utils::FuzzyMatcher::match(search_term, alias.name);
        std::vector<size_t> matched_indices = std::move(match.matched_indices);

        if (alias_name_lower == search_term) {
            score = 1600.0;
        } else if (utils::FuzzyMatcher::istarts_with(alias_name_lower, search_term)) {
            score = 950.0;
        } else if (match.matched) {
            score = match.score + 250.0;
        }

        if (score > 0.0) {
            const auto resolved = resolve_target(alias);
            if (!resolved) continue;  // no usable HOME: offer nothing rather than a cwd-relative path
            const std::string& target = *resolved;

            core::SearchResult res;
            res.id = "alias:" + alias.name;
            res.title = alias.name;
            res.subtitle =
                (alias.type == core::AliasType::Shell ? "Alias (runs in shell) → " : "Alias → ") + alias.target;
            res.icon = get_icon_for_type(alias.type);
            res.provider_id = id();
            res.score = score;
            res.matched_indices = std::move(matched_indices);

            res.execution_payload = target;
            // Only a '>' target reaches the shell; plain commands are tokenised like a .desktop Exec line.
            switch (alias.type) {
                case core::AliasType::Shell: {
                    const auto cmd = alias.target.find_first_not_of(" \t", 1);
                    res.action_kind = core::ActionKind::Shell;
                    res.execution_payload = cmd == std::string::npos ? "" : alias.target.substr(cmd);
                    res.confirm = is_dangerous_command(res.execution_payload);
                    break;
                }
                case core::AliasType::Command: {
                    res.action_kind = core::ActionKind::Launch;
                    // Check the argv the executor will really launch, not a shell reading of the text.
                    const auto argv = core::Executor::parse_desktop_exec(target);
                    res.confirm = argv && is_dangerous_argv(*argv);
                    break;
                }
                default:
                    res.action_kind = core::ActionKind::Open;
                    break;
            }

            results.push_back(std::move(res));
        }
    }

    return results;
}

}  // namespace nexus::providers
