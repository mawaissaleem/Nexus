#include "nexus/providers/dangerous_command.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

namespace nexus::providers {

namespace {

using Words = std::vector<std::string>;

// Commands that are dangerous whatever their arguments.
constexpr std::array<std::string_view, 11> kAlwaysDangerous = {
    "dd", "shred", "wipefs", "fdisk", "parted", "sfdisk", "shutdown", "reboot", "poweroff", "halt", "mkfs"};
// Words that only run another command: the next word is the real one.
constexpr std::array<std::string_view, 8> kWrappers = {"sudo", "doas",    "env",  "nohup",
                                                       "time", "command", "exec", "xargs"};
// Options of a wrapper that take the next word as their value, so `sudo -u bob rm` skips "bob" too.
constexpr std::array<std::pair<std::string_view, std::string_view>, 54> kValueOptions = {{
    {"exec", "-a"},
    {"sudo", "--user"},
    {"sudo", "--auth-type"},
    {"sudo", "--login-class"},
    {"sudo", "--group"},
    {"sudo", "--chdir"},
    {"sudo", "--chroot"},
    {"sudo", "--host"},
    {"sudo", "--prompt"},
    {"sudo", "--role"},
    {"sudo", "--type"},
    {"sudo", "--other-user"},
    {"sudo", "--close-from"},
    {"sudo", "--command-timeout"},
    {"env", "--unset"},
    {"env", "--chdir"},
    {"env", "--split-string"},
    {"time", "--output"},
    {"time", "--format"},
    {"xargs", "--arg-file"},
    {"xargs", "--delimiter"},
    {"xargs", "--max-args"},
    {"xargs", "--max-chars"},
    {"xargs", "--max-procs"},
    {"xargs", "--process-slot-var"},
    {"sudo", "-u"},
    {"sudo", "-a"},
    {"sudo", "-c"},
    {"sudo", "-g"},
    {"sudo", "-C"},
    {"sudo", "-D"},
    {"sudo", "-h"},
    {"sudo", "-p"},
    {"sudo", "-r"},
    {"sudo", "-R"},
    {"sudo", "-t"},
    {"sudo", "-U"},
    {"sudo", "-T"},
    {"doas", "-u"},
    {"doas", "-a"},
    {"doas", "-C"},
    {"env", "-u"},
    {"env", "-C"},
    {"env", "-S"},
    {"time", "-o"},
    {"time", "-f"},
    {"xargs", "-a"},
    {"xargs", "-d"},
    {"xargs", "-E"},
    {"xargs", "-I"},
    {"xargs", "-L"},
    {"xargs", "-n"},
    {"xargs", "-P"},
    {"xargs", "-s"},
}};
// Every other long option of a wrapper; an optional value only comes as `--opt=value`. Listed so a unique prefix
// resolves like getopt and an exact name wins: `sudo --login` is not the value option --login-class.
constexpr std::array<std::pair<std::string_view, std::string_view>, 46> kNoValueLongOptions = {{
    {"sudo", "--askpass"},
    {"sudo", "--background"},
    {"sudo", "--bell"},
    {"sudo", "--edit"},
    {"sudo", "--help"},
    {"sudo", "--list"},
    {"sudo", "--login"},
    {"sudo", "--non-interactive"},
    {"sudo", "--preserve-env"},
    {"sudo", "--preserve-groups"},
    {"sudo", "--remove-timestamp"},
    {"sudo", "--reset-timestamp"},
    {"sudo", "--set-home"},
    {"sudo", "--shell"},
    {"sudo", "--stdin"},
    {"sudo", "--validate"},
    {"sudo", "--version"},
    {"env", "--block-signal"},
    {"env", "--debug"},
    {"env", "--default-signal"},
    {"env", "--help"},
    {"env", "--ignore-environment"},
    {"env", "--ignore-signal"},
    {"env", "--list-signal-handling"},
    {"env", "--null"},
    {"env", "--version"},
    {"time", "--append"},
    {"time", "--help"},
    {"time", "--portability"},
    {"time", "--quiet"},
    {"time", "--verbose"},
    {"time", "--version"},
    {"xargs", "--eof"},
    {"xargs", "--exit"},
    {"xargs", "--help"},
    {"xargs", "--interactive"},
    {"xargs", "--max-lines"},
    {"xargs", "--no-run-if-empty"},
    {"xargs", "--null"},
    {"xargs", "--open-tty"},
    {"xargs", "--replace"},
    {"xargs", "--show-limits"},
    {"xargs", "--verbose"},
    {"xargs", "--version"},
    {"nohup", "--help"},
    {"nohup", "--version"},
}};
// Short options whose value is optional: only the rest of their own cluster, never the next word (`xargs -i rm`).
constexpr std::array<std::pair<std::string_view, std::string_view>, 3> kOptionalValueOptions = {{
    {"xargs", "-e"},
    {"xargs", "-i"},
    {"xargs", "-l"},
}};
// Value options whose value is a command line the wrapper splits into words and runs.
constexpr std::array<std::pair<std::string_view, std::string_view>, 2> kCommandLineOptions = {{
    {"env", "-S"},
    {"env", "--split-string"},
}};
// Shell keywords that can stand before a command, as in `then reboot` or `{ rm -rf /; }`.
constexpr std::array<std::string_view, 9> kKeywords = {"if", "then", "else", "elif", "while", "until", "do", "{", "!"};
constexpr std::array<std::string_view, 5> kShells = {"sh", "bash", "dash", "zsh", "ksh"};
constexpr std::array<std::string_view, 3> kPowerActions = {"poweroff", "reboot", "halt"};
constexpr std::array<std::string_view, 4> kDevicePrefixes = {"/dev/sd", "/dev/hd", "/dev/vd", "/dev/nvme"};

template <typename Table, typename Value> bool contains(const Table& table, const Value& value) {
    return std::find(table.begin(), table.end(), value) != table.end();
}

// Splits into simple commands at ; | & newline ( ) and backtick. Quotes group words and are dropped; an unquoted
// '>' becomes a word of its own. shortcut: no backslash escapes, upgrade if misses show up.
std::vector<Words> split_commands(std::string_view text) {
    std::vector<Words> commands(1);
    std::string word;
    bool in_word = false;
    char quote = 0;

    auto end_word = [&]() {
        if (!in_word) return;
        commands.back().push_back(word);
        word.clear();
        in_word = false;
    };

    for (const char c : text) {
        if (quote != 0) {
            if (c == quote) {
                quote = 0;
            } else {
                word += c;
            }
        } else if (c == '\'' || c == '"') {
            quote = c;
            in_word = true;
        } else if (std::string_view(";|&\n()`").find(c) != std::string_view::npos) {
            end_word();
            commands.emplace_back();
        } else if (c == '>') {
            end_word();
            commands.back().push_back(">");
        } else if (std::isspace(static_cast<unsigned char>(c)) != 0) {
            end_word();
        } else {
            word += c;
            in_word = true;
        }
    }
    end_word();
    return commands;
}

// A single-dash cluster such as -rf or -Rf.
bool is_short_cluster(const std::string& word) { return word.size() > 1 && word[0] == '-' && word[1] != '-'; }

// A short cluster containing any of `letters`.
bool has_short_flag(const Words& words, std::string_view letters) {
    return std::any_of(words.begin(), words.end(), [&](const std::string& w) {
        return is_short_cluster(w) && w.find_first_of(letters) != std::string::npos;
    });
}

bool has_word(const Words& words, std::string_view wanted) {
    return std::any_of(words.begin(), words.end(), [&](const std::string& w) { return w == wanted; });
}

bool is_env_assignment(const std::string& word) {
    return word.find('=') != std::string::npos && word[0] != '=' && word[0] != '-';
}

// `> /dev/sda` and friends: redirecting into a disk device overwrites it.
bool redirects_into_device(const Words& words) {
    for (size_t i = 0; i + 1 < words.size(); ++i) {
        if (words[i] != ">") continue;
        const std::string& target = words[i + 1];
        const bool is_device = std::any_of(kDevicePrefixes.begin(), kDevicePrefixes.end(),
                                           [&](std::string_view prefix) { return target.starts_with(prefix); });
        if (is_device) return true;
    }
    return false;
}

// The entry of kValueOptions for `wrapper` that `name` spells out, or empty when `name` takes no value. getopt
// accepts any unique prefix of a long option, so `sudo --us bob` means --user; an ambiguous one runs nothing.
std::string_view find_value_option(std::string_view wrapper, std::string_view name) {
    for (const auto& [owner, option] : kValueOptions) {
        if (owner == wrapper && option == name) return option;
    }
    const bool is_long = name.starts_with("--") && name.size() > 2;
    if (!is_long) return {};
    std::string_view match;
    int matches = 0;
    for (const auto& [owner, option] : kValueOptions) {
        if (owner != wrapper || !option.starts_with(name)) continue;
        match = option;
        ++matches;
    }
    for (const auto& [owner, option] : kNoValueLongOptions) {
        if (owner == wrapper && option.starts_with(name)) ++matches;
    }
    // An exact no-value name also lands here as a match of its own, so `--login` never becomes --login-class.
    if (matches != 1) return {};
    return match;
}

// A wrapper option read like getopt: which value option it is (empty if none), its value, and the words it spans.
struct WrapperOption {
    std::string_view name;
    std::string value;
    size_t length = 1;
};

WrapperOption read_option(const Words& words, size_t i, std::string_view wrapper) {
    const std::string& word = words[i];
    WrapperOption option;
    size_t value_start = std::string::npos;  // npos: the value is the next word
    if (is_short_cluster(word)) {
        // The first value option takes the rest of the cluster as its value, or the next word when it closes the
        // cluster (`sudo -iu bob rm` skips "bob", `sudo -uroot rm` skips nothing more).
        for (size_t k = 1; k < word.size(); ++k) {
            const std::string letter = std::string("-") + word[k];
            // `xargs -in rm` is -i with value "n": the rest of the cluster is used up, the next word stays.
            const std::pair<std::string_view, std::string_view> key{wrapper, letter};
            if (contains(kOptionalValueOptions, key)) break;
            option.name = find_value_option(wrapper, letter);
            if (option.name.empty()) continue;
            if (k + 1 < word.size()) value_start = k + 1;
            break;
        }
    } else {
        const size_t equals = word.find('=');
        option.name = find_value_option(wrapper, std::string_view(word).substr(0, equals));
        if (equals != std::string::npos) value_start = equals + 1;
    }
    if (option.name.empty()) return option;
    if (value_start != std::string::npos) {
        option.value = word.substr(value_start);
        return option;
    }
    option.length = 2;
    if (i + 1 < words.size()) option.value = words[i + 1];
    return option;
}

// The last path component, so `/usr/bin/sudo` is read as sudo.
std::string_view program_name(std::string_view path) {
    const size_t slash = path.rfind('/');
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

bool is_dangerous_argv_impl(const Words& words, int split_depth);

// `env -S` puts the words of its value where the option stood, so `env -S 'rm -rf' /` runs rm -rf /.
// shortcut: env's own backslash escapes and ${VAR} are not expanded, upgrade if misses show up.
bool runs_dangerous_split_string(const std::string& value, const Words& words, size_t rest, int split_depth) {
    // Each level copies the rest of the line, so a long pasted chain would get slow; nobody nests this deep.
    constexpr int kMaxSplitDepth = 8;
    if (split_depth >= kMaxSplitDepth) return true;
    Words expanded = {"env"};
    // env has no separators, so the pieces split_commands cuts at ; | & are joined back into one argv.
    for (const Words& piece : split_commands(value)) expanded.insert(expanded.end(), piece.begin(), piece.end());
    const auto rest_begin = words.begin() + static_cast<std::ptrdiff_t>(std::min(rest, words.size()));
    expanded.insert(expanded.end(), rest_begin, words.end());
    return is_dangerous_argv_impl(expanded, split_depth + 1);
}

// `sh -c "<script>"` (also clusters like -lc) runs its script argument, so that script is checked too.
bool runs_dangerous_script(const Words& args) {
    for (size_t i = 0; i + 1 < args.size(); ++i) {
        const bool is_c_option = is_short_cluster(args[i]) && args[i].find('c') != std::string::npos;
        if (is_c_option) return is_dangerous_command(args[i + 1]);
    }
    return false;
}

// shortcut: `nice`/`watch` prefixes and globs like `chmod -R 777 /*` are missed, upgrade if they show up in practice.
bool is_dangerous_argv_impl(const Words& words, int split_depth) {
    size_t i = 0;
    std::string_view wrapper;
    // Skip what stands before the real command: wrappers, keywords, VAR=x and wrapper options with their values.
    while (i < words.size()) {
        const std::string& word = words[i];
        // An option like `--prompt=/xargs` or an assignment like `X=/xargs` names no program, so it keeps the wrapper.
        const bool is_wrapper =
            !word.starts_with('-') && !is_env_assignment(word) && contains(kWrappers, program_name(word));
        if (is_wrapper) wrapper = program_name(word);
        const bool is_prefix_word = is_wrapper || contains(kKeywords, word) || is_env_assignment(word);
        if (is_prefix_word) {
            ++i;
            continue;
        }
        const bool is_option = i > 0 && word.starts_with('-');
        if (!is_option) break;
        // `command -v dd` only looks the name up.
        const bool has_lookup_flag = is_short_cluster(word) && word.find_first_of("vV") != std::string::npos;
        if (wrapper == "command" && has_lookup_flag) return false;

        const WrapperOption option = read_option(words, i, wrapper);
        const std::pair<std::string_view, std::string_view> key{wrapper, option.name};
        if (contains(kCommandLineOptions, key)) {
            return runs_dangerous_split_string(option.value, words, i + option.length, split_depth);
        }
        i += option.length;
    }
    if (i >= words.size()) return false;

    const std::string_view name = program_name(words[i]);
    const Words args(words.begin() + static_cast<std::ptrdiff_t>(i) + 1, words.end());

    if (contains(kAlwaysDangerous, name) || name.starts_with("mkfs.")) return true;
    if (contains(kShells, name)) return runs_dangerous_script(args);
    if (name == "rm") return has_short_flag(args, "rRf") || has_word(args, "--recursive") || has_word(args, "--force");
    if (name == "systemctl") {
        return std::any_of(args.begin(), args.end(), [](const std::string& a) { return contains(kPowerActions, a); });
    }
    if (name == "chmod" || name == "chown") {
        return (has_short_flag(args, "R") || has_word(args, "--recursive")) && has_word(args, "/");
    }
    return false;
}

bool is_dangerous_simple_command(const Words& words) {
    return redirects_into_device(words) || is_dangerous_argv_impl(words, 0);
}

}  // namespace

bool is_dangerous_argv(const std::vector<std::string>& argv) { return is_dangerous_argv_impl(argv, 0); }

bool is_dangerous_command(std::string_view command_line) {
    // The fork bomb is punctuation only, so match it with the whitespace removed.
    std::string compact;
    std::copy_if(command_line.begin(), command_line.end(), std::back_inserter(compact),
                 [](char c) { return std::isspace(static_cast<unsigned char>(c)) == 0; });
    if (compact.find(":(){:|:&};:") != std::string::npos) return true;

    const auto commands = split_commands(command_line);
    return std::any_of(commands.begin(), commands.end(), is_dangerous_simple_command);
}

}  // namespace nexus::providers
