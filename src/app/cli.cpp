#include "nexus/app/cli.hpp"
#include "nexus/app/services.hpp"
#include "nexus/core/alias_manager.hpp"
#include "nexus/core/query.hpp"
#include "nexus/index/database.hpp"
#include "nexus/utils/logger.hpp"
#include "nexus/utils/xdg.hpp"
#include <atomic>
#include <chrono>
#include <filesystem>
#include <iomanip>
#include <ostream>
#include <set>
#include <string_view>

namespace nexus::app {
namespace {

using Args = std::vector<std::string>;

void print_help(std::ostream& out) {
    out << "Nexus - Linux Productivity Launcher\n\n"
        << "Usage:\n"
        << "  nexus [options] [command]\n\n"
        << "Running without arguments starts the GUI launcher in the background.\n"
        << "Global hotkey: Alt+Space by default (configurable in settings)\n\n"
        << "Options:\n"
        << "  --toggle, -t           Toggle the launcher window (shows or hides running instance)\n"
        << "  --show                 Show the launcher window on the active monitor\n"
        << "  --hide                 Hide the launcher window\n"
        << "  --rebuild-index        Rescan system directories and search directories; "
           "rebuild the application and file indexes\n"
        << "  --list-apps            List all currently indexed desktop applications\n"
        << "  settings, config       Open Nexus Settings GUI (aliases, search directories, global shortcut)\n"
        << "  --settings             Open Nexus Settings GUI\n"
        << "  --version, -V          Print the Nexus version\n"
        << "  --help, -h             Show this help message\n\n"
        << "Directory Search Management:\n"
        << "  dir add <path>         Add a directory to file/folder search\n"
        << "  dir list               List configured search directories\n"
        << "  dir remove <path>      Remove a directory from search list\n\n"
        << "History:\n"
        << "  history clear          Delete recorded usage events and query history (indexes are kept)\n\n"
        << "Custom Aliases / Nicknames:\n"
        << "  alias add <name> <target>   Add nickname for URL, folder, or app "
           "(start target with > to run in a shell)\n"
        << "  alias list                  List configured aliases\n"
        << "  alias remove <name>         Remove an alias\n\n"
        << "CLI Search:\n"
        << "  query, -q <search-term>  Execute single search query and print ranked results\n";
}

void print_results(std::ostream& out, const std::vector<core::SearchResult>& results, double latency_ms) {
    out << "\nResults (" << results.size() << " matches found in " << std::fixed << std::setprecision(2) << latency_ms
        << " ms):\n";
    out << "------------------------------------------------------------\n";

    if (results.empty()) {
        out << "  No matching results.\n";
        return;
    }

    for (size_t i = 0; i < results.size(); ++i) {
        const auto& res = results[i];
        out << " [" << (i + 1) << "] " << res.title;
        if (!res.subtitle.empty()) {
            out << " - " << res.subtitle;
        }
        out << "  (score: " << std::fixed << std::setprecision(1) << res.score << ", provider: " << res.provider_id
            << ")\n";
    }
    out << "------------------------------------------------------------\n";
}

int run_dir(const Args& args, core::ConfigManager& config, std::ostream& out, std::ostream& err) {
    const std::string sub = args.size() >= 2 ? args[1] : "";
    if (sub == "add" && args.size() >= 3) {
        std::string stored;
        const utils::Status added = config.add_search_directory(args[2], &stored);
        if (!added) {
            err << "Failed: " << added.message() << '\n';
            return 1;
        }
        out << "Added search directory: " << stored
            << "\nRun `nexus --rebuild-index` (or restart Nexus) to index it.\n";
    } else if (sub == "remove" && args.size() >= 3) {
        std::string dropped;
        const utils::Status removed = config.remove_search_directory(args[2], &dropped);
        if (!removed) {
            err << "Failed: " << removed.message() << '\n';
            return 1;
        }
        out << "Removed search directory: " << dropped
            << "\nRun `nexus --rebuild-index` (or restart Nexus) to drop its files from search.\n";
    } else if (sub == "list") {
        const auto dirs = config.get_search_directories();
        out << "Configured search directories (" << dirs.size() << "):\n";
        for (const auto& d : dirs) out << " - " << d << '\n';
    } else {
        out << "Usage: nexus dir [add <path> | remove <path> | list]\n";
    }
    return 0;
}

// Characters the launcher's Exec-line parser splits on, unescapes or expands; a word holding one must be quoted.
constexpr std::string_view kExecSpecialChars = " \t\n\"\\%";
// The splitting subset of kExecSpecialChars.
constexpr std::string_view kExecWhitespace = " \t\n";

// A lone `~/` or absolute path argument the Exec-line parser would split or rewrite, that names one path rather than
// a command line typed as one argument: it exists, or its first word is not an existing file.
bool is_one_path(const std::string& arg) {
    const bool path_like = arg.rfind("~/", 0) == 0 || arg.rfind('/', 0) == 0;
    if (!path_like) return false;
    if (arg.find_first_of(kExecSpecialChars) == std::string::npos) return false;

    std::error_code ec;
    const auto whole = utils::expand_home(arg);
    if (whole && std::filesystem::exists(*whole, ec)) return true;
    const size_t word_end = arg.find_first_of(kExecWhitespace);
    const auto first_word = utils::expand_home(arg.substr(0, word_end));
    const bool first_is_file = first_word && std::filesystem::is_regular_file(*first_word, ec);
    return !first_is_file;
}

// One word is the whole target as typed, except a path the launcher would split or rewrite: that is quoted.
// Several words are joined: a shell target as plain text, any other target with each word the Exec-line parser
// would split or rewrite quoted, so it launches as that exact argument.
std::string join_alias_target(const Args& args) {
    if (args.size() == 4 && is_one_path(args[3])) return core::exec_quoted(args[3]);

    const bool quote_words = args.size() > 4 && args[3].rfind('>', 0) != 0;
    std::string target;
    for (size_t i = 3; i < args.size(); ++i) {
        // An empty word is quoted too, or the parser drops it and the next word takes its place.
        const bool is_special = args[i].empty() || args[i].find_first_of(kExecSpecialChars) != std::string::npos;
        const bool needs_quotes = quote_words && is_special;
        if (i > 3) target += ' ';
        if (needs_quotes) {
            target += core::exec_quoted(args[i]);
        } else {
            target += args[i];
        }
    }
    return target;
}

int run_alias(const Args& args, core::AliasManager& aliases, std::ostream& out, std::ostream& err) {
    // A bad aliases file is otherwise only in the log; a following add or remove may replace it.
    if (!aliases.load_status()) err << aliases.load_status().message() << '\n';
    const std::string sub = args.size() >= 2 ? args[1] : "";
    if (sub == "add" && args.size() >= 4) {
        const std::string target = join_alias_target(args);
        const utils::Status added = aliases.add_alias(args[2], target);
        if (!added) {
            err << "Failed: " << added.message() << '\n';
            return 1;
        }
        out << "Saved alias: '" << args[2] << "' -> " << target << '\n';
    } else if (sub == "remove" && args.size() >= 3) {
        const utils::Status removed = aliases.remove_alias(args[2]);
        if (!removed) {
            err << "Failed: " << removed.message() << '\n';
            return 1;
        }
        out << "Removed alias: " << args[2] << '\n';
    } else if (sub == "list") {
        const auto list = aliases.get_aliases();
        out << "Configured aliases (" << list.size() << "):\n";
        for (const auto& a : list) out << " - " << a.name << " -> " << a.target << '\n';
    } else {
        out << "Usage: nexus alias [add <name> <target> | remove <name> | list]\n";
    }
    return 0;
}

int run_history(const Args& args, std::ostream& out, std::ostream& err,
                const std::function<bool()>& clear_running_clipboard) {
    if (args.size() < 2 || args[1] != "clear") {
        out << "Usage: nexus history clear\n";
        return 0;
    }
    // Database only: no application scan, no providers. Clearing an in-memory copy would leave the real history.
    index::Database db;
    const utils::Status opened = db.open(index::Database::MemoryFallback::refuse);
    if (!opened) {
        err << "Failed: " << opened.message() << "; nothing was cleared\n";
        return 1;
    }
    index::Database::ClearedHistory cleared;
    const utils::Status status = db.clear_history(cleared);
    if (!status) {
        err << "Failed: " << status.message() << '\n';
        return 1;
    }
    out << "Cleared " << cleared.usage_events << " usage events and " << cleared.queries << " query history entries.\n";
    if (!cleared.file_compacted) {
        err << "Could not compact the database file, so old entries may still be readable in it."
               " Run again when Nexus is closed.\n";
    }
    if (clear_running_clipboard && clear_running_clipboard()) {
        out << "Cleared the clipboard history of the running launcher.\n";
    }
    return 0;
}

// What run_gui handles, plus Qt's own options, which QApplication consumes from argv.
// shortcut: any single-dash arg (-session, -platformtheme) or --opt=value goes to the GUI without a Qt option list,
// so -bogus and --bogus=1 start it too (bare --bogus is rejected); upgrade if Qt grows bare double-dash options.
bool is_gui_arg(const std::string& a) {
    for (const char* ok : {"--toggle", "--show", "--hide", "--settings", "settings", "config"}) {
        if (a == ok) return true;
    }
    return a.size() > 1 && a[0] == '-' && (a[1] != '-' || a.find('=') != std::string::npos);
}

double ms_since(std::chrono::high_resolution_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::high_resolution_clock::now() - start).count();
}

int run_rebuild_index(Services& s, core::ConfigManager& config, std::ostream& out) {
    out << "Rebuilding desktop application index...\n";
    auto start = std::chrono::high_resolution_clock::now();
    const size_t count = s.app_indexer->rebuild_index();
    out << "Indexed " << count << " applications in " << std::fixed << std::setprecision(2) << ms_since(start)
        << " ms.\n";

    out << "Rebuilding file index...\n";
    start = std::chrono::high_resolution_clock::now();
    const std::atomic<bool> never_cancel{false};
    const size_t files = s.file_indexer->rebuild(file_index_options(config), never_cancel);
    out << "Indexed " << files << " files and folders in " << std::fixed << std::setprecision(2) << ms_since(start)
        << " ms.\n";
    return 0;
}

int run_list_apps(Services& s, std::ostream& out) {
    s.app_indexer->rebuild_index();  // cache may predate apps installed while Nexus was off
    const auto apps = s.app_indexer->get_applications();
    out << "Indexed applications (" << apps->size() << "):\n";
    for (const auto& a : *apps) out << " - " << a.name << " [" << a.id << "] -> " << a.exec << '\n';
    return 0;
}

int run_query(const Args& args, Services& s, const core::ConfigManager& config, std::ostream& out) {
    std::string query_str = args[1];
    for (size_t i = 2; i < args.size(); ++i) query_str += " " + args[i];

    // Cache may predate apps installed while Nexus was off; a switched-off app provider is never rescanned.
    if (config.is_provider_enabled("applications")) s.app_indexer->rebuild_index();
    const auto start = std::chrono::high_resolution_clock::now();
    const auto results = s.engine->search(core::Query(query_str), 10);
    print_results(out, results, ms_since(start));
    return 0;
}

}  // namespace

std::optional<int> run_info_cli(const Args& args, std::ostream& out, std::ostream& err) {
    if (args.empty()) return std::nullopt;
    const std::string& cmd = args[0];
    if (cmd == "--help" || cmd == "-h") {
        print_help(out);
        return 0;
    }
    if (cmd == "--version" || cmd == "-V") {
        out << "nexus " << NEXUS_VERSION << '\n';
        return 0;
    }
    for (const char* known : {"dir", "alias", "history", "--rebuild-index", "--list-apps", "query", "-q"}) {
        if (cmd == known) return std::nullopt;
    }
    if (is_gui_arg(cmd)) return std::nullopt;
    err << "Error: unknown argument: " << cmd << "\n\n";
    print_help(err);
    return 1;
}

std::optional<int> run_cli(const Args& args, core::ConfigManager& config, core::AliasManager& aliases,
                           std::ostream& out, std::ostream& err, std::function<bool()> clear_running_clipboard) {
    if (const auto rc = run_info_cli(args, out, err)) return rc;
    if (args.empty()) return std::nullopt;
    const std::string& cmd = args[0];

    if (cmd == "dir") return run_dir(args, config, out, err);
    if (cmd == "alias") return run_alias(args, aliases, out, err);
    if (cmd == "history") return run_history(args, out, err, clear_running_clipboard);

    static const std::set<std::string> service_commands = {"--rebuild-index", "--list-apps", "query", "-q"};
    const bool needs_services = service_commands.contains(cmd);
    if (!needs_services) return std::nullopt;  // run_info_cli already rejected unknown arguments

    const bool is_query = cmd == "query" || cmd == "-q";
    if (is_query && args.size() < 2) {  // checked before the indexers are built
        err << "Error: query requires a search term.\n";
        return 1;
    }

    Services s = make_services(config, aliases);
    int rc;
    if (cmd == "--rebuild-index") rc = run_rebuild_index(s, config, out);
    else if (cmd == "--list-apps") rc = run_list_apps(s, out);
    else rc = run_query(args, s, config, out);
    shutdown_services(s);  // a query may have spawned plugins
    return rc;
}

}  // namespace nexus::app
