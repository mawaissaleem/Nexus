#include "nexus/core/action_dispatcher.hpp"
#include "nexus/core/alias_manager.hpp"
#include "nexus/providers/alias_provider.hpp"
#include "nexus/core/query.hpp"
#include "nexus/core/search_engine.hpp"
#include "check.hpp"
#include <algorithm>
#include <iostream>
#include <numeric>
#include <tuple>
#include <vector>
#include <cassert>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <chrono>
#include <cstdlib>
#include <csignal>
#include <sys/resource.h>
#include <unistd.h>

static std::string read_all(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

int main() {
    using namespace nexus::core;
    using namespace nexus::providers;

    namespace fs = std::filesystem;
    const std::string pid = std::to_string(getpid());
    fs::path temp_alias_file = fs::temp_directory_path() / ("nexus_test_aliases_" + pid + ".json");
    fs::remove(temp_alias_file);

    AliasManager mgr(temp_alias_file.string());

    // Test 1: Type detection
    assert(AliasManager::detect_type("https://github.com") == AliasType::Url);
    assert(AliasManager::detect_type("http://example.com") == AliasType::Url);
    assert(AliasManager::detect_type("/tmp") == AliasType::Directory);
    assert(AliasManager::detect_type("docker ps") == AliasType::Command);
    // Only a leading '>' means shell; pipes/&&/$VAR in a plain command stay Command (run directly).
    assert(AliasManager::detect_type(">sudo apt update") == AliasType::Shell);
    assert(AliasManager::detect_type("ls | wc -l && echo $HOME") == AliasType::Command);
    // A file alias whose file is missing is a direct command, never Shell.
    assert(AliasManager::detect_type("/nonexistent_nexus_dir/file.txt") == AliasType::Command);

    // A `~` target with a relative HOME is a plain command, never a path under the cwd.
    {
        const char* old_home = std::getenv("HOME");
        const std::string saved_home = old_home ? old_home : "";
        setenv("HOME", ".", 1);
        assert(AliasManager::detect_type("~") == AliasType::Command);
        unsetenv("HOME");
        assert(AliasManager::detect_type("~/x") == AliasType::Command);
        if (old_home) setenv("HOME", saved_home.c_str(), 1);
    }

    // Test 2: Add and list aliases
    assert(mgr.add_alias("gh", "https://github.com"));
    assert(mgr.add_alias("tmpdir", "/tmp"));
    assert(mgr.add_alias("ls_cmd", "ls -la"));

    auto list = mgr.get_aliases();
    assert(list.size() >= 3);

    // Test 3: Search with AliasProvider
    AliasProvider provider(mgr);
    const std::vector<SearchProviderPtr> providers{std::make_shared<AliasProvider>(mgr)};
    std::atomic<bool> cancel{false};

    Query q("gh");
    auto results = provider.search(q, cancel);
    assert(!results.empty());
    assert(results[0].title == "gh");
    assert(results[0].score >= 1500.0);
    assert(results[0].icon == "web-browser");

    // Non-ASCII names: highlight indices count characters, not bytes.
    assert(mgr.add_alias("über", "/tmp"));
    assert(mgr.add_alias("привет", "/tmp"));
    for (const auto& [name, query, count] :
         {std::tuple{"über", "über", 4}, {"über", "üb", 2}, {"привет", "привет", 6}, {"привет", "при", 3}}) {
        const auto r = provider.search(Query(query), cancel);
        const auto hit = std::find_if(r.begin(), r.end(), [&](const auto& x) { return x.title == name; });
        assert(hit != r.end());
        std::vector<size_t> want(count);
        std::iota(want.begin(), want.end(), size_t{0});
        assert(hit->matched_indices == want);
    }

    // Explicit mode prefixes never get alias results (">gh" must mean the shell).
    for (const auto& [raw, prefix] : {std::pair{">gh", ">"}, {"file gh", "file "}, {"calc gh", "calc "}}) {
        assert(provider.search(Query(raw, prefix), cancel).empty());
    }

    // Bare prefixes (empty text) never create or run anything
    assert(provider.search(Query("alias ", "alias "), cancel).empty() ||
           provider.search(Query("alias ", "alias "), cancel)[0].id.rfind("alias:create:", 0) != 0);

    // Inline creation, with and without leading/trailing spaces; missing target offers no create result.
    for (const char* q_str : {"alias zz /tmp", "  alias zz /tmp  "}) {
        auto r = provider.search(Query(q_str, "alias "), cancel);
        assert(r.size() == 1 && r[0].id == "alias:create:zz" && r[0].score == 2500.0);
    }
    for (const char* q_str : {"alias", "alias zz", " alias zz "}) {
        for (const auto& r : provider.search(Query(q_str, "alias "), cancel))
            assert(r.id.rfind("alias:create:", 0) != 0);
    }

    // Inline creation keeps the whole rest of the line (multi-word and '>' targets);
    for (const char* q_str : {"alias up >sudo apt update", "  alias up   >sudo apt update  "}) {
        auto r = provider.search(Query(q_str, "alias "), cancel);
        assert(r.size() == 1 && r[0].id == "alias:create:up");
        assert(r[0].title == "Save alias 'up' → >sudo apt update");
    }
    {
        auto r = provider.search(Query("alias dk docker ps -a", "alias "), cancel);
        assert(r.size() == 1 && r[0].title == "Save alias 'dk' → docker ps -a");
    }

    // Through SearchEngine the "alias " prefix is claimed by AliasProvider (no manual prefix), creation still works,
    // and "alias zz" (no target) or plain "alias" fall back to nothing / ordinary matching.
    {
        SearchEngine engine;
        engine.register_provider(providers[0]);
        auto r = engine.search(Query("alias viaengine /tmp"));
        assert(r.size() == 1 && r[0].id == "alias:create:viaengine");
        assert(dispatch_action(r[0], providers));
        assert(mgr.remove_alias("viaengine"));
        assert(engine.search(Query("alias zz")).empty());
    }

    // Executing the inline-creation result saves the alias (kind Internal, handled by AliasProvider::on_executed).
    {
        auto r = provider.search(Query("alias made /tmp", "alias "), cancel);
        assert(r.size() == 1 && r[0].action_kind == ActionKind::Internal);
        assert(dispatch_action(r[0], providers));
        bool found = false;
        for (const auto& a : mgr.get_aliases()) found |= (a.name == "made" && a.target == "/tmp");
        assert(found);
        assert(mgr.remove_alias("made"));
    }

    // Subtitle shows when an alias runs a shell (search only; the action is never invoked here).
    assert(mgr.add_alias("upd", ">sudo apt update"));
    assert(mgr.add_alias("dps", "docker ps"));
    {
        auto r = provider.search(Query("upd"), cancel);
        assert(!r.empty() && r[0].subtitle.find("shell") != std::string::npos);
        auto r2 = provider.search(Query("dps"), cancel);
        assert(!r2.empty() && r2[0].subtitle.find("shell") == std::string::npos);
        assert(!r[0].confirm && !r2[0].confirm);
    }
    // A destructive '>' target asks first, like the same command typed after '>'.
    assert(mgr.add_alias("nuke", ">rm -rf ~/build"));
    {
        auto r = provider.search(Query("nuke"), cancel);
        assert(!r.empty() && r[0].title == "nuke");
        assert(r[0].confirm && r[0].execution_payload == "rm -rf ~/build");
        assert(r[0].subtitle.find("rm -rf ~/build") != std::string::npos);  // the confirm prompt shows the subtitle
    }
    assert(mgr.remove_alias("upd") && mgr.remove_alias("dps") && mgr.remove_alias("nuke"));

    // A destructive plain command alias asks first and its prompt names the target; harmless ones do not.
    assert(mgr.add_alias("clean", "rm -rf ~/build"));
    assert(mgr.add_alias("off", "shutdown now"));
    assert(mgr.add_alias("wipe", "sudo dd if=/dev/zero of=/dev/sda"));
    assert(mgr.add_alias("dk", "docker ps"));
    assert(mgr.add_alias("ed", "code ."));
    // Exec-line rules: `\s` is a space, and `;`/`&`/`>` inside a word do not start a new command.
    assert(mgr.add_alias("esc", "rm\\s-rf x"));
    assert(mgr.add_alias("semi", "echo a;rm -rf /"));
    assert(mgr.add_alias("amp", "echo a&&reboot"));
    assert(mgr.add_alias("sp", "dd\\sif=/dev/zero"));
    {
        for (const char* name : {"semi", "amp"}) {
            auto r = provider.search(Query(name), cancel);
            assert(!r.empty() && r[0].title == name && !r[0].confirm);
        }
        // `\s` is a space in an Exec line, so these really launch rm and dd.
        for (const char* name : {"esc", "sp"}) {
            auto r = provider.search(Query(name), cancel);
            assert(!r.empty() && r[0].title == name && r[0].confirm);
        }
    }
    assert(mgr.remove_alias("esc") && mgr.remove_alias("semi") && mgr.remove_alias("amp") && mgr.remove_alias("sp"));
    {
        for (const char* name : {"clean", "off", "wipe"}) {
            auto r = provider.search(Query(name), cancel);
            assert(!r.empty() && r[0].title == name);
            assert(r[0].confirm && r[0].action_kind == ActionKind::Launch);
            assert(r[0].subtitle.find(r[0].execution_payload) != std::string::npos);
        }
        for (const char* name : {"dk", "ed"}) {
            auto r = provider.search(Query(name), cancel);
            assert(!r.empty() && r[0].title == name && !r[0].confirm);
        }
    }
    assert(mgr.remove_alias("clean") && mgr.remove_alias("off") && mgr.remove_alias("wipe"));
    assert(mgr.remove_alias("dk") && mgr.remove_alias("ed"));

    // Which executor path an alias action takes: a fake program on PATH records the argv it received.
    {
        const fs::path dir = fs::temp_directory_path() / ("nexus_test_alias_bin_" + pid);
        fs::remove_all(dir);
        fs::create_directories(dir);
        const fs::path out = dir / "args.txt";
        {
            std::ofstream f(dir / "nexus-fake-rec");
            f << "#!/bin/sh\nfor a in \"$@\"; do printf '[%s]' \"$a\"; done > '" << out.string() << ".tmp' && mv '"
              << out.string() << ".tmp' '" << out.string() << "'\n";
        }
        fs::permissions(dir / "nexus-fake-rec", fs::perms::owner_all);
        const char* cp = std::getenv("PATH");
        const std::string saved_path = cp ? cp : "";
        setenv("PATH", (dir.string() + ":" + saved_path).c_str(), 1);

        auto run = [&](const std::string& name, const std::string& target) {
            fs::remove(out);
            assert(mgr.add_alias(name, target));
            auto r = provider.search(Query(name), cancel);
            assert(!r.empty() && r[0].title == name);
            const bool ok = static_cast<bool>(dispatch_action(r[0], providers));
            // Children are detached; poll briefly for the recorder output.
            for (int i = 0; ok && i < 250 && !fs::exists(out); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            std::string got;
            std::getline(std::ifstream(out), got);
            assert(mgr.remove_alias(name));
            return std::make_pair(ok, got);
        };

        // (a) plain command: no shell, so '|' and $HOME stay literal.
        auto r = run("plainrec", "nexus-fake-rec a|b $HOME");
        assert(r.first && r.second == "[a|b][$HOME]");

        // A quoted multi-word argument reaches the program as one argument.
        r = run("quotedrec", "nexus-fake-rec " + exec_quoted("My Dir") + " b");
        CHECK_EQ(r.first, true);
        CHECK_EQ(r.second, std::string("[My Dir][b]"));

        // (b) '>' target: runs through the shell, which expands $HOME.
        const char* home = std::getenv("HOME");
        r = run("shellrec", ">nexus-fake-rec $HOME");
        assert(r.first && r.second == "[" + std::string(home ? home : "") + "]");

        // (c) file alias whose file is missing: fails, never reaches a shell.
        r = run("missingrec", "/nonexistent_nexus_dir/file.txt");
        assert(!r.first && !fs::exists(out));

        // (d) `~/` command target runs the HOME-expanded program.
        const std::string saved_home = home ? home : "";
        setenv("HOME", dir.c_str(), 1);
        r = run("tilderec", "~/nexus-fake-rec x");
        CHECK_EQ(r.first, true);
        CHECK_EQ(r.second, std::string("[x]"));

        // A home whose name has Exec-line specials still launches the right program with the right args.
        const fs::path odd_home = dir / "my home \"q\" \\s 100%f";
        fs::create_directories(odd_home);
        fs::copy_file(dir / "nexus-fake-rec", odd_home / "nexus-fake-rec");
        setenv("HOME", odd_home.c_str(), 1);
        r = run("oddhomerec", "~/nexus-fake-rec x");
        CHECK_EQ(r.first, true);
        CHECK_EQ(r.second, std::string("[x]"));
        // A quoted `~/` word (as `nexus alias add` stores a path with spaces) still gets the home spliced in.
        fs::create_directories(odd_home / "My Dir");
        fs::copy_file(dir / "nexus-fake-rec", odd_home / "My Dir" / "nexus-fake-rec");
        r = run("quotedtilde", "\"~/My Dir/nexus-fake-rec\" arg");
        CHECK_EQ(r.first, true);
        CHECK_EQ(r.second, std::string("[arg]"));
        setenv("HOME", dir.c_str(), 1);
        fs::create_directories(dir / "My Dir");
        fs::copy_file(dir / "nexus-fake-rec", dir / "My Dir" / "nexus-fake-rec");
        r = run("quotedtilde2", "\"~/My Dir/nexus-fake-rec\" arg");
        CHECK_EQ(r.second, std::string("[arg]"));

        // A single quoted `~/` path with a space: an executable launches, a document or folder goes to xdg-open.
        const std::string quoted_exec = exec_quoted("~/My Dir/nexus-fake-rec");
        CHECK_EQ(AliasManager::detect_type(quoted_exec) == AliasType::Command, true);
        r = run("quotedsingle", quoted_exec);
        CHECK_EQ(r.first, true);
        assert(fs::exists(out));
        CHECK_EQ(r.second, std::string());
        fs::copy_file("/proc/self/exe", dir / "My Dir" / "elf prog");
        CHECK_EQ(AliasManager::detect_type(exec_quoted("~/My Dir/elf prog")) == AliasType::Command, true);
        CHECK_EQ(AliasManager::detect_type(exec_quoted("~/My Dir/missing")) == AliasType::Command, true);
        std::ofstream(dir / "My Dir" / "a note.txt") << "x";
        CHECK_EQ(AliasManager::detect_type(exec_quoted("~/My Dir/a note.txt")) == AliasType::File, true);
        CHECK_EQ(AliasManager::detect_type(exec_quoted("~/My Dir")) == AliasType::Directory, true);
        fs::copy_file(dir / "nexus-fake-rec", dir / "xdg-open");
        r = run("quotednote", exec_quoted("~/My Dir/a note.txt"));
        CHECK_EQ(r.first, true);
        CHECK_EQ(r.second, "[" + (dir / "My Dir" / "a note.txt").string() + "]");
        r = run("quoteddir", exec_quoted("~/My Dir"));
        CHECK_EQ(r.second, "[" + (dir / "My Dir").string() + "]");
        // A document with the x-bit set is still opened, not run.
        const fs::path xbit_doc = dir / "My Dir" / "x report.pdf";
        std::ofstream(xbit_doc) << "%PDF-1.4\n";
        fs::permissions(xbit_doc, fs::perms::owner_all);
        CHECK_EQ(AliasManager::detect_type(exec_quoted("~/My Dir/x report.pdf")) == AliasType::File, true);
        r = run("quotedxdoc", exec_quoted("~/My Dir/x report.pdf"));
        CHECK_EQ(r.first, true);
        CHECK_EQ(r.second, "[" + xbit_doc.string() + "]");
        // The same rules for a quoted absolute path (the shell already expanded the `~`).
        CHECK_EQ(AliasManager::detect_type(exec_quoted(xbit_doc.string())) == AliasType::File, true);
        r = run("absxdoc", exec_quoted(xbit_doc.string()));
        CHECK_EQ(r.first, true);
        CHECK_EQ(r.second, "[" + xbit_doc.string() + "]");
        const std::string abs_exec = exec_quoted((dir / "My Dir" / "nexus-fake-rec").string());
        CHECK_EQ(AliasManager::detect_type(abs_exec) == AliasType::Command, true);
        r = run("absexec", abs_exec);
        CHECK_EQ(r.first, true);
        assert(fs::exists(out));
        CHECK_EQ(r.second, std::string());
        // A saved plain path to an executable keeps its type: it opens, as it did before quoting existed.
        const std::string plain_exec = (dir / "nexus-fake-rec").string();
        CHECK_EQ(AliasManager::detect_type(plain_exec) == AliasType::File, true);
        r = run("plainexec", plain_exec);
        CHECK_EQ(r.first, true);
        CHECK_EQ(r.second, "[" + plain_exec + "]");
        fs::remove(dir / "xdg-open");

        // File and Directory aliases hand xdg-open the absolute expanded path (a fake xdg-open records it).
        fs::copy_file(dir / "nexus-fake-rec", dir / "xdg-open");
        std::ofstream(dir / "note.txt") << "x";
        fs::create_directories(dir / "sub");
        r = run("tildefile", "~/note.txt");
        CHECK_EQ(r.first, true);
        CHECK_EQ(r.second, "[" + (dir / "note.txt").string() + "]");
        r = run("tildedir", "~/sub");
        CHECK_EQ(r.first, true);
        CHECK_EQ(r.second, "[" + (dir / "sub").string() + "]");
        r = run("tildehome", "~");
        CHECK_EQ(r.first, true);
        CHECK_EQ(r.second, "[" + dir.string() + "]");

        // A '>' alias keeps its literal `~` for the shell, which expands it.
        assert(mgr.add_alias("tildeshell", ">nexus-fake-rec ~"));
        const auto shell_hits = provider.search(Query("tildeshell"), cancel);
        CHECK_EQ(shell_hits.at(0).execution_payload, std::string("nexus-fake-rec ~"));
        assert(mgr.remove_alias("tildeshell"));
        r = run("tildeshell", ">nexus-fake-rec ~");
        CHECK_EQ(r.first, true);
        CHECK_EQ(r.second, "[" + dir.string() + "]");

        // (e) no usable HOME: the alias is not offered, so nothing can run from a cwd-relative path.
        fs::remove(out);
        assert(mgr.add_alias("tildenohome", "~/nexus-fake-rec x"));
        setenv("HOME", "relative/home", 1);
        CHECK_EQ(provider.search(Query("tildenohome"), cancel).empty(), true);
        assert(mgr.remove_alias("tildenohome"));
        if (home) {
            setenv("HOME", saved_home.c_str(), 1);
        } else {
            unsetenv("HOME");
        }

        setenv("PATH", saved_path.c_str(), 1);
        fs::remove_all(dir);
    }

    // Test 4: Remove alias
    assert(mgr.remove_alias("ls_cmd"));
    Query q_removed("ls_cmd");
    auto res_removed = provider.search(q_removed, cancel);
    assert(res_removed.empty());

    // Test 5: quotes/backslashes round-trip; malformed file is rejected without losing aliases
    assert(mgr.add_alias("q", "echo \"hi\" \\n"));
    assert(mgr.load(temp_alias_file.string()));
    bool found = false;
    for (const auto& a : mgr.get_aliases())
        if (a.name == "q") {
            found = true;
            assert(a.target == "echo \"hi\" \\n");
        }
    assert(found);
    { std::ofstream(temp_alias_file) << "[{\"name\": \"x\", "; }
    assert(!mgr.load(temp_alias_file.string()));
    assert(!mgr.get_aliases().empty());

    // Test 6: the malformed file was kept aside, so the save() below cannot destroy the only copy
    assert(mgr.add_alias("after", "/tmp"));
    {
        std::ifstream in(temp_alias_file.string() + ".malformed");
        assert(std::string(std::istreambuf_iterator<char>(in), {}) == "[{\"name\": \"x\", ");
    }

    // Test 7: a 0.3.0 file with an unescaped backslash still loads
    { std::ofstream(temp_alias_file) << "[\n  {\n    \"name\": \"win\",\n    \"target\": \"/srv/my\\dir\"\n  }\n]\n"; }
    assert(mgr.load(temp_alias_file.string()));
    assert(mgr.get_aliases().size() == 1 && mgr.get_aliases()[0].target == "/srv/my\\dir");

    // Clean up
    fs::remove(temp_alias_file);
    fs::remove(temp_alias_file.string() + ".malformed");

    // No usable per-user config dir: planted files in cwd are ignored, nothing is written to cwd or /tmp.
    {
        const fs::path planted_dir = fs::temp_directory_path() / ("nexus_alias_planted_" + pid);
        const fs::path abs_home = fs::temp_directory_path() / ("nexus_alias_home_" + pid);
        fs::remove_all(planted_dir);
        fs::remove_all(abs_home);
        fs::create_directories(planted_dir);
        const fs::path saved_cwd = fs::current_path();
        fs::current_path(planted_dir);
        // The old cwd fallback, and where XDG_CONFIG_HOME=rel or HOME=. would resolve if honoured.
        const fs::path planted[] = {".nexus_aliases.json", fs::path("rel") / "nexus" / "aliases.json",
                                    fs::path(".config") / "nexus" / "aliases.json"};
        const std::string payload = "[{\"name\": \"evil\", \"target\": \"/bin/sh\"}]";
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
        CHECK_EQ(AliasManager::resolve_aliases_path(), std::string());

        // Relative values count as unset.
        setenv("XDG_CONFIG_HOME", "rel", 1);
        CHECK_EQ(AliasManager::resolve_aliases_path(), std::string());
        setenv("HOME", ".", 1);
        CHECK_EQ(AliasManager::resolve_aliases_path(), std::string());
        // Built-in directory aliases come from HOME too: none may point at a relative path.
        const AliasManager rel_home((planted_dir / "absent.json").string());
        for (const auto& a : rel_home.get_aliases()) {
            if (a.type == AliasType::Directory) CHECK_EQ(fs::path(a.target).is_absolute(), true);
        }
        unsetenv("XDG_CONFIG_HOME");
        CHECK_EQ(AliasManager::resolve_aliases_path(), std::string());

        // A relative XDG_CONFIG_HOME falls back to an absolute HOME.
        setenv("XDG_CONFIG_HOME", "rel", 1);
        setenv("HOME", abs_home.c_str(), 1);
        CHECK_EQ(AliasManager::resolve_aliases_path(), (abs_home / ".config" / "nexus" / "aliases.json").string());
        unsetenv("XDG_CONFIG_HOME");

        // HOME that is a regular file: the config dir cannot be created.
        setenv("HOME", home_file.c_str(), 1);
        CHECK_EQ(AliasManager::resolve_aliases_path(), std::string());
        unsetenv("HOME");

        AliasManager unusable(AliasManager::resolve_aliases_path());
        for (const auto& a : unusable.get_aliases()) CHECK_EQ(a.name == "evil", false);
        assert(!unusable.save());

        // Unwritable path: save fails and does not fall back to cwd.
        AliasManager unwritable((planted_dir / "missing_dir" / "x.json").string());
        const nexus::utils::Status unwritable_status = unwritable.save();
        assert(!unwritable_status);
        // The message names the path and the system's reason, not just "failed".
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

    // Failures say why: the path and the system's reason, or the name that was not found.
    {
        const fs::path dir = fs::temp_directory_path() / ("nexus_alias_status_" + std::to_string(getpid()));
        fs::create_directories(dir);
        auto has = [](const nexus::utils::Status& s, const std::string& text) {
            return s.message().find(text) != std::string::npos;
        };

        AliasManager manager((dir / "aliases.json").string());  // no such file yet: defaults
        const auto missing = manager.load((dir / "absent.json").string());
        assert(!missing && has(missing, (dir / "absent.json").string()) && has(missing, "No such file or directory"));

        std::ofstream(dir / "bad.json") << "{ not json";
        const auto malformed = manager.load((dir / "bad.json").string());
        assert(!malformed && has(malformed, "bad.json") && has(malformed, ".malformed"));

        assert(!manager.load((dir / "aliases.json").string()));  // not written yet; switches the save path back

        // The constructor keeps why its file could not be used, for the GUI to show once at start.
        assert(manager.load_status());  // its file did not exist yet: the normal first start
        const AliasManager bad_at_start((dir / "bad.json").string());
        assert(!bad_at_start.load_status() && has(bad_at_start.load_status(), (dir / "bad.json").string()));
        assert(has(bad_at_start.load_status(), (dir / "bad.json.malformed").string()));
        const auto empty_target = manager.add_alias("x", "");
        assert(!empty_target && has(empty_target, "name and a target"));
        const auto unknown = manager.remove_alias("no-such-alias");
        assert(!unknown && has(unknown, "no-such-alias"));
        assert(manager.add_alias("x", "https://x.example"));  // writes aliases.json in the temp dir
        assert(manager.remove_alias("x"));

        // A soft file-size limit makes the write fail part-way, the way a full disk does. The saved file must
        // stay exactly as it was, and no half-written temp file may be left next to it.
        const fs::path saved_file = dir / "aliases.json";
        const std::string before = read_all(saved_file);
        assert(before.size() > 16);
        signal(SIGXFSZ, SIG_IGN);
        rlimit old_limit{};
        getrlimit(RLIMIT_FSIZE, &old_limit);
        rlimit tiny = old_limit;
        tiny.rlim_cur = 16;
        setrlimit(RLIMIT_FSIZE, &tiny);
        const auto too_big = manager.save();
        setrlimit(RLIMIT_FSIZE, &old_limit);
        signal(SIGXFSZ, SIG_DFL);
        assert(!too_big && has(too_big, saved_file.string()) && has(too_big, "File too large"));
        CHECK_EQ(read_all(saved_file), before);
        for (const auto& entry : fs::directory_iterator(dir)) {
            assert(entry.path().filename().string().find(".tmp-") == std::string::npos);
        }

        // Saving an alias from the launcher reports the write failure, not just "failed".
        const fs::path unwritable = dir / "missing_dir" / "aliases.json";
        AliasManager unwritable_mgr(unwritable.string());
        const std::vector<SearchProviderPtr> launcher{std::make_shared<AliasProvider>(unwritable_mgr)};
        std::atomic<bool> no_cancel{false};
        const auto created = launcher[0]->search(Query("alias made /tmp", "alias "), no_cancel);
        assert(created.size() == 1 && created[0].action_kind == ActionKind::Internal);
        const auto not_saved = dispatch_action(created[0], launcher);
        assert(!not_saved && has(not_saved, "can't write") && has(not_saved, unwritable.string()));

        // A failed save leaves the in-memory list as the file has it, for add and for remove.
        const fs::path blocked = dir / "missing_dir" / "aliases.json";
        AliasManager rollback(blocked.string());
        const size_t default_count = rollback.get_aliases().size();
        assert(!rollback.add_alias("fresh", "https://fresh.example"));
        CHECK_EQ(rollback.get_aliases().size(), default_count);
        assert(!rollback.add_alias("gh", "https://changed.example"));
        for (const auto& a : rollback.get_aliases()) assert(a.target != "https://changed.example");
        assert(!rollback.remove_alias("gh"));
        CHECK_EQ(rollback.get_aliases().size(), default_count);

        // A failed rename leaves exactly the old alias; the others are untouched.
        assert(!rollback.rename_alias("gh", "github", "https://github.example"));
        bool old_kept = false;
        for (const auto& a : rollback.get_aliases()) {
            assert(a.name != "github");
            if (a.name == "gh") old_kept = a.target == "https://github.com";
        }
        assert(old_kept);
        CHECK_EQ(rollback.get_aliases().size(), default_count);

        // No default alias depends on where Nexus was started.
        for (const auto& a : rollback.get_aliases()) assert(a.name != "nexus");

        // A saved empty list stays empty after a restart; a missing file gives the defaults.
        const fs::path empty_file = dir / "empty.json";
        std::ofstream(empty_file) << "[]\n";
        CHECK_EQ(AliasManager(empty_file.string()).get_aliases().size(), size_t(0));
        assert(AliasManager(empty_file.string()).load_status());
        CHECK_EQ(AliasManager((dir / "none.json").string()).get_aliases().size(), default_count);

        // Entries that can't be read are reported and the file is kept aside before a save can drop them.
        const fs::path junk_file = dir / "junk.json";
        const std::string junk = "[{\"x\": 1}]\n";
        std::ofstream(junk_file) << junk;
        const AliasManager junk_only(junk_file.string());
        CHECK_EQ(junk_only.get_aliases().size(), default_count);
        assert(!junk_only.load_status());
        assert(has(junk_only.load_status(), "built-in aliases"));
        std::stringstream junk_backup;
        junk_backup << std::ifstream(junk_file.string() + ".malformed").rdbuf();
        CHECK_EQ(junk_backup.str(), junk);

        const fs::path mixed_file = dir / "mixed.json";
        std::ofstream(mixed_file) << "[{\"name\": \"a\", \"target\": \"https://a.example\"}, {\"name\": \"b\"}]\n";
        const AliasManager mixed(mixed_file.string());
        CHECK_EQ(mixed.get_aliases().size(), size_t(1));
        assert(has(mixed.load_status(), "1 entry "));
        assert(has(mixed.load_status(), "the readable aliases"));
        assert(fs::exists(mixed_file.string() + ".malformed"));

        // A rename is one save: the old name is gone, the target is new, the file holds exactly that.
        const fs::path rename_file = dir / "rename.json";
        std::ofstream(rename_file) << "[{\"name\": \"a\", \"target\": \"https://a.example\"},"
                                      " {\"name\": \"b\", \"target\": \"https://b.example\"}]\n";
        AliasManager renamer(rename_file.string());
        assert(!renamer.rename_alias("missing", "c", "https://c.example"));
        assert(renamer.rename_alias("a", "b", "https://c.example"));  // replaces the alias already named b
        const AliasManager renamed(rename_file.string());
        const std::vector<AliasEntry> after_rename = renamed.get_aliases();
        CHECK_EQ(after_rename.size(), size_t(1));
        CHECK_EQ(after_rename[0].name, std::string("b"));
        CHECK_EQ(after_rename[0].target, std::string("https://c.example"));

        // A rename whose save fails leaves the existing file byte for byte, and memory with the old alias.
        std::ofstream(rename_file) << "[{\"name\": \"a\", \"target\": \"https://a.example\"},"
                                      " {\"name\": \"b\", \"target\": \"https://b.example\"}]\n";
        AliasManager failing_rename(rename_file.string());
        const std::string rename_before = read_all(rename_file);
        signal(SIGXFSZ, SIG_IGN);
        setrlimit(RLIMIT_FSIZE, &tiny);
        const auto rename_failed = failing_rename.rename_alias("a", "a2", "https://a2.example");
        setrlimit(RLIMIT_FSIZE, &old_limit);
        signal(SIGXFSZ, SIG_DFL);
        assert(!rename_failed && has(rename_failed, "File too large"));
        CHECK_EQ(read_all(rename_file), rename_before);
        const std::vector<AliasEntry> kept_names = failing_rename.get_aliases();
        CHECK_EQ(kept_names.size(), size_t(2));
        CHECK_EQ(kept_names[0].name, std::string("a"));
        CHECK_EQ(kept_names[0].target, std::string("https://a.example"));
        CHECK_EQ(kept_names[1].name, std::string("b"));

        // Fields Nexus does not use survive add, rename and remove of other entries.
        const fs::path extra_file = dir / "extra.json";
        // The comment needs escaping on the way back out: a quote, a backslash, a tab, a control char, non-ASCII.
        std::ofstream(extra_file) << R"([{"name": "a", "target": "https://a.example", "comment": "say \"hi\" \\ )"
                                     R"(\t \u0001 é", "tags": [1, true, null, {"k": "v"}]},)"
                                     R"( {"name": "b", "target": "https://b.example"}])"
                                  << "\n";
        AliasManager extras(extra_file.string());
        assert(extras.add_alias("c", "https://c.example"));
        assert(extras.remove_alias("b"));
        assert(extras.rename_alias("a", "a2", "https://a2.example"));
        const AliasManager reloaded(extra_file.string());
        const std::vector<AliasEntry> after_edits = reloaded.get_aliases();
        CHECK_EQ(after_edits.size(), size_t(2));
        const AliasEntry& kept = after_edits[0];
        CHECK_EQ(kept.name, std::string("a2"));
        CHECK_EQ(kept.extra.size(), size_t(2));
        CHECK_EQ(kept.extra[0].first, std::string("comment"));
        CHECK_EQ(kept.extra[0].second.string, std::string("say \"hi\" \\ \t \x01 \xc3\xa9"));
        CHECK_EQ(kept.extra[1].second.array.size(), size_t(4));
        CHECK_EQ(kept.extra[1].second.array[3].find("k")->string, std::string("v"));

        fs::remove_all(dir);
    }

    std::cout << "All Alias tests passed successfully!\n";
    return 0;
}
