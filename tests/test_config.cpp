#include "nexus/core/config_manager.hpp"
#include "check.hpp"
#include <iostream>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <iterator>
#include <optional>
#include <cstdlib>
#include <csignal>
#include <sys/resource.h>
#include <unistd.h>

static std::string read_all(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

// Files a save leaves next to its target while it writes ("<name>.tmp-..."); none may survive a save.
static int temp_files_in(const std::filesystem::path& dir) {
    int count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        if (entry.path().filename().string().find(".tmp-") != std::string::npos) ++count;
    }
    return count;
}

int main() {
    using namespace nexus::core;

    namespace fs = std::filesystem;
    const std::string pid = std::to_string(getpid());
    fs::path temp_config_file = fs::temp_directory_path() / ("nexus_test_config_" + pid + ".json");
    fs::remove(temp_config_file);

    // Test 0: defaults never include the process working directory (it would get indexed).
    // Defaults come from the constructor, so chdir first; the config file is a temp path (never ~/.config/nexus).
    const fs::path work = fs::temp_directory_path() / ("nexus_cfg_cwd_" + pid);
    const fs::path old_cwd = fs::current_path();
    fs::create_directories(work);
    fs::current_path(work);

    ConfigManager config(temp_config_file.string());
    const std::string cwd = fs::current_path().string();
    for (const auto& d : config.get_search_directories()) assert(d != cwd);

    fs::current_path(old_cwd);
    fs::remove_all(work);

    // Test 1: Default state is true
    assert(!config.load(temp_config_file.string()));  // nothing saved yet, so the defaults stay
    assert(config.is_ctrl_np_navigation_enabled() == true);

    // Test 2: Disable Ctrl+N/P navigation and verify persistence
    assert(config.set_ctrl_np_navigation_enabled(false));
    assert(config.is_ctrl_np_navigation_enabled() == false);

    // Reload from file to ensure it was written and parsed correctly
    assert(config.load(temp_config_file.string()));
    assert(config.is_ctrl_np_navigation_enabled() == false);

    // Test 3: Re-enable Ctrl+N/P navigation and verify persistence
    assert(config.set_ctrl_np_navigation_enabled(true));
    assert(config.is_ctrl_np_navigation_enabled() == true);

    assert(config.load(temp_config_file.string()));
    assert(config.is_ctrl_np_navigation_enabled() == true);

    // Test 4: Global shortcut persists; invalid strings are rejected and leave it unchanged
    assert(config.set_shortcut("Ctrl+Shift+K"));
    assert(config.get_shortcut() == "Ctrl+Shift+K");
    assert(!config.set_shortcut("Space"));
    assert(config.get_shortcut() == "Ctrl+Shift+K");
    assert(config.load(temp_config_file.string()));
    assert(config.get_shortcut() == "Ctrl+Shift+K");
    assert(config.is_ctrl_np_navigation_enabled() == true);
    assert(config.set_shortcut("Alt+Space"));

    // Test 5: file exclusions default to the built-in list and survive a save/load round trip
    assert(config.get_file_exclusions() == ConfigManager::default_file_exclusions());
    assert(config.get_file_exclusions().size() == 10);
    assert(config.set_ctrl_np_navigation_enabled(true));  // forces a save
    assert(config.load(temp_config_file.string()));
    assert(config.get_file_exclusions() == ConfigManager::default_file_exclusions());

    // Test 6: custom list is read; names that are paths or contain quote/backslash are dropped
    {
        std::ofstream(temp_config_file) << "{\n  \"file_exclusions\": [\n    \"vendor\",\n    \"bad\\\\name\",\n"
                                           "    \"a/b\",\n    \"x\\\"y\",\n    \"tmp\"\n  ]\n}\n";
    }
    assert(config.load(temp_config_file.string()));
    assert((config.get_file_exclusions() == std::vector<std::string>{"vendor", "tmp"}));

    // Test 7: an explicit empty list means "exclude nothing"
    std::ofstream(temp_config_file) << "{\n  \"file_exclusions\": []\n}\n";
    assert(config.load(temp_config_file.string()));
    assert(config.get_file_exclusions().empty());

    // Test 8: malformed JSON logs an error and falls back to defaults (nothing from the file leaks in)
    std::ofstream(temp_config_file)
        << "{\n  \"enable_ctrl_np_navigation\": false,\n  \"global_shortcut\": \"Ctrl+K\"\n";  // unterminated
    assert(!config.load(temp_config_file.string()));
    assert(config.is_ctrl_np_navigation_enabled() == true);
    assert(config.get_shortcut() == "Alt+Space");
    assert(config.get_file_exclusions() == ConfigManager::default_file_exclusions());
    std::ofstream(temp_config_file) << "[1, 2]";  // valid JSON, wrong shape
    assert(!config.load(temp_config_file.string()));

    // Test 9: one-line arrays parse
    std::ofstream(temp_config_file) << "{\"file_exclusions\": [\"a\", \"b\"], \"search_directories\": [\"/tmp\"]}";
    assert(config.load(temp_config_file.string()));
    assert((config.get_file_exclusions() == std::vector<std::string>{"a", "b"}));
    assert((config.get_search_directories() == std::vector<std::string>{"/tmp"}));

    // Test 10: keys absent from the file reset to defaults instead of keeping the last load
    std::ofstream(temp_config_file) << "{\"enable_ctrl_np_navigation\": false}";
    assert(config.load(temp_config_file.string()));
    assert(config.is_ctrl_np_navigation_enabled() == false);
    std::ofstream(temp_config_file) << "{}";
    assert(config.load(temp_config_file.string()));
    assert(config.is_ctrl_np_navigation_enabled() == true);
    assert(config.get_file_exclusions() == ConfigManager::default_file_exclusions());

    // Test 11: directories with quote/backslash round-trip through save/load
    const fs::path odd = fs::temp_directory_path() / ("nexus_cfg_odd\\\"dir_" + pid);
    fs::create_directories(odd);
    assert(config.add_search_directory(odd.string()));
    assert(config.load(temp_config_file.string()));
    auto dirs = config.get_search_directories();
    assert(std::find(dirs.begin(), dirs.end(), fs::canonical(odd).string()) != dirs.end());
    fs::remove_all(odd);

    // Test 12: a file in the old writer's format (unescaped, one item per line) still loads
    std::ofstream(temp_config_file)
        << "{\n  \"enable_ctrl_np_navigation\": false,\n  \"global_shortcut\": \"Ctrl+Shift+K\",\n"
           "  \"search_directories\": [\n    \"/tmp\",\n    \"/usr\"\n  ],\n"
           "  \"file_exclusions\": [\n    \"node_modules\"\n  ]\n}\n";
    assert(config.load(temp_config_file.string()));
    assert(!config.is_ctrl_np_navigation_enabled());
    assert(config.get_shortcut() == "Ctrl+Shift+K");
    assert((config.get_search_directories() == std::vector<std::string>{"/tmp", "/usr"}));
    assert((config.get_file_exclusions() == std::vector<std::string>{"node_modules"}));

    // Test 13: a 0.3.0 file with an unescaped backslash path still loads (lenient unknown escape)
    std::ofstream(temp_config_file)
        << "{\n  \"enable_ctrl_np_navigation\": false,\n  \"global_shortcut\": \"Ctrl+Shift+K\",\n"
           "  \"search_directories\": [\n    \"/srv/my\\dir\",\n    \"/srv/data\"\n  ],\n"
           "  \"file_exclusions\": [\n    \"foo\"\n  ]\n}\n";
    assert(config.load(temp_config_file.string()));
    assert(!config.is_ctrl_np_navigation_enabled());
    assert((config.get_search_directories() == std::vector<std::string>{"/srv/my\\dir", "/srv/data"}));

    // Test 14: a file that still cannot be parsed is kept aside before save() overwrites it
    const std::string broken = "{\"global_shortcut\": \"Ctrl+Shift+K\", \"search_directories\": [\"/srv/data\"";
    const fs::path backup = temp_config_file.string() + ".malformed";
    fs::remove(backup);
    std::ofstream(temp_config_file) << broken;
    assert(!config.load(temp_config_file.string()));
    assert(config.add_search_directory(fs::temp_directory_path().string()));  // save() rewrites the file
    {
        std::ifstream in(backup);
        assert(std::string(std::istreambuf_iterator<char>(in), {}) == broken);
    }
    fs::remove(backup);

    // Test 15: history_enabled defaults to on when absent (old config), and round-trips through save()/load()
    std::ofstream(temp_config_file) << "{\n  \"global_shortcut\": \"Alt+Space\"\n}\n";
    assert(config.load(temp_config_file.string()));
    assert(config.is_history_enabled());
    assert(config.set_history_enabled(false));  // saves
    assert(config.load(temp_config_file.string()));
    assert(!config.is_history_enabled());
    assert(config.set_history_enabled(true));
    assert(config.load(temp_config_file.string()) && config.is_history_enabled());
    std::ofstream(temp_config_file) << "{\"history_enabled\": false}";
    assert(config.load(temp_config_file.string()) && !config.is_history_enabled());
    std::ofstream(temp_config_file) << "{\"history_enabled\": \"no\"}";  // wrong type -> default
    assert(config.load(temp_config_file.string()) && config.is_history_enabled());

    // Test 16: theme defaults to dark (old config), round-trips, and falls back to dark on bad values
    using nexus::utils::ThemeMode;
    std::ofstream(temp_config_file) << "{\n  \"global_shortcut\": \"Alt+Space\"\n}\n";
    assert(config.load(temp_config_file.string()) && config.get_theme() == ThemeMode::Dark);
    assert(config.set_theme(ThemeMode::System));  // saves
    assert(config.load(temp_config_file.string()) && config.get_theme() == ThemeMode::System);
    assert(config.set_theme(ThemeMode::Light));
    assert(config.load(temp_config_file.string()) && config.get_theme() == ThemeMode::Light);
    std::ofstream(temp_config_file) << "{\"theme\": \"solarized\"}";  // unknown name -> default
    assert(config.load(temp_config_file.string()) && config.get_theme() == ThemeMode::Dark);
    std::ofstream(temp_config_file) << "{\"theme\": 3}";  // wrong type -> default
    assert(config.load(temp_config_file.string()) && config.get_theme() == ThemeMode::Dark);
    std::ofstream(temp_config_file) << "{\"theme\": \"light\"}";
    assert(config.load(temp_config_file.string()) && config.get_theme() == ThemeMode::Light);
    std::ofstream(temp_config_file) << "{}";  // absent after a light load -> back to default, not stale
    assert(config.load(temp_config_file.string()) && config.get_theme() == ThemeMode::Dark);

    // Test 17: result_count default, round trip, clamping, invalid values
    std::ofstream(temp_config_file) << "{}";
    assert(config.load(temp_config_file.string()) && config.get_result_count() == 7);
    assert(config.set_result_count(12));  // saves
    assert(config.load(temp_config_file.string()) && config.get_result_count() == 12);
    assert(config.set_result_count(500));
    assert(config.get_result_count() == ConfigManager::kMaxResultCount);
    assert(config.set_result_count(0));
    assert(config.get_result_count() == ConfigManager::kMinResultCount);
    std::ofstream(temp_config_file) << "{\"result_count\": 99}";
    assert(config.load(temp_config_file.string()) && config.get_result_count() == ConfigManager::kMaxResultCount);
    std::ofstream(temp_config_file) << "{\"result_count\": -4}";
    assert(config.load(temp_config_file.string()) && config.get_result_count() == ConfigManager::kMinResultCount);
    std::ofstream(temp_config_file) << "{\"result_count\": 99999999999999999999}";  // overflow
    assert(config.load(temp_config_file.string()) && config.get_result_count() == ConfigManager::kMaxResultCount);
    std::ofstream(temp_config_file) << "{\"result_count\": \"9\"}";  // wrong type -> default
    assert(config.load(temp_config_file.string()) && config.get_result_count() == 7);
    std::ofstream(temp_config_file) << "{\"result_count\": 7.5}";  // not an integer -> default
    assert(config.load(temp_config_file.string()) && config.get_result_count() == 7);

    // Test 18: disabled_providers default, toggle, round trip, wrong types, unknown ids kept
    std::ofstream(temp_config_file) << "{}";
    assert(config.load(temp_config_file.string()) && config.is_provider_enabled("shell"));
    assert(config.set_provider_enabled("shell", false));  // saves
    assert(config.set_provider_enabled("shell", false));  // idempotent
    assert(config.set_provider_enabled("future-plugin", false));
    assert(config.load(temp_config_file.string()));
    assert(!config.is_provider_enabled("shell") && !config.is_provider_enabled("future-plugin"));
    assert(config.is_provider_enabled("files"));
    assert(config.set_provider_enabled("shell", true));
    assert(config.load(temp_config_file.string()) && config.is_provider_enabled("shell"));
    assert(!config.is_provider_enabled("future-plugin"));
    std::ofstream(temp_config_file) << "{\"disabled_providers\": \"files\"}";  // wrong type -> none disabled
    assert(config.load(temp_config_file.string()) && config.is_provider_enabled("files"));
    std::ofstream(temp_config_file) << "{\"disabled_providers\": [3, \"\", \"files\"]}";  // junk items skipped
    assert(config.load(temp_config_file.string()) && !config.is_provider_enabled("files") &&
           config.is_provider_enabled("shell"));
    std::ofstream(temp_config_file) << "{}";  // absent after a load -> back to all enabled
    assert(config.load(temp_config_file.string()) && config.is_provider_enabled("files"));

    // Test 19: set_file_exclusions saves, drops invalid names and duplicates
    assert(config.set_file_exclusions({"vendor", "a/b", "vendor", "bad\"q", "tmp"}));
    assert((config.get_file_exclusions() == std::vector<std::string>{"vendor", "tmp"}));
    assert(config.load(temp_config_file.string()));
    assert((config.get_file_exclusions() == std::vector<std::string>{"vendor", "tmp"}));
    assert(config.set_file_exclusions({}));
    assert(config.load(temp_config_file.string()) && config.get_file_exclusions().empty());

    // Test 17: clipboard_retention defaults to 50, is clamped, and survives a save by another setter
    std::ofstream(temp_config_file) << "{}";
    assert(config.load(temp_config_file.string()) && config.get_clipboard_retention() == 50);
    std::ofstream(temp_config_file) << "{\"clipboard_retention\": 5}";
    assert(config.load(temp_config_file.string()) && config.get_clipboard_retention() == 5);
    assert(config.set_history_enabled(true));  // rewrites the file
    assert(config.load(temp_config_file.string()) && config.get_clipboard_retention() == 5);
    std::ofstream(temp_config_file) << "{\"clipboard_retention\": 0}";
    assert(config.load(temp_config_file.string()) && config.get_clipboard_retention() == 1);
    std::ofstream(temp_config_file) << "{\"clipboard_retention\": 99999999999999}";
    assert(config.load(temp_config_file.string()) && config.get_clipboard_retention() == 1000);
    std::ofstream(temp_config_file) << "{\"clipboard_retention\": \"ten\"}";
    assert(config.load(temp_config_file.string()) && config.get_clipboard_retention() == 50);

    // No usable per-user config dir: planted files in cwd are ignored, nothing is written to cwd or /tmp.
    {
        const fs::path planted_dir = fs::temp_directory_path() / ("nexus_config_planted_" + pid);
        const fs::path abs_home = fs::temp_directory_path() / ("nexus_config_home_" + pid);
        fs::remove_all(planted_dir);
        fs::remove_all(abs_home);
        fs::create_directories(planted_dir);
        const fs::path saved_cwd = fs::current_path();
        fs::current_path(planted_dir);
        // The old cwd fallback, and where XDG_CONFIG_HOME=rel or HOME=. would resolve if honoured.
        const fs::path planted[] = {".nexus_config.json", fs::path("rel") / "nexus" / "config.json",
                                    fs::path(".config") / "nexus" / "config.json"};
        const std::string payload = "{\"result_count\": 13}";
        for (const auto& p : planted) {
            if (p.has_parent_path()) fs::create_directories(p.parent_path());
            std::ofstream(p) << payload;
        }
        const fs::path home_file = planted_dir / "home_is_a_file";
        std::ofstream(home_file) << "x";
        const auto entries_before = std::distance(fs::directory_iterator(planted_dir), fs::directory_iterator{});
        const bool tmp_existed = fs::exists("/tmp/nexus");

        std::optional<std::string> saved_home;
        std::optional<std::string> saved_xdg;
        if (const char* v = std::getenv("HOME")) saved_home = v;
        if (const char* v = std::getenv("XDG_CONFIG_HOME")) saved_xdg = v;
        unsetenv("HOME");
        unsetenv("XDG_CONFIG_HOME");
        CHECK_EQ(ConfigManager::resolve_config_path(), std::string());

        // Relative values count as unset.
        setenv("XDG_CONFIG_HOME", "rel", 1);
        CHECK_EQ(ConfigManager::resolve_config_path(), std::string());
        setenv("HOME", ".", 1);
        CHECK_EQ(ConfigManager::resolve_config_path(), std::string());
        // Default search dirs come from HOME too: none may be relative (cwd would get indexed).
        const ConfigManager rel_home((planted_dir / "absent.json").string());
        for (const auto& d : rel_home.get_search_directories()) CHECK_EQ(fs::path(d).is_absolute(), true);
        unsetenv("XDG_CONFIG_HOME");
        CHECK_EQ(ConfigManager::resolve_config_path(), std::string());

        // Search dirs from the file are normalised like add_search_directory, and the file is left untouched.
        {
            const fs::path root = fs::temp_directory_path() / ("nexus_config_norm_" + pid);
            fs::remove_all(root);  // a crashed run with the same pid would make the symlink below throw
            fs::create_directories(root / "a");
            fs::create_directories(root / "b");
            fs::create_directory_symlink(root / "a", root / "link");
            const std::string a = fs::canonical(root / "a").string();
            const std::string b = fs::canonical(root / "b").string();
            const std::string missing = fs::canonical(root).string() + "/later";
            const fs::path cfg = root / "config.json";
            const std::string text = "{\"search_directories\": [\"" + a + "/\", \"" + root.string() + "/a/../b\", \"" +
                                     root.string() + "/link\", \"" + a + "\", \"" + missing + "/\", \"" +
                                     root.string() + "/link/sub\"]}";
            std::ofstream(cfg) << text;
            ConfigManager norm(cfg.string());
            const std::vector<std::string> want{a, b, missing, a + "/sub"};
            assert(norm.get_search_directories() == want);
            CHECK_EQ(read_all(cfg), text);

            // The raw form written in the file still removes its normalised entry, even for missing folders.
            assert(norm.remove_search_directory(missing + "/"));
            assert(norm.remove_search_directory(root.string() + "/link/sub"));
            const std::vector<std::string> left{a, b};
            assert(norm.get_search_directories() == left);

            // A relative entry resolves against HOME, not the cwd (planted_dir here); without a usable HOME it
            // stays as written.
            fs::create_directories(root / "Documents");
            const std::string documents = fs::canonical(root / "Documents").string();
            const fs::path relative_cfg = root / "relative.json";
            const std::string relative_text = "{\"search_directories\": [\"Documents\"]}";
            std::ofstream(relative_cfg) << relative_text;
            setenv("HOME", root.c_str(), 1);
            ConfigManager relative(relative_cfg.string());
            const std::vector<std::string> in_home{documents};
            assert(relative.get_search_directories() == in_home);
            assert(relative.remove_search_directory("Documents"));  // saves, so the file is written again below
            std::ofstream(relative_cfg) << relative_text;
            setenv("HOME", ".", 1);
            const ConfigManager relative_no_home(relative_cfg.string());
            const std::vector<std::string> as_written{"Documents"};
            assert(relative_no_home.get_search_directories() == as_written);
            fs::remove_all(root);
        }

        // `~` search dirs are skipped (not kept relative) when HOME is relative or unset.
        {
            const fs::path cfg = fs::temp_directory_path() / ("nexus_config_tilde_" + pid + ".json");
            std::ofstream(cfg) << "{\"search_directories\": [\"~/docs\", \"/tmp\"]}";
            const ConfigManager tilde(cfg.string());
            const auto tilde_dirs = tilde.get_search_directories();
            CHECK_EQ(tilde_dirs.size(), size_t(1));
            CHECK_EQ(tilde_dirs[0], std::string("/tmp"));
            ConfigManager adder((planted_dir / "absent2.json").string());
            assert(!adder.add_search_directory("~"));
            unsetenv("HOME");
            const ConfigManager no_home(cfg.string());
            CHECK_EQ(no_home.get_search_directories().size(), size_t(1));
            setenv("HOME", ".", 1);
            fs::remove(cfg);
        }

        // A relative XDG_CONFIG_HOME falls back to an absolute HOME.
        setenv("XDG_CONFIG_HOME", "rel", 1);
        setenv("HOME", abs_home.c_str(), 1);
        CHECK_EQ(ConfigManager::resolve_config_path(), (abs_home / ".config" / "nexus" / "config.json").string());
        unsetenv("XDG_CONFIG_HOME");

        // HOME that is a regular file: the config dir cannot be created.
        setenv("HOME", home_file.c_str(), 1);
        CHECK_EQ(ConfigManager::resolve_config_path(), std::string());
        unsetenv("HOME");

        ConfigManager unusable(ConfigManager::resolve_config_path());
        CHECK_EQ(unusable.get_result_count() == 13, false);
        assert(!unusable.save());

        // Unwritable path: save fails and does not fall back to cwd.
        ConfigManager unwritable((planted_dir / "missing_dir" / "x.json").string());
        const nexus::utils::Status unwritable_status = unwritable.save();
        assert(!unwritable_status);
        assert(unwritable_status.message().find("missing_dir") != std::string::npos);
        assert(unwritable_status.message().find("No such file or directory") != std::string::npos);

        for (const auto& p : planted) CHECK_EQ(fs::file_size(p), payload.size());
        CHECK_EQ(fs::exists("/tmp/nexus"), tmp_existed);
        CHECK_EQ(std::distance(fs::directory_iterator(planted_dir), fs::directory_iterator{}), entries_before);

        if (saved_home) setenv("HOME", saved_home->c_str(), 1);
        if (saved_xdg) setenv("XDG_CONFIG_HOME", saved_xdg->c_str(), 1);
        fs::current_path(saved_cwd);
        fs::remove_all(planted_dir);
        fs::remove_all(abs_home);
    }

    // A setter whose save fails says why and keeps the old value, so Settings can show the stored one.
    {
        const fs::path dir = fs::temp_directory_path() / ("nexus_config_unsaved_" + pid);
        fs::create_directories(dir);
        ConfigManager unsaved((dir / "missing_dir" / "config.json").string());
        auto names_file = [](const nexus::utils::Status& s) {
            return !s && s.message().find("missing_dir") != std::string::npos;
        };
        assert(names_file(unsaved.set_theme(nexus::utils::ThemeMode::Light)));
        CHECK_EQ(unsaved.get_theme() == nexus::utils::ThemeMode::Dark, true);
        assert(names_file(unsaved.set_history_enabled(false)));
        CHECK_EQ(unsaved.is_history_enabled(), true);
        assert(names_file(unsaved.set_ctrl_np_navigation_enabled(false)));
        CHECK_EQ(unsaved.is_ctrl_np_navigation_enabled(), true);
        assert(names_file(unsaved.set_result_count(12)));
        CHECK_EQ(unsaved.get_result_count(), ConfigManager::kDefaultResultCount);
        assert(names_file(unsaved.set_provider_enabled("shell", false)));
        CHECK_EQ(unsaved.is_provider_enabled("shell"), true);
        assert(names_file(unsaved.set_file_exclusions({"vendor"})));
        assert(unsaved.get_file_exclusions() == ConfigManager::default_file_exclusions());
        fs::remove_all(dir);
    }

    // A save replaces the file in one step but keeps its permission bits, and a symlinked config (dotfiles)
    // stays a symlink: the real file next to its own folder is replaced.
    {
        const fs::path dir = fs::temp_directory_path() / ("nexus_config_replace_" + pid);
        fs::remove_all(dir);
        fs::create_directories(dir / "dotfiles");
        const fs::path real = dir / "dotfiles" / "config.json";
        const fs::path link = dir / "config.json";
        std::ofstream(real) << "{}";
        const auto user_only = fs::perms::owner_read | fs::perms::owner_write;
        fs::permissions(real, user_only);
        fs::create_symlink(real, link);
        ConfigManager linked(link.string());
        assert(linked.set_result_count(9));
        assert(fs::is_symlink(link));
        assert(read_all(real).find("\"result_count\": 9") != std::string::npos);
        CHECK_EQ(static_cast<int>(fs::status(real).permissions()), static_cast<int>(user_only));
        CHECK_EQ(temp_files_in(dir) + temp_files_in(dir / "dotfiles"), 0);

        // A dangling link (dotfiles not written yet) still points where the file belongs: it is created there.
        const fs::path fresh = dir / "dotfiles" / "fresh.json";
        const fs::path dangling = dir / "fresh.json";
        fs::create_symlink(fs::path("dotfiles") / "fresh.json", dangling);
        ConfigManager first_save(dangling.string());
        assert(first_save.set_result_count(7));
        assert(fs::is_symlink(dangling));
        assert(read_all(fresh).find("\"result_count\": 7") != std::string::npos);
        CHECK_EQ(temp_files_in(dir) + temp_files_in(dir / "dotfiles"), 0);

        // A link into a folder that does not exist fails the save and leaves the link alone.
        const fs::path nowhere = dir / "missing" / "config.json";
        const fs::path broken = dir / "broken.json";
        fs::create_symlink(nowhere, broken);
        ConfigManager no_folder(broken.string());
        assert(!no_folder.set_result_count(5));
        assert(fs::is_symlink(broken));
        CHECK_EQ(fs::read_symlink(broken).string(), nowhere.string());
        assert(!fs::exists(dir / "missing"));

        // Links that point at each other fail the save instead of replacing one of them with a file.
        fs::create_symlink(dir / "loop_b.json", dir / "loop_a.json");
        fs::create_symlink(dir / "loop_a.json", dir / "loop_b.json");
        ConfigManager looped((dir / "loop_a.json").string());
        assert(!looped.set_result_count(5));
        assert(fs::is_symlink(dir / "loop_a.json") && fs::is_symlink(dir / "loop_b.json"));
        CHECK_EQ(temp_files_in(dir) + temp_files_in(dir / "dotfiles"), 0);
        fs::remove_all(dir);
    }

    // The constructor keeps why its file could not be used, for the GUI to show once at start.
    {
        const fs::path dir = fs::temp_directory_path() / ("nexus_config_startup_" + pid);
        fs::remove_all(dir);
        fs::create_directories(dir);
        CHECK_EQ(bool(ConfigManager((dir / "absent.json").string()).load_status()), true);  // first start: quiet
        std::ofstream(dir / "good.json") << "{}";
        CHECK_EQ(bool(ConfigManager((dir / "good.json").string()).load_status()), true);
        std::ofstream(dir / "bad.json") << "{ oops";
        const ConfigManager bad((dir / "bad.json").string());
        const std::string& message = bad.load_status().message();
        assert(!bad.load_status());
        assert(message.find((dir / "bad.json").string()) != std::string::npos);
        assert(message.find((dir / "bad.json.malformed").string()) != std::string::npos);
        fs::remove_all(dir);
    }

    // Failures say why: the path and the system's reason, or what was wrong with the input.
    {
        namespace fs = std::filesystem;
        const fs::path dir = fs::temp_directory_path() / ("nexus_config_status_" + std::to_string(getpid()));
        fs::create_directories(dir);
        auto has = [](const nexus::utils::Status& s, const std::string& text) {
            return s.message().find(text) != std::string::npos;
        };

        ConfigManager manager((dir / "config.json").string());
        const auto missing = manager.load((dir / "absent.json").string());
        assert(!missing && has(missing, (dir / "absent.json").string()) && has(missing, "No such file or directory"));

        std::ofstream(dir / "bad.json") << "{ not json";
        const auto malformed = manager.load((dir / "bad.json").string());
        assert(!malformed && has(malformed, "bad.json") && has(malformed, ".malformed"));

        assert(!manager.load((dir / "config.json").string()));  // not written yet; switches the save path back
        const auto no_dir = manager.add_search_directory((dir / "nope").string());
        assert(!no_dir && has(no_dir, "no such directory"));
        std::ofstream(dir / "a_file") << "x";
        const auto not_dir = manager.add_search_directory((dir / "a_file").string());
        assert(!not_dir && has(not_dir, "not a directory"));
        const auto not_listed = manager.remove_search_directory((dir / "never_added").string());
        assert(!not_listed && has(not_listed, "never_added"));
        const auto bad_shortcut = manager.set_shortcut("not a shortcut");
        assert(!bad_shortcut && has(bad_shortcut, "not a shortcut"));
        assert(manager.add_search_directory(dir.string()));  // writes config.json in the temp dir

        // A directory that can't be checked says so, instead of claiming it doesn't exist. Root reads anything.
        if (geteuid() != 0) {
            fs::create_directories(dir / "locked" / "inner");
            fs::permissions(dir / "locked", fs::perms::none);
            const auto denied = manager.add_search_directory((dir / "locked" / "inner").string());
            fs::permissions(dir / "locked", fs::perms::owner_all);
            assert(!denied && has(denied, "inner") && has(denied, "Permission denied"));
        }

        // A soft file-size limit makes the write fail part-way, the way a full disk does. The saved file must
        // stay exactly as it was, and no half-written temp file may be left next to it.
        const fs::path saved_file = dir / "config.json";
        const std::string before = read_all(saved_file);
        assert(before.size() > 16);
        const auto dirs_before = manager.get_search_directories();
        fs::create_directories(dir / "extra");
        signal(SIGXFSZ, SIG_IGN);
        rlimit old_limit{};
        getrlimit(RLIMIT_FSIZE, &old_limit);
        rlimit tiny = old_limit;
        tiny.rlim_cur = 16;
        setrlimit(RLIMIT_FSIZE, &tiny);
        const auto too_big = manager.save();
        const auto shortcut_not_saved = manager.set_shortcut("Ctrl+Shift+K");
        const auto dir_not_added = manager.add_search_directory((dir / "extra").string());
        const auto dir_not_removed = manager.remove_search_directory(dir.string());
        setrlimit(RLIMIT_FSIZE, &old_limit);
        signal(SIGXFSZ, SIG_DFL);
        assert(!too_big && has(too_big, saved_file.string()) && has(too_big, "File too large"));
        CHECK_EQ(read_all(saved_file), before);
        CHECK_EQ(temp_files_in(dir), 0);

        // The setters that failed above kept the stored value, like every other setter.
        assert(!shortcut_not_saved && !dir_not_added && !dir_not_removed);
        CHECK_EQ(manager.get_shortcut(), std::string("Alt+Space"));
        assert(manager.get_search_directories() == dirs_before);

        fs::remove_all(dir);
    }

    // Cleanup
    std::filesystem::remove(temp_config_file);
    fs::remove(temp_config_file.string() + ".malformed.1");  // from Test 8's wrong-shape file

    std::cout << "All Config tests passed successfully!\n";
    return 0;
}
