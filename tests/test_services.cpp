// What the GUI is told once at start: a config or aliases file it could not use, or a database that fell back to
// memory. Temp HOME and XDG dirs per process, so the real config and data dirs are never read or written.
#include "check.hpp"
#include "nexus/app/services.hpp"
#include "nexus/index/database_migrations.hpp"
#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace nexus;

static bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

int main() {
    const fs::path root = fs::temp_directory_path() / ("nexus_test_services_" + std::to_string(getpid()));
    fs::remove_all(root);
    fs::create_directories(root / "config");
    setenv("HOME", (root / "home").c_str(), 1);
    setenv("XDG_CONFIG_HOME", (root / "config").c_str(), 1);
    setenv("XDG_DATA_HOME", (root / "data").c_str(), 1);
    setenv("XDG_DATA_DIRS", (root / "sys").c_str(), 1);

    // First start: no files yet and a fresh database on disk, so there is nothing to say.
    {
        core::ConfigManager config((root / "config" / "config.json").string());
        core::AliasManager aliases((root / "config" / "aliases.json").string());
        app::Services s = app::make_services(config, aliases, {});
        CHECK_EQ(app::startup_problems(config, aliases, *s.db), std::string());
        CHECK_EQ(app::startup_problems(config, aliases, *s.db, "Bind a key"), std::string("Bind a key"));
        app::shutdown_services(s);
    }

    // Broken files and a read-only database: one line each, naming the file and where the original went.
    // Root can write the database anyway, so that part is skipped there.
    {
        const fs::path config_file = root / "config" / "config.json";
        const fs::path aliases_file = root / "config" / "aliases.json";
        const fs::path db_file = root / "data" / "nexus" / "nexus.db";
        std::ofstream(config_file) << "{ broken";
        std::ofstream(aliases_file) << "not json";
        fs::permissions(db_file, fs::perms::owner_read);

        core::ConfigManager config(config_file.string());
        core::AliasManager aliases(aliases_file.string());
        app::Services s = app::make_services(config, aliases, {});
        const std::string text = app::startup_problems(config, aliases, *s.db);
        assert(has(text, config_file.string()) && has(text, config_file.string() + ".malformed"));
        assert(has(text, aliases_file.string()) && has(text, aliases_file.string() + ".malformed"));
        if (geteuid() != 0) {
            assert(s.db->is_open());  // the GUI keeps working on a memory copy
            assert(has(text, db_file.string()) && has(text, "read-only") && has(text, "history is not saved"));
            CHECK_EQ(static_cast<int>(std::count(text.begin(), text.end(), '\n')), 2);
        }
        app::shutdown_services(s);
        fs::permissions(db_file, fs::perms::owner_read | fs::perms::owner_write);
    }

    // A corrupt database: the GUI keeps working on memory, and the one start notice names the file, the reason
    // and, after it, the shortcut hint, so neither replaces the other.
    {
        const fs::path db_file = root / "data" / "nexus" / "nexus.db";
        fs::remove(root / "config" / "config.json");
        fs::remove(root / "config" / "aliases.json");
        std::ofstream(db_file, std::ios::trunc) << std::string(4096, 'x');

        core::ConfigManager config((root / "config" / "config.json").string());
        core::AliasManager aliases((root / "config" / "aliases.json").string());
        app::Services s = app::make_services(config, aliases, {});
        assert(s.db->is_open());
        const std::string text = app::startup_problems(config, aliases, *s.db, "Bind a key");
        assert(has(text, db_file.string()) && has(text, "not a database") && has(text, "history is not saved"));
        CHECK_EQ(static_cast<int>(std::count(text.begin(), text.end(), '\n')), 1);
        CHECK_EQ(text.substr(text.rfind('\n') + 1), std::string("Bind a key"));
        app::shutdown_services(s);
    }

    // A database that can't be opened at all (file and memory both fail): the notice says so in plain words.
    {
        core::ConfigManager config((root / "config" / "config.json").string());
        core::AliasManager aliases((root / "config" / "aliases.json").string());
        index::Database dead((root / "dead.db").string());
        index::internal::set_database_migrations_for_testing(dead, {{1, "broken", "THIS IS NOT SQL;"}});
        assert(!dead.open());
        const std::string text = app::startup_problems(config, aliases, dead);
        assert(has(text, "can't open its database") && has(text, "history is not saved"));
        assert(has(text, "not even one in memory") || has(text, "in-memory fallback failed too"));
        CHECK_EQ(static_cast<int>(std::count(text.begin(), text.end(), '\n')), 0);
    }

    fs::remove_all(root);
    return 0;
}
