#pragma once

#include "nexus/index/desktop_entry.hpp"
#include "nexus/index/file_entry.hpp"
#include "nexus/index/database_migrations.hpp"
#include "nexus/utils/status.hpp"
#include <cstdint>
#include <string>
#include <vector>
#include <unordered_map>
#include <memory>
#include <mutex>
#include <optional>

struct sqlite3;

namespace nexus::index {

class Database {
public:
    explicit Database(std::string db_path = "");
    ~Database();

    // The Status says why the database could not be used (corrupt file, schema newer than this build, ...).
    // By default an unusable file (read-only, in a read-only folder, corrupt, newer schema) or location is not an
    // error: the database falls back to memory and says why in the log and in persistence(). Callers that change
    // the data on disk refuse that fallback, so they never report work done on a throwaway copy.
    enum class MemoryFallback { allow, refuse };
    utils::Status open(MemoryFallback fallback = MemoryFallback::allow);
    // After open() fell back to memory: which file could not be used and why (nothing is saved). Ok otherwise.
    [[nodiscard]] utils::Status persistence() const;
    // Why the last open() left the database closed. Ok when it opened.
    [[nodiscard]] utils::Status open_error() const;
    void close();
    [[nodiscard]] bool is_open() const noexcept { return db_ != nullptr; }

    // Read current schema version (returns 0 when DB is closed, empty, or uninitialized)
    [[nodiscard]] int schema_version() const;

    // Application persistence
    bool save_applications(const std::vector<DesktopEntry>& entries);
    std::vector<DesktopEntry> load_applications();

    // replace_files swaps the whole file table in one transaction, holding the DB mutex only for it. find_files
    // returns a superset of the rows FuzzyMatcher accepts for `pattern` (byte subsequence of the folded name);
    // the caller filters and scores them.
    bool replace_files(const std::vector<FileEntry>& entries);
    std::vector<FileEntry> find_files(const std::string& pattern);
    // Incremental update in one transaction: first deletes every path in `removed_trees` together with everything
    // below it, then inserts or updates `upserts` (an existing row keeps its is_root flag). Used by FileWatcher.
    bool apply_file_changes(const std::vector<std::string>& removed_trees, const std::vector<FileEntry>& upserts);

    // Usage & ranking learning
    // `at` is the launch time in Unix seconds; 0 means now (tests pass a fixed time).
    bool record_usage(const std::string& app_id, const std::string& query_text, std::int64_t at = 0);
    // Usage per app_id in one query, only from past queries that are a prefix of `query` or start
    // with it (case/space-insensitive): event count and the newest event's time (Unix seconds, UTC).
    // Apps with no such events are absent. `hour` is a local hour of day (0-23) and `utc_offset_seconds` the local
    // zone's offset from UTC: near_hour_count is how many events happened within 1 h of that hour, wrapping
    // midnight (minute precision). -1 leaves it 0. shortcut: one offset for every event, so launches from before a
    // DST change shift by 1 h.
    struct UsageStat {
        int count{0};
        std::int64_t last_used{0};
        int near_hour_count{0};
    };
    std::unordered_map<std::string, UsageStat> get_usage_counts(const std::string& query, int hour = -1,
                                                                int utc_offset_seconds = 0);

    // Query history
    bool record_query(const std::string& query_text, const std::string& selected_id, const std::string& provider_id);

    // Deletes every usage_events and query_history row in one transaction (applications and files are untouched).
    // Fills `cleared` with the removed row counts; the Status says why when the database is closed or the delete
    // failed (nothing removed).
    struct ClearedHistory {
        int usage_events{0};
        int queries{0};
        bool file_compacted{false};  // VACUUM succeeded: old text is gone from free pages too
    };
    utils::Status clear_history(ClearedHistory& cleared);

    // ~/.local/share/nexus/nexus.db (or under $XDG_DATA_HOME); ":memory:" when there is no usable data dir
    static std::string default_db_path();

private:
    // Initialize tables and apply migrations (caller must hold mutex_)
    bool init_schema(std::string* error);

    std::string db_path_;      // the file asked for; stays the real path after a fallback so messages name it
    bool no_data_dir_{false};  // the default path was wanted, but HOME and XDG_DATA_HOME gave no usable dir
    utils::Status persistence_;
    utils::Status open_error_;
    sqlite3* db_{nullptr};
    mutable std::mutex mutex_;
    std::optional<std::vector<Migration>> custom_migrations_;

    friend void internal::set_database_migrations_for_testing(Database& db, std::vector<Migration> migrations);
};

}  // namespace nexus::index
