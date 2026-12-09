// Ranking-quality regression gate: fixed query -> expected top result. Each case builds a tiny hermetic world
// (.desktop apps in a temp dir, files and usage in an in-memory DB, aliases over the defaults) and runs the real
// SearchEngine with all the real providers; nothing reads ~/.config, ~/.local/share or launches anything.
#include "nexus/core/alias_manager.hpp"
#include "nexus/core/search_engine.hpp"
#include "nexus/index/app_indexer.hpp"
#include "nexus/index/database.hpp"
#include "nexus/providers/alias_provider.hpp"
#include "nexus/providers/app_provider.hpp"
#include "nexus/providers/calc_provider.hpp"
#include "nexus/providers/file_provider.hpp"
#include "nexus/providers/shell_provider.hpp"
#include "nexus/providers/unit_provider.hpp"
#include "nexus/providers/url_provider.hpp"
#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <vector>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace nexus;

struct App {
    std::string id, name;
    int usage{0};  // launches, recorded with the case's query so per-query history sees them too
};

struct Case {
    std::string name, query;
    std::vector<App> apps{};
    std::vector<index::FileEntry> files{};                       // build with file(): name comes from path
    std::vector<std::pair<std::string, std::string>> aliases{};  // added to the defaults (gh, google, docs, downloads)
    std::string expected_top;
    bool known_failure{false};  // ranking gets this wrong today
};

static index::FileEntry file(std::string path, bool is_dir = false, bool is_root = false) {
    return {path, fs::path(path).filename().string(), is_dir, is_root};
}

// More matching directories than the file provider hands to the engine, plus one file that matches far better.
static std::vector<index::FileEntry> many_dirs_and_one_strong_file() {
    std::vector<index::FileEntry> files;
    for (int i = 0; i < 150; ++i) files.push_back(file("/h/proj0/mod" + std::to_string(i), true));
    files.push_back(file("/h/notes/md_notes.txt"));
    return files;
}

static std::vector<core::SearchResult> run(const Case& c, core::AliasManager& aliases, const fs::path& dir) {
    fs::create_directories(dir);
    for (const auto& a : c.apps)
        std::ofstream(dir / (a.id + ".desktop"))
            << "[Desktop Entry]\nType=Application\nName=" << a.name << "\nExec=" << a.id << "\n";
    auto indexer = std::make_shared<index::AppIndexer>(nullptr, std::vector<fs::path>{dir});
    indexer->rebuild_index();

    auto db = std::make_shared<index::Database>(":memory:");
    assert(db->open());
    for (const auto& a : c.apps)
        for (int i = 0; i < a.usage; ++i) assert(db->record_usage(a.id, c.query));
    std::vector<index::FileEntry> files = c.files;
    assert(db->replace_files(files));

    for (const auto& [n, t] : c.aliases) assert(aliases.add_alias(n, t));

    core::SearchEngine engine;
    engine.register_provider(std::make_shared<providers::AliasProvider>(aliases));
    engine.register_provider(std::make_shared<providers::ApplicationProvider>(indexer, db));
    engine.register_provider(std::make_shared<providers::FileProvider>(db));
    engine.register_provider(std::make_shared<providers::CalculatorProvider>());
    engine.register_provider(std::make_shared<providers::ShellProvider>());
    engine.register_provider(std::make_shared<providers::UnitProvider>());
    engine.register_provider(std::make_shared<providers::UrlProvider>());
    auto results = engine.search(core::Query(c.query));

    for (const auto& [n, t] : c.aliases) assert(aliases.remove_alias(n));
    return results;
}

int main() {
    const fs::path root = fs::temp_directory_path() / ("nexus_ranking_eval_" + std::to_string(getpid()));
    fs::remove_all(root);

    core::AliasManager aliases((root / "aliases.json").string());  // missing file: defaults stay, saves go here

    const std::vector<Case> cases = {
        {.name = "exact beats prefix",
         .query = "firefox",
         .apps = {{"firefox-dev", "Firefox Developer Edition"}, {"firefox", "Firefox"}},
         .expected_top = "firefox"},
        {.name = "prefix beats substring",
         .query = "term",
         .apps = {{"xfce4-terminal", "Xfce Terminal"}, {"terminal", "Terminal"}},
         .expected_top = "terminal"},
        {.name = "acronym vsc finds Visual Studio Code",
         .query = "vsc",
         .apps = {{"code", "Visual Studio Code"}, {"vinagre", "Vinagre Remote Desktop Client"}},
         .expected_top = "code"},
        // The user keeps picking VS Code for "vsc", so it beats a never-used prefix hit.
        {.name = "repeatedly chosen acronym beats never-used prefix hit",
         .query = "vsc",
         .apps = {{"code", "Visual Studio Code", 20}, {"vscan", "Vscan Tool"}},
         .expected_top = "code"},
        // CamelCase word starts count as acronym letters, so the habit lifts "GitKraken" for "gk" too.
        {.name = "repeatedly chosen camelCase acronym beats never-used prefix hit",
         .query = "gk",
         .apps = {{"gitkraken", "GitKraken", 20}, {"gkrellm", "GKrellM"}},
         .expected_top = "gitkraken"},
        // No overcorrection: without any history, a prefix hit still beats an acronym hit.
        {.name = "never-used acronym hit loses to never-used prefix hit",
         .query = "vsc",
         .apps = {{"code", "Visual Studio Code"}, {"vscan", "Vscan Tool"}},
         .expected_top = "vscan"},
        // One launch is not a habit yet: the acronym lift grows with use.
        {.name = "acronym used once loses to never-used prefix hit",
         .query = "vsc",
         .apps = {{"code", "Visual Studio Code", 1}, {"vscan", "Vscan Tool"}},
         .expected_top = "vscan"},
        {.name = "acronym used once loses to prefix hit used 50 times",
         .query = "vsc",
         .apps = {{"code", "Visual Studio Code", 1}, {"vscan", "Vscan Tool", 50}},
         .expected_top = "vscan"},
        {.name = "more-used of two same-named apps wins",
         .query = "terminal",
         .apps = {{"gnome-terminal", "Terminal"}, {"xfce4-terminal", "Terminal", 40}},
         .expected_top = "xfce4-terminal"},
        {.name = "exact match not buried by heavy usage",
         .query = "code",
         .apps = {{"exact", "Code"}, {"busy", "Code Review Helper", 500}},
         .expected_top = "exact"},
        {.name = "lightly used exact beats heavily used fuzzy hit",
         .query = "gimp",
         .apps = {{"gimp", "GIMP", 1}, {"glimpse", "Glimpse", 1000}},
         .expected_top = "gimp"},
        {.name = "inline arithmetic result beats app containing the expression",
         .query = "2+2",
         .apps = {{"quiz", "Math 2+2 Quiz"}},
         .expected_top = "calc:4"},
        {.name = "typed url beats app whose title fuzzily contains it",
         .query = "example.com",
         .apps = {{"ex", "Example.com Viewer"}},
         .expected_top = "url:https://example.com"},
        {.name = "unit conversion beats app whose title fuzzily contains it",
         .query = "5 km to m",
         .apps = {{"km", "5 Km To M Tracker"}},
         .expected_top = "unit:5000"},
        {.name = "exact default alias beats app",
         .query = "gh",
         .apps = {{"github-desktop", "GitHub Desktop"}},
         .expected_top = "alias:gh"},
        {.name = "exact file name beats longer prefix file",
         .query = "file thesis.pdf",
         .files = {file("/home/u/Documents/old/thesis.pdf.bak"), file("/home/u/Documents/thesis.pdf")},
         .expected_top = "file:/home/u/Documents/thesis.pdf"},
        // The provider's cut must keep the best matches, not the first rows by type or name length.
        {.name = "strong file match survives many weaker directory matches",
         .query = "file md",
         .files = many_dirs_and_one_strong_file(),
         .expected_top = "file:/h/notes/md_notes.txt"},
        // An explicit mode prefix says what the user wants, so AliasProvider stays silent in it.
        {.name = "file mode: indexed file beats same-named alias",
         .query = "file notes",
         .files = {file("/home/u/notes", true)},
         .aliases = {{"notes", "https://notes.example.com"}},
         .expected_top = "dir:/home/u/notes"},
        {.name = "shell mode: command beats same-named default alias", .query = ">gh", .expected_top = "shell:gh"},
        // Typing "> dd if=..." passes through ">dd"; it used to fuzzy-match the default "downloads" alias.
        {.name = "shell mode: command wins unprefixed-alias lookalike", .query = ">dd", .expected_top = "shell:dd"},
    };

    int failures = 0, known = 0;
    for (size_t i = 0; i < cases.size(); ++i) {
        const auto& c = cases[i];
        const auto results = run(c, aliases, root / ("case" + std::to_string(i)));
        const bool ok = !results.empty() && results[0].id == c.expected_top;
        if (ok && !c.known_failure) continue;
        if (ok || !c.known_failure) ++failures;
        else ++known;
        const char* label = "FAIL: ";
        if (ok) {
            label = "FIXED, remove known_failure: ";
        } else if (c.known_failure) {
            label = "KNOWN FAILURE: ";
        }
        std::cout << label << c.name << "\n  query=\"" << c.query << "\" expected=" << c.expected_top << "\n";
        for (size_t r = 0; r < std::min<size_t>(results.size(), 5); ++r)
            std::cout << "  #" << r + 1 << " " << results[r].id << " \"" << results[r].title
                      << "\" score=" << results[r].score << "\n";
    }

    fs::remove_all(root);
    std::cout << cases.size() << " cases, " << failures << " failed, " << known << " known failures\n";
    return failures == 0 ? 0 : 1;
}
