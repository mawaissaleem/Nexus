#include "nexus/index/desktop_entry.hpp"
#include "nexus/core/executor.hpp"
#include <iostream>
#include <fstream>
#include <filesystem>
#include <cassert>
#include <cstdlib>
#include <chrono>
#include <thread>
#include <unistd.h>

int main() {
    using namespace nexus::index;
    using namespace nexus::core;

    const std::string pid = std::to_string(getpid());
    std::filesystem::path temp_dir = std::filesystem::temp_directory_path() / ("nexus_test_desktop_" + pid);
    std::filesystem::create_directories(temp_dir);
    std::filesystem::path test_desktop_file = temp_dir / "test_app.desktop";

    {
        std::ofstream out(test_desktop_file);
        out << "[Desktop Entry]\n"
            << "Type=Application\n"
            << "Name=Test Editor\n"
            << "GenericName=Text Editor\n"
            << "Comment=Edit text files\n"
            << "Exec=test-editor %F --new-window\n"
            << "Icon=test-editor\n"
            << "Categories=Development;TextEditor;\n"
            << "Keywords=code;text;editor;\n"
            << "Terminal=false\n"
            << "NoDisplay=false\n";
    }

    // Spec ID of a file in a subdirectory of the applications dir.
    std::filesystem::create_directories(temp_dir / "kde");
    std::ofstream(temp_dir / "kde" / "foo.desktop") << "[Desktop Entry]\nType=Application\nName=F\nExec=f\n";
    auto sub_entry = DesktopEntry::parse(temp_dir / "kde" / "foo.desktop", temp_dir);
    assert(sub_entry && sub_entry->id == "kde-foo");
    auto own_dir_entry = DesktopEntry::parse(temp_dir / "kde" / "foo.desktop");  // no apps dir: plain stem
    assert(own_dir_entry && own_dir_entry->id == "foo");
    assert(DesktopEntry::desktop_id("/a/applications/kde/foo.desktop", "/a/applications") == "kde-foo");
    assert(DesktopEntry::desktop_id("/a/applications/foo.desktop", "/a/applications") == "foo");

    auto parsed = DesktopEntry::parse(test_desktop_file);
    assert(parsed.has_value());
    assert(parsed->name == "Test Editor");
    assert(parsed->generic_name == "Text Editor");
    assert(parsed->comment == "Edit text files");
    assert(parsed->exec == "test-editor %F --new-window");
    assert(parsed->icon == "test-editor");
    assert(!parsed->terminal);
    assert(!parsed->no_display);
    assert(parsed->categories.size() == 2);
    assert(parsed->categories[0] == "Development");
    assert(parsed->keywords.size() == 3);
    assert(parsed->keywords[0] == "code");
    assert(parsed->is_valid_application());

    // Test exec string cleaning
    auto argv = Executor::parse_desktop_exec(parsed->exec);
    assert(argv && *argv == (std::vector<std::string>{"test-editor", "--new-window"}));

    // Regression: a malicious filename must not be interpreted by a shell.
    // A fake xdg-open goes first on PATH and records its first argument.
    const auto temp_root = std::filesystem::temp_directory_path() / ("nexus_test_injection_" + pid);
    std::filesystem::create_directories(temp_root);
    const auto marker_path = std::filesystem::temp_directory_path() / ("nexus_shell_injection_marker_" + pid);
    std::filesystem::remove(marker_path);

    const auto injection_name = std::string("x\"; touch ") + marker_path.string() + ";\"";
    const auto malicious_path = temp_root / injection_name;
    {
        std::ofstream out(malicious_path);
        out << "payload\n";
    }

    const auto fake_bin = temp_root / "bin";
    const auto recorded = temp_root / "recorded.txt";
    std::filesystem::create_directories(fake_bin);
    {
        std::ofstream fake(fake_bin / "xdg-open");
        fake << "#!/bin/sh\nprintf '%s' \"$1\" > '" << recorded.string() << ".tmp' && mv '" << recorded.string()
             << ".tmp' '" << recorded.string() << "'\n";
    }
    std::filesystem::permissions(fake_bin / "xdg-open", std::filesystem::perms::owner_all);

    const char* current_path = std::getenv("PATH");
    const bool had_path = current_path != nullptr;
    const std::string saved_path = current_path ? current_path : "";
    setenv("PATH", (fake_bin.string() + ":/bin:/usr/bin").c_str(), 1);
    const bool opened = static_cast<bool>(Executor::open_path_or_url(malicious_path.string()));
    if (had_path) {
        setenv("PATH", saved_path.c_str(), 1);
    } else {
        unsetenv("PATH");
    }
    assert(opened);

    // The opener runs detached: wait until the fake has written its argument.
    for (int i = 0; i < 250 && !std::filesystem::exists(recorded); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    std::ifstream recorded_in(recorded);
    std::string got;
    std::getline(recorded_in, got);
    assert(got == malicious_path.string());
    assert(!std::filesystem::exists(marker_path));

    std::filesystem::remove_all(temp_root);
    std::filesystem::remove(marker_path);

    // Clean up
    std::filesystem::remove_all(temp_dir);

    std::cout << "All DesktopEntry tests passed successfully!\n";
    return 0;
}
