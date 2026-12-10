#include "nexus/index/app_indexer.hpp"
#include <cassert>
#include <cstdlib>
#include <fstream>
#include <atomic>
#include <string>
#include <thread>
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace nexus::index;

static void write_desktop(const fs::path& dir, const std::string& id, const std::string& name,
                          const std::string& extra = "") {
    fs::create_directories(dir);
    std::ofstream(dir / (id + ".desktop"))
        << "[Desktop Entry]\nType=Application\nName=" << name << "\nExec=" << id << "\n"
        << extra;
}

static const DesktopEntry* find(const std::vector<DesktopEntry>& apps, const std::string& id) {
    for (const auto& a : apps)
        if (a.id == id) return &a;
    return nullptr;
}

// Puts an env var back to its saved value, or removes it if it was unset.
static void restore_env(const char* name, const char* was_set, const std::string& value) {
    if (was_set) {
        setenv(name, value.c_str(), 1);
    } else {
        unsetenv(name);
    }
}

int main() {
    const fs::path root = fs::temp_directory_path() / ("nexus_app_indexer_" + std::to_string(getpid()));
    fs::remove_all(root);
    const fs::path user = root / "home" / "applications";  // XDG_DATA_HOME/applications
    const fs::path sys = root / "sys" / "applications";    // XDG_DATA_DIRS entry

    // Point every directory the indexer scans at the temp tree.
    const char* old_home = std::getenv("HOME");
    const char* old_xdh = std::getenv("XDG_DATA_HOME");
    const char* old_xdd = std::getenv("XDG_DATA_DIRS");
    const std::string s_home = old_home ? old_home : "";
    const std::string s_xdh = old_xdh ? old_xdh : "";
    const std::string s_xdd = old_xdd ? old_xdd : "";
    setenv("HOME", (root / "fakehome").c_str(), 1);
    setenv("XDG_DATA_HOME", (root / "home").c_str(), 1);
    setenv("XDG_DATA_DIRS", (root / "sys").c_str(), 1);

    write_desktop(sys, "plain", "Plain App");
    write_desktop(sys, "nodisplay", "No Display App", "NoDisplay=true\n");
    write_desktop(sys, "hidden", "Hidden App", "Hidden=true\n");
    write_desktop(sys, "dup", "System Dup");
    write_desktop(user, "dup", "User Dup");
    write_desktop(user, "useronly", "User Only");

    // Indexed, no DB: rebuild scans the filesystem
    AppIndexer indexer;
    size_t n = indexer.rebuild_index();
    auto snap = indexer.get_applications();
    const auto& apps = *snap;
    assert(n == apps.size());
    // Env redirects only some dirs (the indexer also scans hardcoded snap/flatpak ones), so just a lower bound.
    assert(n >= 3);
    assert(find(apps, "plain"));
    assert(find(apps, "useronly"));

    // NoDisplay / Hidden skipped
    assert(!find(apps, "nodisplay"));
    assert(!find(apps, "hidden"));

    // user override wins dedup
    const DesktopEntry* dup = find(apps, "dup");
    assert(dup && dup->name == "User Dup");

    // Removed files drop out of the index
    fs::remove_all(sys);
    fs::remove_all(user);
    indexer.rebuild_index();
    assert(!find(*indexer.get_applications(), "plain") && !find(*indexer.get_applications(), "dup"));
    // A snapshot taken before the rebuild is unchanged by it.
    assert(find(apps, "plain") && find(apps, "dup") && apps.size() == n);

    // Searches during a rebuild: concurrent rebuild_index() + get_applications() stay consistent.
    write_desktop(sys, "concurrent", "Concurrent App");
    indexer.rebuild_index();
    std::atomic<bool> done{false};
    std::thread rebuilder([&] {
        for (int i = 0; i < 20; ++i) assert(indexer.rebuild_index() >= 1);
        done = true;
    });
    while (!done) assert(find(*indexer.get_applications(), "concurrent"));
    rebuilder.join();

    // A relative XDG_DATA_DIRS entry is skipped: a planted ./share/applications must not be indexed.
    {
        const fs::path cwd = fs::current_path();
        fs::create_directories(root / "cwd");
        fs::current_path(root / "cwd");
        write_desktop(root / "cwd" / "share" / "applications", "planted", "Planted App");
        write_desktop(sys, "real", "Real App");
        setenv("XDG_DATA_DIRS", ("share:" + (root / "sys").string()).c_str(), 1);
        AppIndexer scan;
        scan.rebuild_index();
        assert(!find(*scan.get_applications(), "planted"));
        assert(find(*scan.get_applications(), "real"));

        // Relative HOME and XDG_DATA_HOME count as unset.
        setenv("XDG_DATA_HOME", "share", 1);
        setenv("HOME", ".", 1);
        scan.rebuild_index();
        assert(!find(*scan.get_applications(), "planted"));
        fs::current_path(cwd);
        fs::remove(sys / "real.desktop");
        setenv("XDG_DATA_HOME", (root / "home").c_str(), 1);
        setenv("HOME", (root / "fakehome").c_str(), 1);
        setenv("XDG_DATA_DIRS", (root / "sys").c_str(), 1);
    }

    // Explicit directory list (seam): exactly these dirs, hermetic regardless of host snap/flatpak.
    {
        write_desktop(sys, "plain", "Plain App");
        write_desktop(user, "dup", "User Dup");
        write_desktop(sys, "dup", "System Dup");
        AppIndexer exact(nullptr, std::vector<fs::path>{user, sys});
        assert(exact.rebuild_index() == 3);  // plain, dup, concurrent
        assert(find(*exact.get_applications(), "dup")->name == "User Dup");
        AppIndexer none(nullptr, std::vector<fs::path>{root / "missing"});
        assert(none.rebuild_index() == 0);
    }

    // Startup rescan: initialize() serves the stale cache; rebuild_index() (what main runs on its startup worker
    // thread) finds an app added while Nexus was off.
    {
        const fs::path dir = root / "rescan";
        write_desktop(dir, "old", "Old App");
        auto db = std::make_shared<Database>((root / "rescan.db").string());
        assert(db->open());
        {
            AppIndexer first(db, std::vector<fs::path>{dir});
            assert(first.rebuild_index() == 1);  // cache holds only "old"
        }
        write_desktop(dir, "fresh", "Fresh App");  // installed while "off"
        AppIndexer second(db, std::vector<fs::path>{dir});
        second.initialize();
        assert(!find(*second.get_applications(), "fresh"));  // cache-only first paint
        assert(second.rebuild_index() == 2);
        assert(find(*second.get_applications(), "fresh"));
    }

    // Filesystem errors never throw out of rebuild_index; apps in other dirs are still indexed.
    {
        const fs::path good = root / "fs_good", bad = root / "fs_bad";
        write_desktop(good, "goodapp", "Good App");
        write_desktop(bad / "locked", "lockedapp", "Locked App");
        write_desktop(bad, "badtop", "Bad Top");
        fs::permissions(bad / "locked", fs::perms::none);  // ignored when running as root: then it just scans fully
        std::ofstream(root / "notadir") << "x";
        AppIndexer err(nullptr, std::vector<fs::path>{root / "notadir", bad, root / "vanished", good});
        bool threw = false;
        try {
            err.rebuild_index();
        } catch (...) {
            threw = true;
        }
        fs::permissions(bad / "locked", fs::perms::owner_all);  // restore before asserts so cleanup works
        assert(!threw);
        assert(find(*err.get_applications(), "goodapp") && find(*err.get_applications(), "badtop"));
    }

    // Regression: an error inside operator++ (EMFILE opening a deep subdir; the iterator holds
    // one fd per level) used to throw out of the range-for. Now that dir stops and the next is scanned.
    {
        fs::path deep = root / "fs_deep";
        for (int i = 0; i < 30; ++i) deep /= "s";
        fs::create_directories(deep);
        const fs::path after = root / "fs_after";
        write_desktop(after, "afterapp", "After App");
        AppIndexer err(nullptr, std::vector<fs::path>{root / "fs_deep", after});

        rlimit old{};
        assert(getrlimit(RLIMIT_NOFILE, &old) == 0);
        const int probe = open("/dev/null", O_RDONLY);  // lowest free fd
        assert(probe >= 0);
        close(probe);
        rlimit low = old;
        low.rlim_cur = static_cast<rlim_t>(probe) + 8;  // rlim_max untouched so restoring needs no privilege
        assert(setrlimit(RLIMIT_NOFILE, &low) == 0);
        bool threw = false;
        try {
            err.rebuild_index();
        } catch (...) {
            threw = true;
        }
        assert(setrlimit(RLIMIT_NOFILE, &old) == 0);  // restore before any assert can abort
        assert(!threw);
        assert(find(*err.get_applications(), "afterapp"));
    }

    // A higher-priority hidden/no-display override masks the system copy; valid override replaces it;
    // a broken override does not mask.
    {
        const fs::path usr = root / "mask_user", sys = root / "mask_sys";
        for (const char* id : {"hid", "nod", "val", "brk", "keep"}) write_desktop(sys, id, std::string("Sys ") + id);
        write_desktop(usr, "hid", "U", "Hidden=true\n");
        write_desktop(usr, "nod", "U", "NoDisplay=true\n");
        write_desktop(usr, "val", "User Val");
        fs::create_directories(usr);
        std::ofstream(usr / "brk.desktop") << "[Desktop Entry]\nType=Link\n";
        AppIndexer m(nullptr, std::vector<fs::path>{usr, sys});
        assert(m.rebuild_index() == 3);
        const auto& apps = *m.get_applications();
        assert(!find(apps, "hid") && !find(apps, "nod"));
        assert(find(apps, "val") && find(apps, "val")->name == "User Val");
        assert(find(apps, "brk") && find(apps, "brk")->name == "Sys brk");
        assert(find(apps, "keep"));
        // bare Hidden=true file with no Name/Exec also masks
        std::ofstream(usr / "keep.desktop") << "[Desktop Entry]\nHidden=true\n";
        m.rebuild_index();
        assert(!find(*m.get_applications(), "keep"));
    }

    // Subdirectory files get a spec ID (kde/foo.desktop -> kde-foo), so same-stem files do not mask each other.
    {
        const fs::path usr = root / "id_user", sys = root / "id_sys";
        write_desktop(sys, "foo", "Top Foo");
        write_desktop(sys / "kde", "foo", "Kde Foo");
        write_desktop(sys / "a" / "b", "deep", "Deep");
        write_desktop(usr / "kde", "foo", "User Kde Foo");
        AppIndexer ids(nullptr, std::vector<fs::path>{usr, sys});
        assert(ids.rebuild_index() == 3);
        const auto& apps = *ids.get_applications();
        assert(find(apps, "foo") && find(apps, "foo")->name == "Top Foo");
        assert(find(apps, "kde-foo") && find(apps, "kde-foo")->name == "User Kde Foo");  // data-dir priority kept
        assert(find(apps, "a-b-deep"));

        // a hidden kde/foo.desktop hides kde-foo from lower dirs, never the unrelated top-level foo
        write_desktop(usr / "kde", "foo", "U", "Hidden=true\n");
        ids.rebuild_index();
        const auto& after = *ids.get_applications();
        assert(!find(after, "kde-foo"));
        assert(find(after, "foo") && find(after, "foo")->name == "Top Foo");
    }

    // Symlinked subfolders are indexed with the id of the path seen under the applications dir; loops, links
    // back above the applications dir and over-deep trees end the scan instead of hanging or widening it.
    {
        const fs::path apps = root / "sl_apps";
        const fs::path outside = root / "sl_outside";
        write_desktop(apps, "top", "Top");
        write_desktop(outside, "foo", "Vendor Foo");
        fs::create_directory_symlink(outside, apps / "vendor");
        fs::create_directory_symlink(outside, outside / "back");          // vendor/back -> vendor: a plain loop
        fs::create_directory_symlink(apps.parent_path(), apps / "loop");  // applications/loop -> ..
        fs::create_directory_symlink(apps, apps / "self");                // applications/self -> .

        fs::path deep = root / "sl_deep";  // 30 levels, far beyond any real app tree
        for (int i = 0; i < 30; ++i) deep /= "d";
        write_desktop(deep, "bottom", "Bottom");
        fs::create_directory_symlink(root / "sl_deep", apps / "deep");

        AppIndexer links(nullptr, std::vector<fs::path>{apps});
        links.rebuild_index();
        const auto& found = *links.get_applications();
        assert(find(found, "top"));
        assert(find(found, "vendor-foo") && find(found, "vendor-foo")->name == "Vendor Foo");
        assert(!find(found, "deep-d-d-d-d-d-d-d-d-d-d-d-d-d-d-d-d-d-d-d-d-d-d-d-d-d-d-d-d-d-d-bottom"));
        assert(!find(found, "vendor-back-foo"));
        assert(!find(found, "self-top"));
        assert(!find(found, "loop-sl_outside-foo"));  // the parent data dir is never scanned through the link
    }

    // A symlink to a wide tree stops being descended after a bounded number of folders.
    {
        const fs::path apps = root / "wide_apps";
        const fs::path wide = root / "wide_tree";
        for (int i = 0; i < 300; ++i) write_desktop(wide / ("d" + std::to_string(i)), "app", "App");
        fs::create_directories(apps);
        fs::create_directory_symlink(wide, apps / "wide");
        AppIndexer capped(nullptr, std::vector<fs::path>{apps});
        const size_t count = capped.rebuild_index();
        assert(count > 0);
        assert(count < 300);
    }

    // restore env
    restore_env("HOME", old_home, s_home);
    restore_env("XDG_DATA_HOME", old_xdh, s_xdh);
    restore_env("XDG_DATA_DIRS", old_xdd, s_xdd);
    fs::remove_all(root);
    return 0;
}
