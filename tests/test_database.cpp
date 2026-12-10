#include "nexus/index/database.hpp"
#include "check.hpp"
#include <ctime>
#include <iostream>
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <sstream>
#include <sqlite3.h>
#include <unistd.h>

static bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

int main() {
    using namespace nexus::index;

    Database db(":memory:");
    assert(db.open());

    // Save applications
    DesktopEntry app1;
    app1.id = "app1";
    app1.name = "App One";
    app1.exec = "app1 %u";
    app1.categories = {"Utility"};

    DesktopEntry app2;
    app2.id = "app2";
    app2.name = "App Two";
    app2.exec = "app2";
    app2.categories = {"Development"};

    bool saved = db.save_applications({app1, app2});
    assert(saved);

    auto loaded = db.load_applications();
    assert(loaded.size() == 2);

    // Test usage tracking
    assert(db.get_usage_counts("app").empty());
    assert(db.record_usage("app1", "app"));
    assert(db.record_usage("app1", "one"));
    assert(db.get_usage_counts("app").at("app1").count == 1);
    assert(db.get_usage_counts("one").at("app1").count == 1);
    assert(db.get_usage_counts("app").count("app2") == 0);

    // Bulk counts: one entry per used app, unused apps absent
    auto counts = db.get_usage_counts("app");
    assert(counts.size() == 1 && counts.at("app1").count == 1);  // "app" matches "app"; "one" does not
    assert(db.get_usage_counts("one").at("app1").count == 1);
    assert(db.get_usage_counts("zzz").empty());

    // Launches near an hour of day, wrapping midnight; the zone offset is passed in, so no TZ is read here
    {
        const std::int64_t day = 1768435200;  // 2026-01-15 00:00 UTC
        assert(db.record_usage("night", "hr", day + (23 * 3600) + 1800));
        assert(db.record_usage("night", "hr", day + (23 * 3600) + 1800));
        assert(db.record_usage("night", "hr", day + (12 * 3600)));
        assert(db.record_usage("night", "hr", day));  // 00:00 is 1 h from 23:00, within the window of hour 0
        CHECK_EQ(db.get_usage_counts("hr", 0, 0).at("night").near_hour_count, 3);   // 23:30, 23:30, 00:00
        CHECK_EQ(db.get_usage_counts("hr", 22, 0).at("night").near_hour_count, 2);  // 23:30 x2 only (hour 23 is +1)
        CHECK_EQ(db.get_usage_counts("hr", 11, 0).at("night").near_hour_count, 1);  // 12:00
        CHECK_EQ(db.get_usage_counts("hr", 3, 0).at("night").near_hour_count, 0);
        CHECK_EQ(db.get_usage_counts("hr").at("night").near_hour_count, 0);  // no hour given
        CHECK_EQ(db.get_usage_counts("hr", 0).at("night").count, 4);
        CHECK_EQ(db.get_usage_counts("hr", 14, 7200).at("night").near_hour_count, 1);  // 12:00 UTC is 14:00 at +2 h
    }

    // Query-conditioned: past "co" boosts "co"/"cod"/"c", not "fi"; case/space-insensitive; empty past query ignored
    assert(db.record_usage("appX", "  Co "));
    assert(db.record_usage("appY", ""));
    assert(db.get_usage_counts("co").at("appX").count == 1);
    assert(db.get_usage_counts("cod").at("appX").count == 1);
    assert(db.get_usage_counts("c").at("appX").count == 1);
    assert(db.get_usage_counts("fi").count("appX") == 0);
    assert(db.get_usage_counts("co").count("appY") == 0);
    // Tabs/newlines are trimmed like Query::normalized() does (SQL trim() would keep them)
    assert(db.record_usage("appT", "\tTe\n"));
    assert(db.get_usage_counts("te").at("appT").count == 1);

    // last_used is the newest matching event's time, in Unix seconds (a fresh event is "now")
    {
        const auto now = static_cast<std::int64_t>(std::time(nullptr));
        const auto last = db.get_usage_counts("te").at("appT").last_used;
        assert(last >= now - 5 && last <= now + 5);
    }

    // Test query history
    assert(db.record_query("app", "app1", "applications"));

    db.close();

    // Unwritable primary path must not create ./.nexus.db or /tmp/nexus.db.
    namespace fs = std::filesystem;
    fs::path dir = fs::temp_directory_path() / ("nexus_db_test_" + std::to_string(::getpid()));
    fs::create_directories(dir);
    std::ofstream(dir / "blocker") << "x";  // a file used as parent dir -> open fails
    fs::path old_cwd = fs::current_path();
    fs::current_path(dir);
    std::error_code ec;
    bool tmp_existed = fs::exists("/tmp/nexus.db", ec);
    auto tmp_mtime = tmp_existed ? fs::last_write_time("/tmp/nexus.db", ec) : fs::file_time_type{};
    {
        Database bad((dir / "blocker" / "sub" / "nexus.db").string());
        assert(bad.open());  // in-memory fallback
        const auto persisted = bad.persistence();
        assert(!persisted && has(persisted.message(), (dir / "blocker").string()));
    }
    {
        // Refusing the fallback fails instead, naming the path, and leaves the database closed.
        Database strict((dir / "blocker" / "sub" / "nexus.db").string());
        const auto opened = strict.open(Database::MemoryFallback::refuse);
        assert(!opened && !strict.is_open());
        assert(opened.message().find((dir / "blocker").string()) != std::string::npos);
    }
    assert(!fs::exists(dir / ".nexus.db"));
    assert(fs::exists("/tmp/nexus.db", ec) == tmp_existed);
    if (tmp_existed) assert(fs::last_write_time("/tmp/nexus.db", ec) == tmp_mtime);
    fs::current_path(old_cwd);
    fs::remove_all(dir, ec);

    // clear_history: empties usage_events + query_history, keeps applications; second call removes 0
    {
        Database h(":memory:");
        assert(h.open());
        assert(h.persistence());  // memory was asked for, so nothing is degraded
        DesktopEntry e;
        e.id = "keep";
        e.name = "Keep";
        e.exec = "keep";
        assert(h.save_applications({e}));
        assert(h.record_usage("keep", "k") && h.record_usage("keep", "ke") &&
               h.record_query("k", "keep", "applications"));
        Database::ClearedHistory cleared;
        assert(h.clear_history(cleared));
        assert(cleared.usage_events == 2 && cleared.queries == 1);
        assert(h.get_usage_counts("k").empty() && h.get_usage_counts("ke").empty());
        assert(h.load_applications().size() == 1);
        Database::ClearedHistory again;
        assert(h.clear_history(again));
        assert(again.usage_events == 0 && again.queries == 0);
        Database closed(":memory:");
        Database::ClearedHistory none;
        const auto status = closed.clear_history(none);  // never opened
        assert(!status);
        assert(status.message().find("not open") != std::string::npos);
    }

    // clear_history wipes the query text from the raw file bytes
    {
        const std::string marker = "zq_secret_marker_123_wipe_check";
        const fs::path d = fs::temp_directory_path() / ("nexus_wipe_" + std::to_string(getpid()));
        fs::create_directories(d);
        const fs::path dbfile = d / "nexus.db";
        auto slurp = [&](const fs::path& f) {
            std::ifstream in(f, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), {});
        };
        auto leaks = [&] {
            for (const char* suffix : {"", "-journal", "-wal"}) {
                const fs::path f = fs::path(dbfile.string() + suffix);
                if (fs::exists(f) && slurp(f).find(marker) != std::string::npos) return true;
            }
            return false;
        };
        Database w(dbfile.string());
        assert(w.open());
        DesktopEntry e;
        e.id = "wipe";
        e.name = "Wipe";
        e.exec = "wipe";
        assert(w.save_applications({e}));
        // Older free pages full of the marker, left by a delete without secure_delete (what 0.4.0's clear
        // or migration 4's DROP INDEX did on SQLite builds without SQLITE_SECURE_DELETE). Forced OFF here so
        // the test doesn't depend on how the distro compiled SQLite.
        sqlite3* raw = nullptr;
        assert(sqlite3_open(dbfile.c_str(), &raw) == SQLITE_OK);
        assert(sqlite3_exec(raw, "PRAGMA secure_delete=OFF; BEGIN;", nullptr, nullptr, nullptr) == SQLITE_OK);
        for (int i = 0; i < 500; ++i) {
            const std::string sql = "INSERT INTO usage_events(app_id, query) VALUES('wipe', '" + marker +
                                    "');"
                                    "INSERT INTO query_history(query, selected_id) VALUES('" +
                                    marker + "', 'wipe');";
            assert(sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
        }
        assert(sqlite3_exec(raw, "COMMIT; DELETE FROM usage_events; DELETE FROM query_history;", nullptr, nullptr,
                            nullptr) == SQLITE_OK);
        sqlite3_close(raw);
        assert(leaks());  // stale free pages hold the marker before the clear
        // plus live rows written the normal way
        assert(w.record_usage("wipe", marker) && w.record_query(marker, "wipe", "applications"));
        Database::ClearedHistory c;
        assert(w.clear_history(c));
        assert(c.usage_events == 1 && c.queries == 1 && c.file_compacted);
        assert(!leaks());
        fs::remove_all(d);
    }

    // A read-only file, at the current and at an older schema: open() falls back to memory and says which file and
    // why, instead of opening it read-only and dropping every write. Root can write anyway, so it is skipped there.
    if (geteuid() != 0) {
        const fs::path d = fs::temp_directory_path() / ("nexus_db_readonly_" + std::to_string(getpid()));
        fs::remove_all(d);
        fs::create_directories(d);
        const fs::path current = d / "current.db";
        const fs::path older = d / "older.db";
        {
            Database make(current.string());
            assert(make.open());
        }
        {
            Database make(older.string());
            internal::set_database_migrations_for_testing(make, {default_migrations().front()});
            assert(make.open() && make.schema_version() == 1);
        }
        for (const fs::path& file : {current, older}) {
            fs::permissions(file, fs::perms::owner_read);
            Database ro(file.string());
            assert(ro.open());
            const auto persisted = ro.persistence();
            assert(!persisted && has(persisted.message(), file.string()) && has(persisted.message(), "read-only"));
            assert(ro.record_usage("app", "a") &&
                   ro.get_usage_counts("a").at("app").count == 1);  // the memory copy works

            // After the fallback the real path is still known, so a later refusal names it and not ":memory:".
            ro.close();
            const auto refused = ro.open(Database::MemoryFallback::refuse);
            assert(!refused && !ro.is_open());
            assert(has(refused.message(), file.string()) && has(refused.message(), "read-only"));
        }
        fs::permissions(current, fs::perms::owner_read | fs::perms::owner_write);
        Database writable(current.string());
        assert(writable.open() && writable.persistence());
        fs::remove_all(d);
    }

    // A writable file in a folder this user can't write: sqlite can't create its journal there, so every write
    // would fail later. Treated like a read-only file. Root can write anyway, so it is skipped there.
    if (geteuid() != 0) {
        const fs::path d = fs::temp_directory_path() / ("nexus_db_rodir_" + std::to_string(getpid()));
        fs::remove_all(d);
        fs::create_directories(d);
        const fs::path file = d / "nexus.db";
        {
            Database make(file.string());
            assert(make.open());
        }
        fs::permissions(d, fs::perms::owner_read | fs::perms::owner_exec);
        Database locked(file.string());
        assert(locked.open());
        const auto persisted = locked.persistence();
        assert(!persisted && has(persisted.message(), file.string()) && has(persisted.message(), "not writable"));
        assert(locked.record_usage("app", "a") &&
               locked.get_usage_counts("a").at("app").count == 1);  // the memory copy works
        locked.close();
        const auto refused = locked.open(Database::MemoryFallback::refuse);
        assert(!refused && !locked.is_open() && has(refused.message(), "not writable"));
        fs::permissions(d, fs::perms::owner_all);
        fs::remove_all(d);
    }

    // An explicit memory database that must be saved: the reason is about memory, not HOME or XDG.
    {
        Database mem(":memory:");
        const auto refused = mem.open(Database::MemoryFallback::refuse);
        assert(!refused && !mem.is_open());
        assert(has(refused.message(), "in memory") && !has(refused.message(), "HOME"));
        Database allowed(":memory:");
        assert(allowed.open() && allowed.is_open());
    }

    // No usable data dir (unset or relative HOME and XDG_DATA_HOME): in-memory DB, never a file in /tmp or cwd.
    {
        namespace fs = std::filesystem;
        const std::string pid = std::to_string(getpid());
        const fs::path work = fs::temp_directory_path() / ("nexus_db_nodir_" + pid);
        const fs::path abs_home = fs::temp_directory_path() / ("nexus_db_home_" + pid);
        fs::remove_all(work);
        fs::create_directories(work);
        const fs::path saved_cwd = fs::current_path();
        fs::current_path(work);
        const bool tmp_existed = fs::exists("/tmp/nexus");
        std::optional<std::string> saved_home;
        std::optional<std::string> saved_xdg;
        if (const char* v = std::getenv("HOME")) saved_home = v;
        if (const char* v = std::getenv("XDG_DATA_HOME")) saved_xdg = v;

        unsetenv("HOME");
        unsetenv("XDG_DATA_HOME");
        CHECK_EQ(Database::default_db_path(), std::string(":memory:"));
        setenv("XDG_DATA_HOME", "rel", 1);
        CHECK_EQ(Database::default_db_path(), std::string(":memory:"));
        setenv("HOME", ".", 1);
        CHECK_EQ(Database::default_db_path(), std::string(":memory:"));
        // A relative XDG_DATA_HOME falls back to an absolute HOME.
        setenv("HOME", abs_home.c_str(), 1);
        CHECK_EQ(Database::default_db_path(), (abs_home / ".local" / "share" / "nexus" / "nexus.db").string());

        // A caller that refuses memory gets no "using an in-memory database" warning, only its error.
        setenv("HOME", ".", 1);
        std::ostringstream log;
        std::streambuf* const saved_err = std::cerr.rdbuf(log.rdbuf());
        Database refusing;
        const auto refused = refusing.open(Database::MemoryFallback::refuse);
        std::cerr.rdbuf(saved_err);
        assert(!refused && has(refused.message(), "HOME and XDG_DATA_HOME"));
        assert(!has(log.str(), "in-memory"));

        // The launcher and CLI still get a working database, and both the log and persistence() say why.
        log.str("");
        std::cerr.rdbuf(log.rdbuf());
        Database mem;
        const auto mem_opened = mem.open();
        std::cerr.rdbuf(saved_err);
        assert(mem_opened && has(log.str(), "in-memory"));
        assert(!mem.persistence() && has(mem.persistence().message(), "HOME and XDG_DATA_HOME"));
        DesktopEntry e;
        e.id = "mem";
        e.name = "Mem";
        e.exec = "mem";
        assert(mem.save_applications({e}));
        mem.close();

        CHECK_EQ(std::distance(fs::directory_iterator(work), fs::directory_iterator{}), 0);
        CHECK_EQ(fs::exists("/tmp/nexus"), tmp_existed);
        CHECK_EQ(fs::exists(abs_home), false);

        unsetenv("HOME");
        unsetenv("XDG_DATA_HOME");
        if (saved_home) setenv("HOME", saved_home->c_str(), 1);
        if (saved_xdg) setenv("XDG_DATA_HOME", saved_xdg->c_str(), 1);
        fs::current_path(saved_cwd);
        fs::remove_all(work);
    }

    // A name with invalid UTF-8 bytes still reaches the fuzzy matcher: the SQL prefilter must not drop it
    {
        Database files(":memory:");
        assert(files.open());
        // LIKE reads the stray lead bytes as one character and loses the valid "\xC3\x80" at the end
        const std::string bad_name = std::string("\xC3") + "a\xC3\xC0\xC3\x80\x80";
        const std::string utf8_name = std::string("\xC3\x9C") + "bung.txt";
        const std::string folded_query = std::string("\xC3\xBC") + "b";
        assert(files.replace_files({{"/a/" + bad_name, bad_name, false, false},
                                    {"/a/" + utf8_name, utf8_name, false, false},
                                    {"/a/other.txt", "other.txt", false, false}}));
        const auto hits = files.find_files("\xC3\x80");
        CHECK_EQ(hits.size(), static_cast<size_t>(1));
        CHECK_EQ(hits[0].name, bad_name);
        CHECK_EQ(files.find_files(folded_query).size(), static_cast<size_t>(1));  // folded ü finds Übung
        CHECK_EQ(files.find_files("zzz").size(), static_cast<size_t>(0));         // still cuts non-matches
    }

    std::cout << "All Database tests passed successfully!\n";
    return 0;
}
