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
#include <ctime>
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
    // Extra .desktop lines, copied from real entries and trimmed. Empty means the line is not written.
    std::string generic_name{}, comment{}, keywords{}, categories{};
    int usage_hour{-1};  // >= 0: the launches happened at this UTC hour on a fixed past day
};

struct Case {
    std::string name, query;
    std::vector<App> apps{};
    std::vector<index::FileEntry> files{};                       // build with file(): name comes from path
    std::vector<std::pair<std::string, std::string>> aliases{};  // added to the defaults (gh, google, docs, downloads)
    std::string expected_top;
    bool known_failure{false};  // ranking gets this wrong today
    int now_hour{-1};           // >= 0: the provider's clock reads this UTC hour (time-of-day signal)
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

static void write_desktop_file(const fs::path& path, const App& a) {
    std::ofstream out(path);
    out << "[Desktop Entry]\nType=Application\nName=" << a.name << "\nExec=" << a.id << "\n";
    if (!a.generic_name.empty()) out << "GenericName=" << a.generic_name << "\n";
    if (!a.comment.empty()) out << "Comment=" << a.comment << "\n";
    if (!a.keywords.empty()) out << "Keywords=" << a.keywords << "\n";
    if (!a.categories.empty()) out << "Categories=" << a.categories << "\n";
}

constexpr std::int64_t kFixedDay = 1768435200;  // 2026-01-15 00:00 UTC

static std::vector<core::SearchResult> run(const Case& c, core::AliasManager& aliases, const fs::path& dir) {
    fs::create_directories(dir);
    for (const auto& a : c.apps) write_desktop_file(dir / (a.id + ".desktop"), a);
    auto indexer = std::make_shared<index::AppIndexer>(nullptr, std::vector<fs::path>{dir});
    indexer->rebuild_index();

    auto db = std::make_shared<index::Database>(":memory:");
    assert(db->open());
    for (const auto& a : c.apps)
        for (int i = 0; i < a.usage; ++i) {
            const std::int64_t at = a.usage_hour >= 0 ? kFixedDay + (a.usage_hour * 3600) : 0;
            assert(db->record_usage(a.id, c.query, at));
        }
    std::vector<index::FileEntry> files = c.files;
    assert(db->replace_files(files));

    for (const auto& [n, t] : c.aliases) assert(aliases.add_alias(n, t));

    core::SearchEngine engine;
    engine.register_provider(std::make_shared<providers::AliasProvider>(aliases));
    const std::int64_t now = c.now_hour >= 0 ? kFixedDay + (c.now_hour * 3600) : std::time(nullptr);
    engine.register_provider(
        std::make_shared<providers::ApplicationProvider>(indexer, db, [] { return true; }, [now] { return now; }));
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
    setenv("TZ", "UTC", 1);  // the time-of-day signal reads the local hour
    tzset();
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
        // Same number of launches for both; one app is a morning habit, the other an evening one.
        {.name = "morning habit wins in the morning",
         .query = "m",
         .apps = {{.id = "mail", .name = "Mail Reader", .usage = 4, .usage_hour = 9},
                  {.id = "music", .name = "Music Player", .usage = 4, .usage_hour = 18}},
         .expected_top = "mail",
         .now_hour = 9},
        {.name = "evening habit wins in the evening",
         .query = "m",
         .apps = {{.id = "mail", .name = "Mail Reader", .usage = 4, .usage_hour = 9},
                  {.id = "music", .name = "Music Player", .usage = 4, .usage_hour = 18}},
         .expected_top = "music",
         .now_hour = 18},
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
        // Concept queries: the user types what an app does, not its name. Entries are copied from real desktop
        // files and trimmed to the lines that matter. Kate, Chromium, GIMP and Flameshot are their upstream
        // values; the rest come from Ubuntu 22.04 packages. Each case has a decoy that shares letters only.
        {.name = "concept: browser finds Firefox via GenericName",
         .query = "browser",
         .apps = {{.id = "firefox",
                   .name = "Firefox Web Browser",
                   .generic_name = "Web Browser",
                   .comment = "Browse the World Wide Web",
                   .keywords = "Internet;WWW;Browser;Web;Explorer",
                   .categories = "GNOME;GTK;Network;WebBrowser;"},
                  {.id = "brother-scan", .name = "Brother Scanner Server", .comment = "Scan documents"}},
         .expected_top = "firefox"},
        {.name = "concept: web browser finds Chromium",
         .query = "web browser",
         .apps = {{.id = "chromium",
                   .name = "Chromium",
                   .generic_name = "Web Browser",
                   .comment = "Access the Internet",
                   .categories = "Network;WebBrowser;"},
                  {.id = "webbrowse", .name = "Webcam Brother Server", .comment = "Camera tools"}},
         .expected_top = "chromium"},
        {.name = "concept: pdf finds Document Viewer via Keywords",
         .query = "pdf",
         .apps = {{.id = "evince",
                   .name = "Document Viewer",
                   .comment = "View multi-page documents",
                   .keywords = "pdf;ps;postscript;dvi;xps;djvu;tiff;document;presentation;viewer;evince;",
                   .categories = "GNOME;GTK;Office;Viewer;Graphics;2DGraphics;VectorGraphics;"},
                  {.id = "podcast", .name = "Podcast Diff Finder", .comment = "Compare episodes"}},
         .expected_top = "evince"},
        {.name = "concept: terminal emulator finds Konsole via Categories",
         .query = "terminal emulator",
         .apps = {{.id = "konsole",
                   .name = "Konsole",
                   .generic_name = "Terminal",
                   .comment = "Command line access",
                   .keywords =
                       "terminal;console;script;run;execute;command;command-line;commandline;cli;bash;sh;shell;zsh",
                   .categories = "Qt;KDE;System;TerminalEmulator;"},
                  {.id = "emu", .name = "Emulation Station Terminal Tutor", .comment = "Retro games"}},
         .expected_top = "konsole"},
        {.name = "concept: terminal emulator finds GNOME Terminal via Categories",
         .query = "terminal emulator",
         .apps = {{.id = "gnome-terminal",
                   .name = "Terminal",
                   .comment = "Use the command line",
                   .keywords = "shell;prompt;command;commandline;cmd;",
                   .categories = "GNOME;GTK;System;TerminalEmulator;"},
                  {.id = "emu", .name = "Emulation Station Terminal Tutor", .comment = "Retro games"}},
         .expected_top = "gnome-terminal"},
        {.name = "concept: console finds Konsole via Keywords",
         .query = "console",
         .apps = {{.id = "konsole",
                   .name = "Konsole",
                   .generic_name = "Terminal",
                   .comment = "Command line access",
                   .keywords =
                       "terminal;console;script;run;execute;command;command-line;commandline;cli;bash;sh;shell;zsh",
                   .categories = "Qt;KDE;System;TerminalEmulator;"},
                  {.id = "cons", .name = "Consul Notes Login Editor", .comment = "Notes"}},
         .expected_top = "konsole"},
        {.name = "concept: editor finds Kate via GenericName",
         .query = "editor",
         .apps = {{.id = "kate",
                   .name = "Kate",
                   .generic_name = "Advanced Text Editor",
                   .comment = "KDE Advanced Text Editor",
                   .keywords = "Text;Editor;Plaintext;Write;kate",
                   .categories = "Qt;KDE;Utility;TextEditor;"},
                  {.id = "credit", .name = "Credit Monitor", .comment = "Watch your score"}},
         .expected_top = "kate"},
        {.name = "concept: text editor finds gedit via Name",
         .query = "text editor",
         .apps = {{.id = "gedit",
                   .name = "Text Editor",
                   .comment = "Edit text files",
                   .keywords = "Text;Editor;Plaintext;Write;gedit;",
                   .categories = "GNOME;GTK;Utility;TextEditor;"},
                  {.id = "textedit", .name = "Tex Edit Torrents", .comment = "Download things"}},
         .expected_top = "gedit"},
        {.name = "concept: manager finds Files via Keywords",
         .query = "manager",
         .apps = {{.id = "nautilus",
                   .name = "Files",
                   .comment = "Access and organize files",
                   .keywords = "folder;manager;explore;disk;filesystem;nautilus;",
                   .categories = "GNOME;GTK;Utility;Core;FileManager;"},
                  {.id = "fileman", .name = "Man Angel Roster", .comment = "Edit photos"}},
         .expected_top = "nautilus"},
        // "file " is the file-search mode prefix, so the app provider stays silent for this query by design.
        {.name = "concept: file manager finds Files via Categories",
         .query = "file manager",
         .apps = {{.id = "nautilus",
                   .name = "Files",
                   .comment = "Access and organize files",
                   .keywords = "folder;manager;explore;disk;filesystem;nautilus;",
                   .categories = "GNOME;GTK;Utility;Core;FileManager;"},
                  {.id = "fileman", .name = "Man Angel Roster", .comment = "Edit photos"}},
         .expected_top = "nautilus",
         .known_failure = true},
        {.name = "concept: music player finds Rhythmbox via GenericName",
         .query = "music player",
         .apps = {{.id = "rhythmbox",
                   .name = "Rhythmbox",
                   .generic_name = "Music Player",
                   .comment = "Play and organize your music collection",
                   .keywords = "Audio;Song;MP3;CD;Podcast;MTP;iPod;Playlist;Last.fm;UPnP;DLNA;Radio;",
                   .categories = "GNOME;GTK;AudioVideo;Audio;Player;"},
                  {.id = "musicplan", .name = "Musical Planner Yearly", .comment = "Plan your year"}},
         .expected_top = "rhythmbox"},
        {.name = "concept: video finds VLC via Keywords",
         .query = "video",
         .apps = {{.id = "vlc",
                   .name = "VLC media player",
                   .generic_name = "Media player",
                   .comment = "Read, capture, broadcast your multimedia streams",
                   .keywords = "Player;Capture;DVD;Audio;Video;Server;Broadcast;",
                   .categories = "AudioVideo;Player;Recorder;"},
                  {.id = "vidoe", .name = "Vi Diary Of Elves", .comment = "Journal"}},
         .expected_top = "vlc"},
        {.name = "concept: media player finds VLC via GenericName",
         .query = "media player",
         .apps = {{.id = "vlc",
                   .name = "VLC media player",
                   .generic_name = "Media player",
                   .comment = "Read, capture, broadcast your multimedia streams",
                   .keywords = "Player;Capture;DVD;Audio;Video;Server;Broadcast;",
                   .categories = "AudioVideo;Player;Recorder;"},
                  {.id = "mediaplan", .name = "Meal Dinner Planner", .comment = "Recipes"}},
         .expected_top = "vlc"},
        {.name = "concept: screenshot finds Flameshot via Keywords",
         .query = "screenshot",
         .apps = {{.id = "flameshot",
                   .name = "Flameshot",
                   .generic_name = "Screenshot tool",
                   .comment = "Powerful yet simple-to-use screenshot software",
                   .keywords = "flameshot;screenshot;capture;shoot;screencast;",
                   .categories = "Graphics;Utility;Qt;"},
                  {.id = "screenhot", .name = "Screen Hotspot Manager", .comment = "Wi-Fi hotspots"}},
         .expected_top = "flameshot"},
        {.name = "concept: image editor finds GIMP via GenericName",
         .query = "image editor",
         .apps = {{.id = "gimp",
                   .name = "GNU Image Manipulation Program",
                   .generic_name = "Image Editor",
                   .comment = "Create images and edit photographs",
                   .keywords = "GIMP;graphics;design;illustration;painting;",
                   .categories = "Graphics;2DGraphics;RasterGraphics;GTK;"},
                  {.id = "imagedial", .name = "Image Dialer Toolkit", .comment = "Phone tools"}},
         .expected_top = "gimp"},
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
