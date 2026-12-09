#include "nexus/app/cli.hpp"
#include "nexus/core/alias_manager.hpp"
#include "nexus/core/config_manager.hpp"
#include "nexus/core/executor.hpp"
#include "nexus/index/database.hpp"
#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
using nexus::app::run_cli;

namespace {

struct Run {
    std::optional<int> rc;
    std::string out, err;
};

Run run(const std::vector<std::string>& args, nexus::core::ConfigManager& config, nexus::core::AliasManager& aliases) {
    std::ostringstream out, err;
    Run r;
    r.rc = run_cli(args, config, aliases, out, err);
    r.out = out.str();
    r.err = err.str();
    return r;
}

bool has(const std::string& hay, const std::string& needle) { return hay.find(needle) != std::string::npos; }

}  // namespace

int main() {
    const fs::path root = fs::temp_directory_path() / ("nexus_test_cli_" + std::to_string(getpid()));
    fs::remove_all(root);
    fs::create_directories(root / "dir1");
    // The database lives under XDG_DATA_HOME; point it at the temp tree so nothing real is touched.
    const fs::path data_home = root / "data";
    setenv("XDG_DATA_HOME", data_home.c_str(), 1);

    nexus::core::ConfigManager config((root / "config.json").string());
    nexus::core::AliasManager aliases((root / "aliases.json").string());

    // Not CLI commands: caller starts the GUI.
    assert(!run({}, config, aliases).rc);
    assert(!run({"--toggle"}, config, aliases).rc);
    assert(!run({"settings"}, config, aliases).rc);
    for (const char* flag : {"--show", "--hide", "--settings", "config", "-t", "-platform", "-style"})
        assert(!run({flag}, config, aliases).rc);
    // Qt options and session restore: QApplication consumes them
    assert(!run({"-session", "abc"}, config, aliases).rc);
    assert(!run({"--style=fusion"}, config, aliases).rc);
    assert(!run({"-platformtheme", "gtk3"}, config, aliases).rc);

    // --version / -V
    for (const char* flag : {"--version", "-V"}) {
        const Run r = run({flag}, config, aliases);
        assert(r.rc == 0 && r.out == std::string("nexus ") + NEXUS_VERSION + "\n" && r.err.empty());
    }

    // Unknown flag or word: error + usage on stderr, non-zero, never the GUI
    for (const char* bad : {"--bogus", "foo", "no-such-command"}) {
        const Run r = run({bad}, config, aliases);
        assert(r.rc && *r.rc != 0 && r.out.empty());
        assert(has(r.err, std::string("unknown argument: ") + bad) && has(r.err, "Usage:") && has(r.err, "--version"));
    }

    // help
    for (const char* flag : {"--help", "-h"}) {
        const Run r = run({flag}, config, aliases);
        assert(r.rc == 0);
        assert(has(r.out, "Usage:") && has(r.out, "alias add <name> <target>"));
        assert(has(r.out, "Global hotkey: Alt+Space by default"));
    }

    // --version, --help and unknown arguments need no config: run_info_cli with nothing on disk.
    {
        const fs::path empty_cfg = root / "empty_cfg";
        fs::create_directories(empty_cfg);
        setenv("XDG_CONFIG_HOME", empty_cfg.c_str(), 1);
        for (const char* a : {"--version", "-V", "--help", "-h", "--bogus"}) {
            std::ostringstream out, err;
            const auto rc = nexus::app::run_info_cli({a}, out, err);
            assert(rc && (std::string(a) == "--bogus") == (*rc != 0));
        }
        std::ostringstream o, e;
        assert(!nexus::app::run_info_cli({"dir", "list"}, o, e) && !nexus::app::run_info_cli({}, o, e));
        assert(!nexus::app::run_info_cli({"--toggle"}, o, e));
        assert(fs::is_empty(empty_cfg));
        unsetenv("XDG_CONFIG_HOME");
    }

    // alias add / list / remove, including multi-word and '>' targets
    Run r = run({"alias", "add", "gh", "https://github.com"}, config, aliases);
    assert(r.rc == 0 && has(r.out, "Saved alias: 'gh' -> https://github.com"));
    r = run({"alias", "add", "up", ">sudo", "apt", "update"}, config, aliases);
    assert(r.rc == 0 && has(r.out, "-> >sudo apt update"));
    assert(aliases.get_aliases().size() >= 2);
    // Words with spaces stay one word in a plain target; a shell target is joined as typed.
    r = run({"alias", "add", "o", "code", "My Dir"}, config, aliases);
    assert(r.rc == 0 && has(r.out, "-> code \"My Dir\""));
    r = run({"alias", "add", "o2", "code \"My Dir\""}, config, aliases);
    assert(r.rc == 0 && has(r.out, "-> code \"My Dir\""));
    {
        // A lone `~/` argument is one path unless its first word is an existing file; checked in a temp home.
        const char* real_home = std::getenv("HOME");
        const std::string saved_home = real_home ? real_home : "";
        const fs::path home = root / "home";
        fs::create_directories(home / "bin");
        std::ofstream(home / "bin" / "tool") << "#!/bin/sh\n";
        setenv("HOME", home.c_str(), 1);
        // The launcher's own parse of the stored target.
        auto stored_argv = [&](const std::string& name) {
            const auto list = aliases.get_aliases();
            const auto entry = std::find_if(list.begin(), list.end(), [&](const auto& a) { return a.name == name; });
            assert(entry != list.end());
            return nexus::core::Executor::parse_desktop_exec(entry->target).value();
        };
        using Words = std::vector<std::string>;

        r = run({"alias", "add", "hp", "~/My Dir/app"}, config, aliases);
        assert(r.rc == 0);
        assert(stored_argv("hp") == Words{"~/My Dir/app"});
        r = run({"alias", "add", "hp2", "~/app"}, config, aliases);
        assert(has(r.out, "-> ~/app\n"));
        r = run({"alias", "add", "hp3", "~/bin/tool --verbose"}, config, aliases);
        assert(has(r.out, "-> ~/bin/tool --verbose\n"));
        assert(stored_argv("hp3") == (Words{"~/bin/tool", "--verbose"}));
        r = run({"alias", "add", "hp4", "~/100%done.txt"}, config, aliases);
        assert(stored_argv("hp4") == Words{"~/100%done.txt"});
        std::ofstream(home / "My Doc.txt") << "x";
        r = run({"alias", "add", "hp5", "~/My Doc.txt"}, config, aliases);
        assert(stored_argv("hp5") == Words{"~/My Doc.txt"});
        r = run({"alias", "add", "hp6", "~/a\nb"}, config, aliases);
        assert(stored_argv("hp6") == Words{"~/a\nb"});
        // An existing file is one path even when its whole name is also its first word.
        std::ofstream(home / "100%f.txt") << "x";
        r = run({"alias", "add", "hp7", "~/100%f.txt"}, config, aliases);
        assert(stored_argv("hp7") == Words{"~/100%f.txt"});
        // An absolute path, as the shell hands over an unquoted `~/My\ Dir/app`, follows the same rule.
        const std::string abs_app = (home / "My Dir" / "app").string();
        r = run({"alias", "add", "ab1", abs_app}, config, aliases);
        assert(stored_argv("ab1") == Words{abs_app});
        const std::string abs_tool = (home / "bin" / "tool").string();
        r = run({"alias", "add", "ab2", abs_tool + " --verbose"}, config, aliases);
        assert(stored_argv("ab2") == (Words{abs_tool, "--verbose"}));

        if (real_home) {
            setenv("HOME", saved_home.c_str(), 1);
        } else {
            unsetenv("HOME");
        }
    }
    r = run({"alias", "add", "sh", ">echo", "a b"}, config, aliases);
    assert(r.rc == 0 && has(r.out, "-> >echo a b"));
    // Each word must come back unchanged when the launcher parses the stored target.
    const std::vector<std::vector<std::string>> words_cases = {
        {"code", "a\nb"},
        {"grep", "\"TODO\"", "notes.txt"},
        {"echo", "a\\sb"},
        {"echo", "a\\\\b"},
        {"printf", "%s\\n", "x"},
        {"echo", "it's \"q\" $HOME `x` 100%f"},
        {"echo", "it's", "$HOME", "`x`", "100%f"},
        {"echo", "plain"},
        {"grep", "", "notes.txt"},
    };
    for (const auto& words : words_cases) {
        std::vector<std::string> cmd = {"alias", "add", "rt"};
        cmd.insert(cmd.end(), words.begin(), words.end());
        assert(run(cmd, config, aliases).rc == 0);
        const auto list = aliases.get_aliases();
        const auto entry = std::find_if(list.begin(), list.end(), [](const auto& a) { return a.name == "rt"; });
        assert(entry != list.end());
        const auto argv = nexus::core::Executor::parse_desktop_exec(entry->target);
        assert(argv && *argv == words);
    }
    // A malformed aliases file is reported on stderr before the command does its work.
    {
        const fs::path bad_file = root / "bad_aliases.json";
        std::ofstream(bad_file) << "{ not json";
        nexus::core::AliasManager bad(bad_file.string());
        const Run listed = run({"alias", "list"}, config, bad);
        assert(has(listed.err, bad.load_status().message()));
        assert(has(listed.err, "bad_aliases.json"));
        const Run fine = run({"alias", "list"}, config, aliases);
        assert(fine.err.empty());
    }
    r = run({"alias", "list"}, config, aliases);
    assert(r.rc == 0 && has(r.out, " - gh -> https://github.com") && has(r.out, " - up -> >sudo apt update"));
    r = run({"alias", "remove", "gh"}, config, aliases);
    assert(r.rc == 0 && has(r.out, "Removed alias: gh"));
    r = run({"alias", "remove", "gh"}, config, aliases);
    assert(r.rc == 1 && has(r.err, "Failed: there is no alias named \"gh\"") && r.out.empty());
    for (const auto& usage :
         std::vector<std::vector<std::string>>{{"alias"}, {"alias", "add", "x"}, {"alias", "bogus"}}) {
        r = run(usage, config, aliases);
        assert(r.rc == 0 && has(r.out, "Usage: nexus alias"));
    }

    // A save that fails says why on stderr and exits non-zero.
    {
        const std::string blocked = (root / "missing_dir" / "aliases.json").string();
        nexus::core::AliasManager unwritable(blocked);
        r = run({"alias", "add", "x", "https://x.example"}, config, unwritable);
        assert(r.rc == 1 && has(r.err, "Failed: can't write " + blocked) && has(r.err, "No such file or directory"));
        assert(r.out.empty());
    }

    // dir add / list / remove; messages show the folder as stored, so compare against the canonical path
    const std::string dir1 = fs::canonical(root / "dir1").string();
    r = run({"dir", "add", dir1}, config, aliases);
    assert(r.rc == 0 && has(r.out, "Added search directory: " + dir1));
    r = run({"dir", "list"}, config, aliases);
    assert(r.rc == 0 && has(r.out, "Configured search directories (") && has(r.out, dir1));
    r = run({"dir", "add", (root / "missing").string()}, config, aliases);
    assert(r.rc == 1 && has(r.err, "Failed: can't add ") && has(r.err, "no such directory"));
    r = run({"dir", "remove", dir1}, config, aliases);
    assert(r.rc == 0 && has(r.out, "Removed search directory: " + dir1));
    r = run({"dir", "remove", dir1}, config, aliases);
    assert(r.rc == 1 && has(r.err, "is not in the search directory list"));
    // Relative paths: add resolves against the cwd; remove falls back to HOME, and both print the real folder.
    {
        const fs::path saved_cwd = fs::current_path();
        const char* old_home = std::getenv("HOME");
        const std::string saved_home = old_home ? old_home : "";
        fs::create_directories(root / "Documents");
        const std::string documents = fs::canonical(root / "Documents").string();
        fs::current_path(root);
        r = run({"dir", "add", "Documents"}, config, aliases);
        assert(r.rc == 0 && has(r.out, "Added search directory: " + documents + "\n"));
        fs::current_path(dir1);
        setenv("HOME", root.c_str(), 1);
        r = run({"dir", "remove", "Documents"}, config, aliases);
        assert(r.rc == 0 && has(r.out, "Removed search directory: " + documents + "\n"));
        if (old_home) {
            setenv("HOME", saved_home.c_str(), 1);
        } else {
            unsetenv("HOME");
        }
        fs::current_path(saved_cwd);
    }
    for (const auto& usage : std::vector<std::vector<std::string>>{{"dir"}, {"dir", "add"}, {"dir", "bogus"}}) {
        r = run(usage, config, aliases);
        assert(r.rc == 0 && has(r.out, "Usage: nexus dir"));
    }

    // query without a term fails before any indexer is built
    r = run({"query"}, config, aliases);
    assert(r.rc == 1 && has(r.err, "query requires a search term"));
    r = run({"-q"}, config, aliases);
    assert(r.rc == 1);

    // None of the above opened the database or scanned applications.
    assert(!fs::exists(data_home));

    // history usage text does not open it either
    r = run({"history"}, config, aliases);
    assert(r.rc == 0 && has(r.out, "Usage: nexus history clear"));
    assert(!fs::exists(data_home));

    // history clear opens the database (created in the temp data dir) and reports counts.
    r = run({"history", "clear"}, config, aliases);
    assert(r.rc == 0 && has(r.out, "Cleared 0 usage events and 0 query history entries."));
    assert(fs::exists(data_home / "nexus" / "nexus.db"));

    // A running launcher is told once and reported; a missing one adds no output.
    int notified = 0;
    std::ostringstream out, err;
    assert(run_cli({"history", "clear"}, config, aliases, out, err, [&] {
               ++notified;
               return true;
           }) == 0);
    assert(notified == 1 && has(out.str(), "Cleared the clipboard history of the running launcher."));
    std::ostringstream out2, err2;
    assert(run_cli({"history", "clear"}, config, aliases, out2, err2, [&] { return false; }) == 0);
    assert(!has(out2.str(), "running launcher") && err2.str().empty());
    // Usage text and failures never notify.
    assert(run_cli({"history"}, config, aliases, out, err,
                   [&] {
                       ++notified;
                       return true;
                   }) == 0 &&
           notified == 1);

    // A database file that isn't SQLite: history clear fails, says why on stderr and exits non-zero.
    std::ofstream(data_home / "nexus" / "nexus.db", std::ios::trunc) << std::string(4096, 'x');
    r = run({"history", "clear"}, config, aliases);
    assert(r.rc == 1 && has(r.err, "Failed: ") && has(r.err, "not a database") && r.out.empty());

    // A read-only database file: history clear fails at open and names it, instead of dropping the delete.
    // Root ignores the permission bits, so the check is skipped there.
    if (geteuid() != 0) {
        const fs::path db_file = data_home / "nexus" / "nexus.db";
        fs::remove(db_file);
        {
            nexus::index::Database make(db_file.string());
            assert(make.open());
        }
        fs::permissions(db_file, fs::perms::owner_read);
        r = run({"history", "clear"}, config, aliases);
        assert(r.rc == 1 && has(r.err, db_file.string()) && has(r.err, "read-only") && r.out.empty());
        assert(has(r.err, "nothing was cleared"));
        fs::permissions(db_file, fs::perms::owner_read | fs::perms::owner_write);
    }

    // A writable file in a folder this user can't write: history clear refuses it like a read-only file, since
    // sqlite can't create its journal there. Root ignores the permission bits, so the check is skipped there.
    if (geteuid() != 0) {
        const fs::path db_dir = data_home / "nexus";
        fs::permissions(db_dir, fs::perms::owner_read | fs::perms::owner_exec);
        r = run({"history", "clear"}, config, aliases);
        fs::permissions(db_dir, fs::perms::owner_all);
        assert(r.rc == 1 && has(r.err, (db_dir / "nexus.db").string()) && has(r.err, "not writable") && r.out.empty());
        assert(has(r.err, "nothing was cleared"));
    }

    // An unwritable data dir: history clear must not clear an in-memory stand-in and report success.
    // Root ignores the permission bits, so the check is skipped there.
    const fs::path locked_data = root / "locked";
    fs::create_directories(locked_data);
    fs::permissions(locked_data, fs::perms::owner_read | fs::perms::owner_exec);
    setenv("XDG_DATA_HOME", locked_data.c_str(), 1);
    if (geteuid() != 0) {
        r = run({"history", "clear"}, config, aliases);
        assert(r.rc == 1 && has(r.err, "Failed: ") && has(r.err, locked_data.string()) && r.out.empty());
        assert(has(r.err, "nothing was cleared") && !fs::exists(locked_data / "nexus"));
    }
    fs::permissions(locked_data, fs::perms::owner_all);

    // No data dir at all: same refusal instead of clearing a throwaway database.
    const char* old_home = std::getenv("HOME");
    const std::string saved_home = old_home ? old_home : "";
    unsetenv("HOME");
    unsetenv("XDG_DATA_HOME");
    r = run({"history", "clear"}, config, aliases);
    assert(r.rc == 1 && has(r.err, "Failed: ") && has(r.err, "nothing was cleared") && r.out.empty());
    if (old_home) setenv("HOME", saved_home.c_str(), 1);
    setenv("XDG_DATA_HOME", data_home.c_str(), 1);

    // query with the app provider switched off never scans or stores applications; switched on it does.
    {
        const char* old_dirs = std::getenv("XDG_DATA_DIRS");
        const std::string saved_dirs = old_dirs ? old_dirs : "";
        const fs::path sys = root / "sys";
        fs::create_directories(sys / "applications");
        std::ofstream(sys / "applications" / "x_app.desktop")
            << "[Desktop Entry]\nType=Application\nName=Codex Fiddler\nExec=x_app\n";
        setenv("XDG_DATA_DIRS", sys.c_str(), 1);
        fs::remove(data_home / "nexus" / "nexus.db");
        const auto stored_apps = [&] {
            nexus::index::Database db((data_home / "nexus" / "nexus.db").string());
            assert(db.open());
            return db.load_applications().size();
        };

        assert(config.set_provider_enabled("applications", false));
        r = run({"query", "fiddler"}, config, aliases);
        assert(r.rc == 0 && stored_apps() == 0);
        assert(config.set_provider_enabled("applications", true));
        r = run({"query", "fiddler"}, config, aliases);
        assert(r.rc == 0 && stored_apps() > 0);

        if (old_dirs) {
            setenv("XDG_DATA_DIRS", saved_dirs.c_str(), 1);
        } else {
            unsetenv("XDG_DATA_DIRS");
        }
    }

    fs::remove_all(root);
    return 0;
}
