#include "nexus/index/app_indexer.hpp"
#include "nexus/utils/logger.hpp"
#include "nexus/utils/xdg.hpp"
#include <algorithm>
#include <unordered_set>
#include <cstdlib>
#include <sstream>
#include <sys/inotify.h>

namespace nexus::index {

namespace {

namespace fs = std::filesystem;

// Real app trees are 2-3 levels deep with a handful of folders; the caps stop a symlink into a huge tree
// (vendor -> /usr/share) from slowing the scan, indexing junk and eating the shared inotify watch budget.
constexpr size_t max_scan_depth = 8;
constexpr size_t max_scan_dirs = 256;

// Real paths of the applications dirs, worked out once per scan.
std::vector<std::string> canonical_roots(const std::vector<fs::path>& dirs) {
    std::vector<std::string> roots;
    for (const auto& dir : dirs) {
        std::error_code ec;
        const auto real = fs::canonical(dir, ec);
        if (!ec) roots.push_back(real.string());
    }
    return roots;
}

// True when `dir` is an applications dir or a folder above one (applications/loop -> ..).
bool holds_a_root(const std::string& dir, const std::vector<std::string>& roots) {
    const std::string prefix = dir.ends_with('/') ? dir : dir + "/";
    return std::any_of(roots.begin(), roots.end(),
                       [&](const std::string& root) { return root == dir || root.starts_with(prefix); });
}

// Walks `root` following directory symlinks and calls visit(entry) for each file and each folder it enters;
// visit returns false to stop the walk. A folder is not entered when it is its own ancestor (loop), leads back
// into an applications dir, or a cap is hit. Never throws.
template <typename Visit>
std::error_code walk_tree(const fs::path& root, const std::vector<std::string>& roots, Visit visit) {
    std::error_code ec;
    fs::recursive_directory_iterator it(
        root, fs::directory_options::skip_permission_denied | fs::directory_options::follow_directory_symlink, ec),
        end;
    if (ec) return ec;

    // chain[d] = real path of the directory that holds entries at depth d; chain[0] is the root.
    std::vector<std::string> chain{fs::canonical(root, ec).string()};
    ec.clear();
    size_t entered = 0;
    bool capped = false;
    for (; !ec && it != end; it.increment(ec)) {
        const auto& entry = *it;
        chain.resize(static_cast<size_t>(it.depth()) + 1);
        std::error_code dir_ec;
        if (!entry.is_directory(dir_ec)) {
            if (!visit(entry)) break;
            continue;
        }

        const std::string real = fs::canonical(entry.path(), dir_ec).string();
        const bool on_chain = std::find(chain.begin(), chain.end(), real) != chain.end();
        const bool leads_back = !dir_ec && (on_chain || holds_a_root(real, roots));
        if (leads_back) NEXUS_LOG_DEBUG("Not scanning " + entry.path().string() + ": it loops back into the scan");
        if (dir_ec || leads_back || chain.size() >= max_scan_depth) {
            it.disable_recursion_pending();
            continue;
        }
        if (entered == max_scan_dirs) {
            if (!capped) {
                NEXUS_LOG_WARN("Stopped descending into " + root.string() + " after " + std::to_string(max_scan_dirs) +
                               " folders; a symlink there may point at a large tree");
            }
            capped = true;
            it.disable_recursion_pending();
            continue;
        }
        ++entered;
        chain.push_back(real);
        if (!visit(entry)) break;
    }
    return ec;
}

}  // namespace

AppIndexer::AppIndexer(std::shared_ptr<Database> db, std::optional<std::vector<std::filesystem::path>> directories)
    : db_(std::move(db)), directories_(std::move(directories)) {}

AppIndexer::~AppIndexer() { stop_watching(); }

std::vector<std::filesystem::path> AppIndexer::directories() const {
    return directories_ ? *directories_ : get_default_app_directories();
}

std::vector<std::filesystem::path> AppIndexer::get_default_app_directories() {
    std::vector<std::filesystem::path> dirs;
    std::unordered_set<std::string> seen;

    auto add_dir = [&](const std::filesystem::path& p) {
        std::error_code ec;
        if (std::filesystem::exists(p, ec) && std::filesystem::is_directory(p, ec)) {
            std::string canonical = std::filesystem::canonical(p, ec).string();
            if (!canonical.empty() && seen.insert(canonical).second) {
                dirs.push_back(p);
            }
        }
    };

    // 1. User local applications
    const std::filesystem::path data_home = utils::xdg_user_dir("XDG_DATA_HOME", ".local/share");
    if (!data_home.empty()) add_dir(data_home / "applications");

    // 2. XDG_DATA_DIRS
    const char* xdg_data_dirs = std::getenv("XDG_DATA_DIRS");
    if (xdg_data_dirs && *xdg_data_dirs) {
        std::istringstream ss(xdg_data_dirs);
        std::string token;
        while (std::getline(ss, token, ':')) {
            // A relative entry would resolve against the cwd and could index a planted .desktop file.
            if (std::filesystem::path(token).is_absolute()) {
                add_dir(std::filesystem::path(token) / "applications");
            }
        }
    } else {
        // Fallbacks
        add_dir("/usr/local/share/applications");
        add_dir("/usr/share/applications");
    }

    // Snap and Flatpak applications
    add_dir("/var/lib/snapd/desktop/applications");
    add_dir("/var/lib/flatpak/exports/share/applications");

    const std::filesystem::path home = utils::home_dir();
    if (!home.empty()) add_dir(home / ".local" / "share" / "flatpak" / "exports" / "share" / "applications");

    return dirs;
}

size_t AppIndexer::rebuild_index() {
    std::lock_guard<std::mutex> rebuild_lock(rebuild_mutex_);
    std::vector<DesktopEntry> new_apps;
    std::unordered_set<std::string> seen_ids;

    auto dirs = directories();
    const auto roots = canonical_roots(dirs);
    NEXUS_LOG_INFO("Scanning " + std::to_string(dirs.size()) + " application directories...");

    for (const auto& dir : dirs) {
        // Non-throwing walk: a vanishing directory mid-scan ends this directory's scan, not the others.
        const std::error_code ec = walk_tree(dir, roots, [&](const fs::directory_entry& entry) {
            std::error_code file_ec;
            if (!entry.is_regular_file(file_ec) || entry.path().extension() != ".desktop") return true;
            const std::string id = DesktopEntry::desktop_id(entry.path(), dir);
            if (seen_ids.count(id)) {
                return true;  // earlier directories (e.g. user overrides) have priority
            }

            auto parsed = DesktopEntry::parse(entry.path(), dir);
            if (!parsed) {
                NEXUS_LOG_WARN("Unparseable desktop file, not masking lower-priority copies: " + entry.path().string());
                return true;
            }
            seen_ids.insert(id);  // hidden/no-display overrides claim the ID too, masking system copies
            if (parsed->is_valid_application()) new_apps.push_back(std::move(*parsed));
            return true;
        });
        if (ec) NEXUS_LOG_WARN("Scan of " + dir.string() + " stopped: " + ec.message());
    }

    NEXUS_LOG_INFO("Discovered " + std::to_string(new_apps.size()) + " applications.");

    if (db_ && db_->is_open()) {
        db_->save_applications(new_apps);
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        applications_ = std::make_shared<const std::vector<DesktopEntry>>(std::move(new_apps));
        return applications_->size();
    }
}

// Watches every app directory and all directories below it (rebuild_index() scans recursively, and
// applications/kde/foo.desktop has id kde-foo). Failed/limit-hit watches just mean slower pickup via rebuild.
void AppIndexer::watch_directories() {
    using AddResult = utils::FsWatcher::AddResult;
    const auto dirs = directories();
    const auto roots = canonical_roots(dirs);
    for (const auto& configured : dirs) {
        std::error_code ec;
        // FsWatcher never follows symlinks, but the scan does: watch the real directory (dotfiles-linked app dirs).
        auto dir = fs::canonical(configured, ec);
        if (ec) dir = configured;
        const AddResult added = watcher_->add_watch(dir.string());
        if (added == AddResult::LimitReached) return;
        if (added != AddResult::Ok) continue;
        // Symlinked subfolders are watched through their real path, since the watcher itself never follows links.
        // The scan's caps bound the watch count too; past the system limit no further watch can succeed.
        ec = walk_tree(dir, roots, [&](const fs::directory_entry& entry) {
            std::error_code entry_ec;
            if (!entry.is_directory(entry_ec)) return true;
            const auto real = fs::canonical(entry.path(), entry_ec);
            if (entry_ec) return true;
            return watcher_->add_watch(real.string()) != AddResult::LimitReached;
        });
        // A cut-short walk only leaves some folders unwatched; the next rebuild walks again.
        if (ec) NEXUS_LOG_DEBUG("Watching " + dir.string() + " stopped early: " + ec.message());
        if (watcher_->limit_reached()) return;
    }
}

bool AppIndexer::start_watching() {
    stop_watching();
    auto rebuild = [this]() {
        // Watch first, scan second: a directory created while we scan raises another event instead of being missed.
        watch_directories();
        rebuild_index();
    };
    constexpr size_t no_watch_cap = 0;
    watcher_ = std::make_unique<utils::FsWatcher>(
        [rebuild](const std::vector<utils::FsEvent>& events) {
            for (const auto& ev : events) {
                // Installers write via rename (IN_MOVED_TO), so the .desktop name alone decides for those.
                const bool is_desktop = ev.name.size() > 8 && ev.name.ends_with(".desktop");
                // Only a plain non-.desktop file that still exists is irrelevant; anything else may be a folder,
                // a symlink to one, or one just removed (inotify sets no IN_ISDIR for symlinks).
                std::error_code ec;
                const bool plain_other_file = fs::is_regular_file(fs::path(ev.dir) / ev.name, ec);
                if (is_desktop || !plain_other_file) {
                    rebuild();
                    return;
                }
            }
        },
        rebuild, no_watch_cap,
        IN_CLOSE_WRITE);  // a file created empty and written later, or edited in place, raises no other event
    if (!watcher_->start(false)) {
        watcher_.reset();
        return false;
    }
    watch_directories();
    return true;
}

void AppIndexer::stop_watching() {
    if (watcher_) watcher_->stop();  // join before release: the thread calls back into this object
    watcher_.reset();
}

size_t AppIndexer::initialize() {
    if (db_ && db_->is_open()) {
        auto cached = db_->load_applications();
        if (!cached.empty()) {
            NEXUS_LOG_INFO("Loaded " + std::to_string(cached.size()) + " applications from database cache.");
            std::lock_guard<std::mutex> lock(mutex_);
            applications_ = std::make_shared<const std::vector<DesktopEntry>>(std::move(cached));
            return applications_->size();
        }
    }

    return rebuild_index();
}

std::shared_ptr<const std::vector<DesktopEntry>> AppIndexer::get_applications() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return applications_;
}

}  // namespace nexus::index
