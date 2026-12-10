#include "nexus/index/database.hpp"
#include "nexus/index/database_migrations.hpp"
#include "nexus/utils/fuzzy.hpp"
#include "nexus/utils/logger.hpp"
#include "nexus/utils/xdg.hpp"
#include <algorithm>
#include <cctype>
#include <sqlite3.h>
#include <filesystem>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <unistd.h>

namespace nexus::index {

namespace {

std::string join_strings(const std::vector<std::string>& list, char delim) {
    std::string result;
    for (size_t i = 0; i < list.size(); ++i) {
        if (i > 0) result.push_back(delim);
        result.append(list[i]);
    }
    return result;
}

std::vector<std::string> split_string(const std::string& s, char delim) {
    std::vector<std::string> tokens;
    std::string token;
    std::istringstream tokenStream(s);
    while (std::getline(tokenStream, token, delim)) {
        if (!token.empty()) tokens.push_back(token);
    }
    return tokens;
}

// The folder holding `db_file` takes new files (sqlite's journal), not just the file itself.
bool directory_writable(const std::string& db_file) {
    std::filesystem::path dir = std::filesystem::path(db_file).parent_path();
    if (dir.empty()) dir = ".";
    return ::access(dir.c_str(), W_OK) == 0;
}

// SQL function behind the find_files prefilter: are the bytes of `needle` a subsequence of `haystack`?
// Plain bytes, so names with invalid UTF-8 (which LIKE would mis-read) still reach the fuzzy matcher.
void subsequence_sql(sqlite3_context* ctx, int, sqlite3_value** argv) {
    const auto* needle = static_cast<const unsigned char*>(sqlite3_value_blob(argv[0]));
    const int needle_size = sqlite3_value_bytes(argv[0]);
    const auto* haystack = static_cast<const unsigned char*>(sqlite3_value_blob(argv[1]));
    const int haystack_size = sqlite3_value_bytes(argv[1]);
    int matched = 0;
    for (int i = 0; i < haystack_size && matched < needle_size; ++i) {
        if (haystack[i] == needle[matched]) ++matched;
    }
    sqlite3_result_int(ctx, matched == needle_size ? 1 : 0);
}

// The three local hours hour-1 .. hour+1 as a UTC clock-time test on 'HH:MM' text: `x BETWEEN lo AND hi`, or
// `x NOT BETWEEN lo AND hi` when the window crosses UTC midnight (then lo..hi is the gap outside the window).
struct UtcWindow {
    std::string lo;
    std::string hi;
    bool outside{false};
};

UtcWindow utc_window(int hour, int utc_offset_seconds) {
    constexpr int day_minutes = 1440;
    const auto minute_of_day = [&](int local_hour) {
        const int utc_minutes = (local_hour * 60) - (utc_offset_seconds / 60);
        return ((utc_minutes % day_minutes) + day_minutes) % day_minutes;
    };
    const auto clock_text = [](int minute) {
        char text[8];
        std::snprintf(text, sizeof text, "%02d:%02d", minute / 60, minute % 60);
        return std::string(text);
    };
    const int first = minute_of_day(hour - 1);
    const int last = (minute_of_day(hour + 2) + day_minutes - 1) % day_minutes;  // last minute inside the window
    if (first <= last) return {clock_text(first), clock_text(last), false};
    return {clock_text(last + 1), clock_text(first - 1), true};
}

// Same normalisation as core::Query::normalized() (trim every isspace, then lower-case), so the
// stored key matches what get_usage_counts() is later called with. SQL trim() strips only ' '.
std::string normalize_usage_query(const std::string& query_text) {
    const auto is_space = [](unsigned char c) { return std::isspace(c) != 0; };
    const auto first = std::find_if_not(query_text.begin(), query_text.end(), is_space);
    const auto last = std::find_if_not(query_text.rbegin(), query_text.rend(), is_space).base();
    const std::string trimmed = first < last ? std::string(first, last) : std::string();
    return utils::FuzzyMatcher::to_lower(trimmed);
}

// Rows written by older builds were lower-cased by SQLite (ASCII only), so "Über" never matches "über".
bool renormalize_usage_queries(sqlite3* db) {
    sqlite3_stmt* select = nullptr;
    sqlite3_stmt* update = nullptr;
    const bool prepared =
        sqlite3_prepare_v2(db, "SELECT id, query, query_norm FROM usage_events;", -1, &select, nullptr) == SQLITE_OK &&
        sqlite3_prepare_v2(db, "UPDATE usage_events SET query_norm = ?1 WHERE id = ?2;", -1, &update, nullptr) ==
            SQLITE_OK;
    bool ok = prepared;
    int select_rc = SQLITE_DONE;
    while (ok && (select_rc = sqlite3_step(select)) == SQLITE_ROW) {
        const unsigned char* query = sqlite3_column_text(select, 1);
        const unsigned char* stored = sqlite3_column_text(select, 2);
        const char* query_text = query ? reinterpret_cast<const char*>(query) : "";
        const std::string norm = normalize_usage_query(query_text);
        if (stored && norm == reinterpret_cast<const char*>(stored)) continue;

        sqlite3_bind_text(update, 1, norm.c_str(), static_cast<int>(norm.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int64(update, 2, sqlite3_column_int64(select, 0));
        ok = sqlite3_step(update) == SQLITE_DONE;
        sqlite3_reset(update);
    }
    sqlite3_finalize(select);
    sqlite3_finalize(update);
    // A read error ends the loop early; fail so the migration rolls back instead of recording a partial re-fold.
    return ok && select_rc == SQLITE_DONE;
}

}  // namespace

Database::Database(std::string db_path) : db_path_(std::move(db_path)) {
    if (db_path_.empty()) {
        db_path_ = default_db_path();
        no_data_dir_ = db_path_ == ":memory:";
    }
}

Database::~Database() { close(); }

std::string Database::default_db_path() {
    const std::filesystem::path base = utils::xdg_user_dir("XDG_DATA_HOME", std::filesystem::path(".local") / "share");
    // No /tmp or cwd fallback: a DB planted there could inject exec lines. open() says so when it uses memory.
    if (base.empty()) return ":memory:";
    return (base / "nexus" / "nexus.db").string();
}

bool validate_migrations(const std::vector<Migration>& migrations) {
    if (migrations.empty()) {
        NEXUS_LOG_ERROR("Migration list is empty.");
        return false;
    }
    for (size_t i = 0; i < migrations.size(); ++i) {
        int expected_version = static_cast<int>(i + 1);
        if (migrations[i].version != expected_version) {
            NEXUS_LOG_ERROR("Migration list validation failed: migration at index " + std::to_string(i) +
                            " has version " + std::to_string(migrations[i].version) + ", expected " +
                            std::to_string(expected_version));
            return false;
        }
        if (migrations[i].sql.empty() && !migrations[i].step) {
            NEXUS_LOG_ERROR("Migration list validation failed: migration at index " + std::to_string(i) + " (version " +
                            std::to_string(migrations[i].version) + ") has both empty SQL and null step function.");
            return false;
        }
    }
    return true;
}

int get_schema_version(sqlite3* db) {
    if (!db) return -1;
    const char* sql = "SELECT COALESCE(MAX(version), 0) FROM schema_version;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return -1;
    }
    int rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return -1;
    }
    int version = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    return version;
}

const std::vector<Migration>& default_migrations() {
    // clang-format off
    static const std::vector<Migration> migrations = {
        {
            1,
            "baseline schema",
            R"(
                CREATE TABLE IF NOT EXISTS applications (
                    id TEXT PRIMARY KEY,
                    name TEXT NOT NULL,
                    generic_name TEXT,
                    comment TEXT,
                    exec TEXT NOT NULL,
                    icon TEXT,
                    desktop_file TEXT NOT NULL,
                    categories TEXT,
                    keywords TEXT,
                    terminal INTEGER DEFAULT 0
                );

                CREATE TABLE IF NOT EXISTS usage_events (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    app_id TEXT NOT NULL,
                    query TEXT,
                    timestamp DATETIME DEFAULT CURRENT_TIMESTAMP
                );

                CREATE TABLE IF NOT EXISTS query_history (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    query TEXT NOT NULL,
                    selected_id TEXT,
                    provider_id TEXT,
                    timestamp DATETIME DEFAULT CURRENT_TIMESTAMP
                );

                CREATE INDEX IF NOT EXISTS idx_usage_app_id ON usage_events(app_id);
            )"
        },
        {
            2,
            "file index",
            R"(
                CREATE TABLE IF NOT EXISTS files (
                    path TEXT PRIMARY KEY,
                    name TEXT NOT NULL,
                    name_lower TEXT NOT NULL,
                    is_dir INTEGER NOT NULL DEFAULT 0,
                    is_root INTEGER NOT NULL DEFAULT 0
                );
            )"
        },
        {
            3,
            "normalized usage query for query-conditioned ranking",
            R"(
                ALTER TABLE usage_events ADD COLUMN query_norm TEXT NOT NULL DEFAULT '';
                UPDATE usage_events SET query_norm = lower(trim(query));
                CREATE INDEX IF NOT EXISTS idx_usage_query_norm ON usage_events(query_norm, app_id);
            )"
        },
        {
            4,
            "covering usage index including timestamp for recency lookups",
            R"(
                CREATE INDEX IF NOT EXISTS idx_usage_query_norm_ts ON usage_events(query_norm, app_id, timestamp);
                DROP INDEX IF EXISTS idx_usage_query_norm;
            )"
        },
        {
            5,
            "re-normalize usage queries with unicode case folding",
            "",
            renormalize_usage_queries
        }
    };
    // clang-format on
    return migrations;
}

namespace {

bool bootstrap_schema(sqlite3* db) {
    const char* bootstrap_sql = R"(
        CREATE TABLE IF NOT EXISTS schema_version (
            version INTEGER PRIMARY KEY
        );
    )";
    char* err_msg = nullptr;
    int rc = sqlite3_exec(db, bootstrap_sql, nullptr, nullptr, &err_msg);
    if (rc != SQLITE_OK) {
        NEXUS_LOG_ERROR("Failed to bootstrap schema_version table: " +
                        std::string(err_msg ? err_msg : "unknown error"));
        if (err_msg) sqlite3_free(err_msg);
        return false;
    }
    return true;
}

}  // namespace

bool run_migrations(sqlite3* db, const std::vector<Migration>& migrations, std::string* error) {
    // sqlite's own message is gone after ROLLBACK, so each failure names its reason here first.
    auto fail = [error](std::string reason) {
        if (error) *error = std::move(reason);
        return false;
    };
    if (!db) {
        NEXUS_LOG_ERROR("run_migrations called with null database handle");
        return fail("no database handle");
    }

    if (!validate_migrations(migrations)) {
        return false;
    }

    if (!bootstrap_schema(db)) {
        return fail(sqlite3_errmsg(db));
    }

    int current_version = get_schema_version(db);
    if (current_version < 0) {
        NEXUS_LOG_ERROR("Failed to query schema version from database: " + std::string(sqlite3_errmsg(db)));
        return fail(sqlite3_errmsg(db));
    }

    int max_known_version = migrations.back().version;

    if (current_version > max_known_version) {
        NEXUS_LOG_ERROR("Database schema version (" + std::to_string(current_version) +
                        ") is newer than newest supported migration version (" + std::to_string(max_known_version) +
                        "). Aborting.");
        return fail("its schema is newer than this Nexus");
    }

    for (const auto& migration : migrations) {
        if (migration.version <= current_version) {
            continue;
        }

        char* err_msg = nullptr;
        int rc = sqlite3_exec(db, "BEGIN IMMEDIATE;", nullptr, nullptr, &err_msg);
        if (rc != SQLITE_OK) {
            NEXUS_LOG_ERROR("Failed to begin immediate transaction for migration " + std::to_string(migration.version) +
                            ": " + (err_msg ? err_msg : "unknown error"));
            const std::string reason = err_msg ? err_msg : "unknown error";
            if (err_msg) sqlite3_free(err_msg);
            return fail(reason);
        }

        // Re-read current schema version inside transaction to handle races
        int version_in_tx = get_schema_version(db);
        if (version_in_tx < 0) {
            NEXUS_LOG_ERROR("Failed to query schema version inside transaction for migration " +
                            std::to_string(migration.version) + ": " + std::string(sqlite3_errmsg(db)));
            const std::string reason = sqlite3_errmsg(db);
            sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
            return fail(reason);
        }

        if (version_in_tx >= migration.version) {
            sqlite3_exec(db, "COMMIT;", nullptr, nullptr, nullptr);
            current_version = version_in_tx;
            continue;
        }

        if (!migration.sql.empty()) {
            rc = sqlite3_exec(db, migration.sql.c_str(), nullptr, nullptr, &err_msg);
            if (rc != SQLITE_OK) {
                NEXUS_LOG_ERROR("Failed to execute SQL for migration " + std::to_string(migration.version) + ": " +
                                (err_msg ? err_msg : "unknown error"));
                const std::string reason = err_msg ? err_msg : "unknown error";
                if (err_msg) sqlite3_free(err_msg);
                sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
                return fail("upgrade " + std::to_string(migration.version) + " failed: " + reason);
            }
        }

        if (migration.step) {
            if (!migration.step(db)) {
                NEXUS_LOG_ERROR("Step function failed for migration " + std::to_string(migration.version));
                std::string reason = "upgrade " + std::to_string(migration.version) + " failed";
                if (sqlite3_errcode(db) != SQLITE_OK) reason += ": " + std::string(sqlite3_errmsg(db));
                sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
                return fail(reason);
            }
        }

        std::string record_sql =
            "INSERT INTO schema_version (version) VALUES (" + std::to_string(migration.version) + ");";
        rc = sqlite3_exec(db, record_sql.c_str(), nullptr, nullptr, &err_msg);
        if (rc != SQLITE_OK) {
            NEXUS_LOG_ERROR("Failed to record schema version " + std::to_string(migration.version) + ": " +
                            (err_msg ? err_msg : "unknown error"));
            const std::string reason = err_msg ? err_msg : "unknown error";
            if (err_msg) sqlite3_free(err_msg);
            sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
            return fail(reason);
        }

        rc = sqlite3_exec(db, "COMMIT;", nullptr, nullptr, &err_msg);
        if (rc != SQLITE_OK) {
            NEXUS_LOG_ERROR("Failed to commit migration " + std::to_string(migration.version) + ": " +
                            (err_msg ? err_msg : "unknown error"));
            const std::string reason = err_msg ? err_msg : "unknown error";
            if (err_msg) sqlite3_free(err_msg);
            sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
            return fail(reason);
        }

        current_version = migration.version;
        std::string description;
        if (!migration.description.empty()) description = " (" + migration.description + ")";
        NEXUS_LOG_INFO("Applied database migration " + std::to_string(migration.version) + description);
    }

    return true;
}

namespace internal {
void set_database_migrations_for_testing(Database& db, std::vector<Migration> migrations) {
    std::lock_guard<std::mutex> lock(db.mutex_);
    db.custom_migrations_ = std::move(migrations);
}
}  // namespace internal

utils::Status Database::open(MemoryFallback fallback) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_) return {};

    std::string reason;  // why try_open_path failed, for the refusal or the fallback message
    auto try_open_path = [this, &reason](const std::string& path) -> bool {
        if (path != ":memory:") {
            std::filesystem::path p(path);
            if (p.has_parent_path()) {
                std::error_code ec;
                std::filesystem::create_directories(p.parent_path(), ec);
                if (ec) {
                    reason = ec.message();
                    return false;
                }
            }
        }
        int rc = sqlite3_open(path.c_str(), &db_);
        if (rc == SQLITE_OK) {
            sqlite3_busy_timeout(db_, 5000);
            int function_flags = SQLITE_UTF8 | SQLITE_DETERMINISTIC;
#ifdef SQLITE_INNOCUOUS
            function_flags |= SQLITE_INNOCUOUS;
#endif
            if (sqlite3_create_function(db_, "nexus_subsequence", 2, function_flags, nullptr, subsequence_sql, nullptr,
                                        nullptr) != SQLITE_OK) {
                NEXUS_LOG_WARN("Could not register the file search function: " + std::string(sqlite3_errmsg(db_)));
            }
            // A file this user can't write still opens, read-only, and would then drop every write without a word.
            // Same for a folder it can't write: sqlite can't create the journal there, so every write fails later.
            if (sqlite3_db_readonly(db_, "main") == 1) {
                reason = "the file is read-only";
            } else if (path != ":memory:" && !directory_writable(path)) {
                reason = "its folder is not writable";
            } else {
                return true;
            }
            sqlite3_close(db_);
            db_ = nullptr;
            return false;
        }
        reason = "out of memory";
        if (db_) {
            reason = sqlite3_errmsg(db_);
            sqlite3_close(db_);
            db_ = nullptr;
        }
        return false;
    };

    auto finish_open = [this](const std::string& path) -> utils::Status {
        std::string reason;
        if (!init_schema(&reason)) {
            if (reason.empty()) reason = "its schema could not be set up";
            sqlite3_close(db_);
            db_ = nullptr;
            return utils::Status::error("can't use the database " + path + ": " + reason);
        }
        sqlite3_busy_timeout(db_, 250);
        return {};
    };

    persistence_ = {};
    // A database that never opened keeps its reason so the start notice can show it.
    open_error_ = {};
    auto remember_failure = [this](utils::Status failure) {
        open_error_ = failure;
        return failure;
    };
    utils::Status unusable;
    if (no_data_dir_) {
        unusable = utils::Status::error("can't find the database: HOME and XDG_DATA_HOME are unset or relative");
    } else if (db_path_ == ":memory:" && fallback == MemoryFallback::refuse) {
        // Asked for memory on purpose, but this caller needs the changes saved on disk.
        unusable = utils::Status::error("can't keep changes: this database lives only in memory");
    } else if (!try_open_path(db_path_)) {
        unusable = utils::Status::error("can't open the database " + db_path_ + ": " + reason);
    } else {
        NEXUS_LOG_DEBUG("Opened database at " + db_path_);
        const utils::Status ready = finish_open(db_path_);
        if (ready) return ready;
        unusable = ready;  // corrupt file or newer schema
    }
    if (fallback == MemoryFallback::refuse) return remember_failure(unusable);

    // Never fall back to cwd or /tmp: a planted DB there could inject exec lines.
    NEXUS_LOG_WARN(unusable.message() + "; using an in-memory database");
    if (try_open_path(":memory:")) {
        const utils::Status memory = finish_open(":memory:");
        if (!memory) {
            // the DB is closed again: report the original problem, not a stale "using memory" state
            return remember_failure(
                utils::Status::error(unusable.message() + "; the in-memory fallback failed too: " + memory.message()));
        }
        persistence_ = unusable;
        return memory;
    }

    NEXUS_LOG_ERROR("Failed to initialize any SQLite database backend.");
    return remember_failure(utils::Status::error("can't open any SQLite database, not even one in memory"));
}

utils::Status Database::open_error() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return open_error_;
}

utils::Status Database::persistence() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return persistence_;
}

void Database::close() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

int Database::schema_version() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!db_) return 0;
    int v = get_schema_version(db_);
    return v < 0 ? 0 : v;
}

bool Database::init_schema(std::string* error) {
    if (!db_) return false;
    const auto& migrations = custom_migrations_.has_value() ? *custom_migrations_ : default_migrations();
    return run_migrations(db_, migrations, error);
}

bool Database::save_applications(const std::vector<DesktopEntry>& entries) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!db_) return false;

    sqlite3_exec(db_, "BEGIN TRANSACTION;", nullptr, nullptr, nullptr);
    // A full snapshot: apps uninstalled since the last save must not come back from the cache at next start.
    if (sqlite3_exec(db_, "DELETE FROM applications;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        NEXUS_LOG_ERROR("Failed to clear applications table: " + std::string(sqlite3_errmsg(db_)));
        sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
        return false;
    }

    const char* insert_sql = R"(
        INSERT OR REPLACE INTO applications (
            id, name, generic_name, comment, exec, icon, desktop_file, categories, keywords, terminal
        ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?);
    )";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, insert_sql, -1, &stmt, nullptr) != SQLITE_OK) {
        NEXUS_LOG_ERROR("Failed to prepare statement for save_applications: " + std::string(sqlite3_errmsg(db_)));
        sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
        return false;
    }

    for (const auto& entry : entries) {
        sqlite3_bind_text(stmt, 1, entry.id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, entry.name.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, entry.generic_name.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 4, entry.comment.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 5, entry.exec.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 6, entry.icon.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 7, entry.desktop_file.c_str(), -1, SQLITE_TRANSIENT);

        std::string cats = join_strings(entry.categories, ';');
        sqlite3_bind_text(stmt, 8, cats.c_str(), -1, SQLITE_TRANSIENT);

        std::string keys = join_strings(entry.keywords, ';');
        sqlite3_bind_text(stmt, 9, keys.c_str(), -1, SQLITE_TRANSIENT);

        sqlite3_bind_int(stmt, 10, entry.terminal ? 1 : 0);

        if (sqlite3_step(stmt) != SQLITE_DONE) {
            NEXUS_LOG_WARN("Failed inserting application: " + entry.id);
        }
        sqlite3_reset(stmt);
    }

    sqlite3_finalize(stmt);
    sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, nullptr);
    return true;
}

std::vector<DesktopEntry> Database::load_applications() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<DesktopEntry> results;
    if (!db_) return results;

    const char* select_sql = R"(
        SELECT id, name, generic_name, comment, exec, icon, desktop_file, categories, keywords, terminal
        FROM applications;
    )";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, select_sql, -1, &stmt, nullptr) != SQLITE_OK) {
        NEXUS_LOG_ERROR("Failed to load applications: " + std::string(sqlite3_errmsg(db_)));
        return results;
    }

    auto get_text = [](sqlite3_stmt* s, int col) -> std::string {
        const unsigned char* val = sqlite3_column_text(s, col);
        return val ? reinterpret_cast<const char*>(val) : "";
    };

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        DesktopEntry entry;
        entry.id = get_text(stmt, 0);
        entry.name = get_text(stmt, 1);
        entry.generic_name = get_text(stmt, 2);
        entry.comment = get_text(stmt, 3);
        entry.exec = get_text(stmt, 4);
        entry.icon = get_text(stmt, 5);
        entry.desktop_file = get_text(stmt, 6);
        entry.categories = split_string(get_text(stmt, 7), ';');
        entry.keywords = split_string(get_text(stmt, 8), ';');
        entry.terminal = sqlite3_column_int(stmt, 9) != 0;
        results.push_back(std::move(entry));
    }

    sqlite3_finalize(stmt);
    return results;
}

namespace {

bool step_file_entry(sqlite3_stmt* stmt, const FileEntry& e) {
    const std::string lower = utils::FuzzyMatcher::to_lower(e.name);
    sqlite3_bind_text(stmt, 1, e.path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, e.name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, lower.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 4, e.is_dir ? 1 : 0);
    sqlite3_bind_int(stmt, 5, e.is_root ? 1 : 0);
    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_reset(stmt);
    return ok;
}

}  // namespace

bool Database::replace_files(const std::vector<FileEntry>& entries) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!db_) return false;

    if (sqlite3_exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        NEXUS_LOG_ERROR("Failed to start file index transaction: " + std::string(sqlite3_errmsg(db_)));
        return false;
    }
    sqlite3_stmt* stmt = nullptr;
    bool ok = sqlite3_exec(db_, "DELETE FROM files;", nullptr, nullptr, nullptr) == SQLITE_OK &&
              sqlite3_prepare_v2(
                  db_, "INSERT OR IGNORE INTO files (path, name, name_lower, is_dir, is_root) VALUES (?, ?, ?, ?, ?);",
                  -1, &stmt, nullptr) == SQLITE_OK;
    for (size_t i = 0; ok && i < entries.size(); ++i) {
        ok = step_file_entry(stmt, entries[i]);
    }
    if (stmt) sqlite3_finalize(stmt);

    if (ok && sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, nullptr) == SQLITE_OK) return true;
    NEXUS_LOG_ERROR("Failed to replace file index: " + std::string(sqlite3_errmsg(db_)));
    sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
    return false;
}

bool Database::apply_file_changes(const std::vector<std::string>& removed_trees,
                                  const std::vector<FileEntry>& upserts) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!db_) return false;

    if (sqlite3_exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        NEXUS_LOG_ERROR("Failed to start file update transaction: " + std::string(sqlite3_errmsg(db_)));
        return false;
    }
    sqlite3_stmt* del = nullptr;
    sqlite3_stmt* ins = nullptr;
    // Subtree = the path itself plus keys in ["path/", "path0"): '0' is the character after '/', so no LIKE escaping.
    bool ok =
        sqlite3_prepare_v2(db_, "DELETE FROM files WHERE path = ?1 OR (path >= ?1 || '/' AND path < ?1 || '0');", -1,
                           &del, nullptr) == SQLITE_OK &&
        sqlite3_prepare_v2(db_,
                           "INSERT INTO files (path, name, name_lower, is_dir, is_root) VALUES (?1, ?2, ?3, ?4, ?5) "
                           "ON CONFLICT(path) DO UPDATE SET name = ?2, name_lower = ?3, is_dir = ?4;",
                           -1, &ins, nullptr) == SQLITE_OK;
    for (size_t i = 0; ok && i < removed_trees.size(); ++i) {
        sqlite3_bind_text(del, 1, removed_trees[i].c_str(), -1, SQLITE_TRANSIENT);
        ok = sqlite3_step(del) == SQLITE_DONE;
        sqlite3_reset(del);
    }
    for (size_t i = 0; ok && i < upserts.size(); ++i) ok = step_file_entry(ins, upserts[i]);
    if (del) sqlite3_finalize(del);
    if (ins) sqlite3_finalize(ins);

    if (ok && sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, nullptr) == SQLITE_OK) return true;
    NEXUS_LOG_ERROR("Failed to update file index: " + std::string(sqlite3_errmsg(db_)));
    sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
    return false;
}

std::vector<FileEntry> Database::find_files(const std::string& pattern) {
    std::vector<FileEntry> results;
    if (pattern.empty()) return results;

    const std::string lower = utils::FuzzyMatcher::to_lower(pattern);

    std::lock_guard<std::mutex> lock(mutex_);
    if (!db_) return results;

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_,
                           "SELECT path, name, is_dir, is_root FROM files WHERE nexus_subsequence(?1, name_lower);", -1,
                           &stmt, nullptr) != SQLITE_OK) {
        NEXUS_LOG_ERROR("Failed to query file index: " + std::string(sqlite3_errmsg(db_)));
        return results;
    }
    sqlite3_bind_text(stmt, 1, lower.c_str(), static_cast<int>(lower.size()), SQLITE_TRANSIENT);
    auto text = [&](int col) {
        const unsigned char* v = sqlite3_column_text(stmt, col);
        return v ? std::string(reinterpret_cast<const char*>(v)) : std::string();
    };
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        results.push_back({text(0), text(1), sqlite3_column_int(stmt, 2) != 0, sqlite3_column_int(stmt, 3) != 0});
    }
    sqlite3_finalize(stmt);
    return results;
}

bool Database::record_usage(const std::string& app_id, const std::string& query_text, std::int64_t at) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!db_) return false;

    const std::string norm = normalize_usage_query(query_text);

    // datetime(NULL, 'unixepoch') is NULL, so `at` = 0 falls back to the current time.
    const char* sql = "INSERT INTO usage_events (app_id, query, query_norm, timestamp) "
                      "VALUES (?, ?, ?, COALESCE(datetime(?, 'unixepoch'), CURRENT_TIMESTAMP));";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;

    sqlite3_bind_text(stmt, 1, app_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, query_text.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, norm.c_str(), -1, SQLITE_TRANSIENT);
    if (at > 0) {
        sqlite3_bind_int64(stmt, 4, at);
    } else {
        sqlite3_bind_null(stmt, 4);
    }

    bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);
    return ok;
}

std::unordered_map<std::string, Database::UsageStat> Database::get_usage_counts(const std::string& query, int hour,
                                                                                int utc_offset_seconds) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::unordered_map<std::string, UsageStat> counts;
    if (!db_) return counts;

    // A past query counts if it is a prefix of `query` or starts with it; both halves use the (query_norm, app_id)
    // index (a range scan, an IN list of prefixes). shortcut: `query` must already be lower-case/trimmed
    // (Query::normalized); only its first 64 bytes are checked as prefixes.
    const size_t n = std::min<size_t>(query.size(), 64);
    // "Near the hour" is a fixed 3 h window in UTC clock time, compared as 'HH:MM' text so each row costs one
    // substr (parsing a date per row cost far more). It wraps midnight when the window start is after its end.
    // With no hour, the window params are NULL and no event counts as near.
    const std::string lo_param = "?" + std::to_string(n + 2);
    const std::string hi_param = "?" + std::to_string(n + 3);
    const UtcWindow window = utc_window(hour, utc_offset_seconds);
    const std::string between = window.outside ? " NOT BETWEEN " : " BETWEEN ";
    std::string sql = "SELECT app_id, COUNT(*), CAST(strftime('%s', MAX(timestamp)) AS INTEGER), "
                      "SUM(CASE WHEN substr(timestamp, 12, 5)" +
                      between + lo_param + " AND " + hi_param +
                      " THEN 1 ELSE 0 END) FROM usage_events "
                      "WHERE (query_norm >= ?1 AND query_norm < ?1 || char(1114111))";
    if (n > 0) {
        sql += " OR query_norm IN (?2";
        for (size_t i = 1; i < n; ++i) sql += ",?" + std::to_string(i + 2);
        sql += ")";
    }
    sql += " GROUP BY app_id;";
    sqlite3_stmt* stmt = nullptr;
    if (query.empty() || sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) return counts;
    sqlite3_bind_text(stmt, 1, query.c_str(), -1, SQLITE_TRANSIENT);
    for (size_t i = 1; i <= n; ++i)
        sqlite3_bind_text(stmt, static_cast<int>(i + 1), query.c_str(), static_cast<int>(i), SQLITE_TRANSIENT);

    if (hour >= 0) {
        sqlite3_bind_text(stmt, static_cast<int>(n + 2), window.lo.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, static_cast<int>(n + 3), window.hi.c_str(), -1, SQLITE_TRANSIENT);
    } else {
        sqlite3_bind_null(stmt, static_cast<int>(n + 2));
        sqlite3_bind_null(stmt, static_cast<int>(n + 3));
    }

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const unsigned char* id = sqlite3_column_text(stmt, 0);
        if (id) {
            counts[reinterpret_cast<const char*>(id)] = {sqlite3_column_int(stmt, 1), sqlite3_column_int64(stmt, 2),
                                                         sqlite3_column_int(stmt, 3)};
        }
    }
    sqlite3_finalize(stmt);
    return counts;
}

bool Database::record_query(const std::string& query_text, const std::string& selected_id,
                            const std::string& provider_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!db_) return false;

    const char* sql = "INSERT INTO query_history (query, selected_id, provider_id) VALUES (?, ?, ?);";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;

    sqlite3_bind_text(stmt, 1, query_text.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, selected_id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, provider_id.c_str(), -1, SQLITE_TRANSIENT);

    bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);
    return ok;
}

}  // namespace nexus::index

namespace nexus::index {

utils::Status Database::clear_history(ClearedHistory& out) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!db_) return utils::Status::error("can't clear history: the database is not open");

    if (sqlite3_exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        return utils::Status::error("can't clear history in " + db_path_ + ": " + sqlite3_errmsg(db_));
    }
    ClearedHistory cleared;
    bool ok = sqlite3_exec(db_, "DELETE FROM usage_events;", nullptr, nullptr, nullptr) == SQLITE_OK;
    if (ok) cleared.usage_events = sqlite3_changes(db_);
    ok = ok && sqlite3_exec(db_, "DELETE FROM query_history;", nullptr, nullptr, nullptr) == SQLITE_OK;
    if (ok) cleared.queries = sqlite3_changes(db_);
    if (!ok || sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        const std::string reason = sqlite3_errmsg(db_);
        sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
        return utils::Status::error("can't clear history in " + db_path_ + ": " + reason);
    }
    // Rewrite the file so no free page (from this or any earlier delete) keeps old query text.
    cleared.file_compacted = sqlite3_exec(db_, "VACUUM;", nullptr, nullptr, nullptr) == SQLITE_OK;
    if (!cleared.file_compacted)
        NEXUS_LOG_WARN(std::string("VACUUM after history clear failed: ") + sqlite3_errmsg(db_));
    out = cleared;
    return {};
}

}  // namespace nexus::index
