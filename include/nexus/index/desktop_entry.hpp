#pragma once

#include <string>
#include <vector>
#include <optional>
#include <filesystem>

namespace nexus::index {

struct DesktopEntry {
    std::string id;            // Desktop file ID: path under applications/ without .desktop, "/" -> "-"
    std::string name;          // Application display name
    std::string generic_name;  // Generic name, e.g. "Text Editor"
    std::string comment;       // Description/comment
    std::string exec;          // Command line execution string
    std::string icon;          // Icon name or absolute path
    std::string desktop_file;  // Absolute path to the .desktop file
    std::vector<std::string> categories;
    std::vector<std::string> keywords;

    bool no_display{false};
    bool hidden{false};
    bool terminal{false};

    // Desktop Entry spec ID of `path` relative to the applications directory `apps_dir`.
    static std::string desktop_id(const std::filesystem::path& path, const std::filesystem::path& apps_dir);

    // Parse a .desktop file from filesystem. `apps_dir` is the applications directory the file lives under
    // (it decides the ID); empty means the file's own folder, so a top-level file gets its plain stem.
    static std::optional<DesktopEntry> parse(const std::filesystem::path& path,
                                             const std::filesystem::path& apps_dir = {});

    // Helper: is this entry valid for launching and display?
    [[nodiscard]] bool is_valid_application() const noexcept {
        return !name.empty() && !exec.empty() && !no_display && !hidden;
    }
};

}  // namespace nexus::index
