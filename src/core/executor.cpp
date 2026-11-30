#include "nexus/core/executor.hpp"
#include "nexus/utils/logger.hpp"
#include "nexus/utils/xdg.hpp"
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <spawn.h>
#include <fcntl.h>
#include <sstream>
#include <vector>
#include <set>
#include <string_view>
#include <cstring>
#include <cstdlib>
#include <cerrno>
#include <system_error>
#include <thread>
#include <optional>
#include <utility>
#include <algorithm>
#include <csignal>
#include <mutex>
#include <poll.h>
#include <signal.h>

extern char** environ;

namespace nexus::core {

namespace {

// Environment for launched programs. Inside an AppImage the launcher's own bundle variables are removed so they
// don't re-theme system apps or leak the mount path. The theme variable is dropped too: the AppImage startup
// hook sets it and keeps no record of a user's own value, so the two can't be told apart.
class ChildEnvironment {
public:
    ChildEnvironment() {
        const bool in_appimage = !utils::appimage_root().empty();
        const std::set<std::string_view> bundle_vars = {"APPDIR", "APPIMAGE", "ARGV0", "OWD", "QT_QPA_PLATFORMTHEME"};
        for (char** entry = environ; entry && *entry; ++entry) {
            const std::string_view line = *entry;
            const std::string_view name = line.substr(0, line.find('='));
            if (in_appimage && bundle_vars.contains(name)) continue;
            kept_.emplace_back(line);
        }
        for (auto& line : kept_) pointers_.push_back(line.data());
        pointers_.push_back(nullptr);
    }

    [[nodiscard]] char** get() { return pointers_.data(); }

private:
    std::vector<std::string> kept_;
    std::vector<char*> pointers_;
};

bool is_executable_file(const std::filesystem::path& file) {
    std::error_code ec;
    return std::filesystem::is_regular_file(file, ec) && access(file.c_str(), X_OK) == 0;
}

// A name with a '/' is a path; any other name is looked up in $PATH, like execvp does.
bool resolves_to_program(const std::string& name) {
    if (name.find('/') != std::string::npos) return is_executable_file(name);
    // With PATH unset, glibc's execvp searches /bin:/usr/bin; do the same.
    const char* path = std::getenv("PATH");
    std::stringstream dirs(path ? path : "/bin:/usr/bin");
    std::string dir;
    while (std::getline(dirs, dir, ':')) {
        // An empty entry would mean the working directory; refusing that is the safer reading.
        if (dir.empty()) continue;
        if (is_executable_file(std::filesystem::path(dir) / name)) return true;
    }
    return false;
}

}  // namespace

std::optional<std::vector<std::string>> Executor::parse_desktop_exec(std::string_view exec_line) {
    // Pass 1: the "string" escapes of the Desktop Entry spec (the file loader keeps values raw).
    std::string text;
    for (size_t i = 0; i < exec_line.size(); ++i) {
        char c = exec_line[i];
        if (c == '\\' && i + 1 < exec_line.size()) {
            const char n = exec_line[i + 1];
            if (n == 's') {
                text.push_back(' ');
                ++i;
                continue;
            }
            if (n == 'n') {
                text.push_back('\n');
                ++i;
                continue;
            }
            if (n == 't') {
                text.push_back('\t');
                ++i;
                continue;
            }
            if (n == 'r') {
                text.push_back('\r');
                ++i;
                continue;
            }
            if (n == '\\') {
                text.push_back('\\');
                ++i;
                continue;
            }
        }
        text.push_back(c);
    }

    // Pass 2: the Exec quoting rules, plus field-code handling.
    std::vector<std::string> args;
    std::string cur;
    bool has_arg = false;  // a quoted or literal char was seen (field codes alone don't count)
    bool in_quotes = false;
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (in_quotes) {
            if (c == '"') {
                in_quotes = false;
                continue;
            }
            if (c == '\\' && i + 1 < text.size() && strchr("\"`$\\", text[i + 1])) {
                cur.push_back(text[++i]);
                continue;
            }
        } else {
            if (c == '"') {
                in_quotes = true;
                has_arg = true;
                continue;
            }
            if (c == ' ' || c == '\t' || c == '\n') {
                if (has_arg) args.push_back(std::move(cur));
                cur.clear();
                has_arg = false;
                continue;
            }
        }
        if (c == '%' && i + 1 < text.size()) {
            const char n = text[i + 1];
            if (n == '%') {
                cur.push_back('%');
                has_arg = true;
                ++i;
                continue;
            }
            // Nexus never passes files/URLs, so every known field code expands to nothing.
            if (strchr("fFuUdDnNikvmc", n) != nullptr) {
                ++i;
                continue;
            }
        }
        cur.push_back(c);
        has_arg = true;
    }
    if (in_quotes) return std::nullopt;
    if (has_arg) args.push_back(std::move(cur));
    if (args.empty() || args.front().empty()) return std::nullopt;
    return args;
}

utils::Status Executor::launch_desktop_exec(std::string_view exec_line, bool terminal) {
    auto args = parse_desktop_exec(exec_line);
    if (!args) {
        NEXUS_LOG_WARN("Cannot launch malformed or empty desktop command");
        return utils::Status::error("can't launch: the command is empty or malformed");
    }
    if (terminal) {
        // Some terminals hand an -e argument they can't execute to `sh -c`, so only a real program goes through.
        if (!resolves_to_program(args->front())) {
            NEXUS_LOG_WARN("Refusing terminal launch: \"" + args->front() + "\" is not a program");
            const std::string program = "\"" + args->front() + "\"";
            return utils::Status::error("can't open " + program + " in a terminal: not an executable program");
        }
        // argv form of -e (no shell); works with xterm-style emulators.
        args->insert(args->begin(), {"x-terminal-emulator", "-e"});
    }
    return spawn_detached(*args);
}

namespace {

// Empty when the command succeeded.
std::string failure_reason(int status) {
    if (WIFSIGNALED(status)) return "killed by signal " + std::to_string(WTERMSIG(status));
    if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
        return "exited with status " + std::to_string(WEXITSTATUS(status));
    }
    return {};
}

// Waits for `pid` on a detached thread so it never lingers as a zombie and its exit status isn't lost.
void reap_shell_child(pid_t pid, std::string command, ShellFailureFn on_failure) {
    auto wait_and_report = [pid, command = std::move(command), on_failure = std::move(on_failure)]() {
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        const std::string reason = failure_reason(status);
        if (on_failure && !reason.empty()) on_failure(command, reason);
    };
    try {
        std::thread(wait_and_report).detach();
    } catch (const std::system_error&) {
        // No thread available: reap only if already done; never block the UI thread.
        int status = 0;
        waitpid(pid, &status, WNOHANG);
        NEXUS_LOG_WARN("launch_shell_command: could not start reaper thread; child may linger as a zombie");
    }
}

// Only async-signal-safe calls: this runs between fork and exec, where a stdio lock held by another thread
// would deadlock freopen.
void redirect_stdio_to_null() {
    const int null_fd = open("/dev/null", O_RDWR);
    if (null_fd < 0) return;  // run the command anyway
    dup2(null_fd, STDIN_FILENO);
    dup2(null_fd, STDOUT_FILENO);
    dup2(null_fd, STDERR_FILENO);
    if (null_fd > STDERR_FILENO) close(null_fd);
}

}  // namespace

utils::Status Executor::launch_shell_command(std::string_view command, ShellFailureFn on_failure) {
    if (command.empty()) return utils::Status::error("can't run: the shell command is empty");

    std::string cmd_str(command);
    NEXUS_LOG_INFO("Executing command: " + cmd_str);

    ChildEnvironment env;  // built before fork: the child must not allocate
    pid_t pid = fork();
    if (pid < 0) {
        const int err = errno;
        NEXUS_LOG_ERROR("fork() failed");
        return utils::Status::from_errno("can't start the shell", err);
    }

    if (pid == 0) {
        // Own session: the command survives Nexus quitting and gets no terminal signals.
        setsid();
        signal(SIGPIPE, SIG_DFL);  // Nexus ignores SIGPIPE (spawn_with_pipes); commands expect the default
        redirect_stdio_to_null();

        execle("/bin/sh", "sh", "-c", cmd_str.c_str(), static_cast<char*>(nullptr), env.get());
        _exit(127);  // the shell's own "cannot execute" status
    }

    reap_shell_child(pid, std::move(cmd_str), std::move(on_failure));
    return {};
}

utils::Status Executor::spawn_detached(const std::vector<std::string>& args) {
    if (args.empty()) return utils::Status::error("can't start: no program given");

    std::vector<char*> argv;
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);

    posix_spawnattr_t attr;
    posix_spawn_file_actions_t actions;

    if (posix_spawnattr_init(&attr) != 0 || posix_spawn_file_actions_init(&actions) != 0) {
        if (posix_spawnattr_init(&attr) == 0) {
            posix_spawnattr_destroy(&attr);
        }
        if (posix_spawn_file_actions_init(&actions) == 0) {
            posix_spawn_file_actions_destroy(&actions);
        }
        return utils::Status::error("can't start \"" + args[0] + "\": out of resources");
    }

    int stdin_fd = open("/dev/null", O_RDONLY);
    int stdout_fd = open("/dev/null", O_WRONLY);
    int stderr_fd = open("/dev/null", O_WRONLY);

    if (stdin_fd >= 0) {
        posix_spawn_file_actions_adddup2(&actions, stdin_fd, STDIN_FILENO);
    }
    if (stdout_fd >= 0) {
        posix_spawn_file_actions_adddup2(&actions, stdout_fd, STDOUT_FILENO);
    }
    if (stderr_fd >= 0) {
        posix_spawn_file_actions_adddup2(&actions, stderr_fd, STDERR_FILENO);
    }

    sigset_t sigpipe_only;
    sigemptyset(&sigpipe_only);
    sigaddset(&sigpipe_only, SIGPIPE);
    posix_spawnattr_setsigdefault(&attr, &sigpipe_only);  // Nexus ignores SIGPIPE; apps expect the default
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID | POSIX_SPAWN_SETSIGDEF);

    pid_t pid = 0;
    ChildEnvironment env;
    int rc = posix_spawnp(&pid, argv[0], &actions, &attr, argv.data(), env.get());

    if (stdin_fd >= 0) close(stdin_fd);
    if (stdout_fd >= 0) close(stdout_fd);
    if (stderr_fd >= 0) close(stderr_fd);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    if (rc != 0) return utils::Status::from_errno("can't start \"" + args[0] + "\"", rc);
    // Reap in a detached waiter so the child never lingers as a zombie.
    try {
        std::thread([pid] {
            int st = 0;
            while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
            }
        }).detach();
    } catch (const std::system_error&) {
        // No thread available: reap only if already done; never block the UI thread.
        int st = 0;
        waitpid(pid, &st, WNOHANG);
        NEXUS_LOG_WARN("spawn_detached: could not start reaper thread; child may linger as a zombie");
    }
    return {};
}

bool Executor::run_capture(const std::vector<std::string>& args, std::string& output,
                           std::chrono::milliseconds timeout) {
    output.clear();
    if (args.empty()) return false;

    int out_pipe[2];
    if (pipe2(out_pipe, O_CLOEXEC) != 0) return false;

    std::vector<char*> argv;
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&actions, out_pipe[1], STDOUT_FILENO);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    sigset_t sigpipe_only;
    sigemptyset(&sigpipe_only);
    sigaddset(&sigpipe_only, SIGPIPE);
    posix_spawnattr_setsigdefault(&attr, &sigpipe_only);  // Nexus ignores SIGPIPE; tools expect the default
    // Its own process group, so a timeout also kills whatever the child started.
    posix_spawnattr_setpgroup(&attr, 0);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETPGROUP);

    pid_t pid = 0;
    ChildEnvironment env;
    const int rc = posix_spawnp(&pid, argv[0], &actions, &attr, argv.data(), env.get());
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    close(out_pipe[1]);
    if (rc != 0) {
        close(out_pipe[0]);
        return false;
    }

    constexpr std::size_t kMaxOutput = 64 * 1024;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    // Stays true unless stdout reaches EOF in time: a timeout or a truncated output both count as failure.
    bool failed = true;
    while (output.size() < kMaxOutput) {
        const auto left = deadline - std::chrono::steady_clock::now();
        const auto left_ms = std::chrono::duration_cast<std::chrono::milliseconds>(left).count();
        if (left_ms <= 0) break;
        pollfd pfd{out_pipe[0], POLLIN, 0};
        const int ready = poll(&pfd, 1, static_cast<int>(left_ms));
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) break;
        char chunk[4096];
        const ssize_t n = read(out_pipe[0], chunk, sizeof chunk);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            failed = n < 0;  // 0 is EOF: the child closed stdout
            break;
        }
        output.append(chunk, static_cast<size_t>(n));
    }
    close(out_pipe[0]);

    // A child can close stdout and keep running, so the wait is bounded by the same deadline.
    int status = 0;
    pid_t reaped = 0;
    while (!failed && reaped == 0 && std::chrono::steady_clock::now() < deadline) {
        reaped = waitpid(pid, &status, WNOHANG);
        if (reaped < 0 && errno == EINTR) reaped = 0;
        if (reaped == 0) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (reaped != pid) failed = true;
    // Kill only while unreaped, so the pid can't have been reused; the child itself may have left its group.
    if (reaped == 0) {
        kill(-pid, SIGKILL);
        kill(pid, SIGKILL);
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
    }
    return !failed && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

ChildProcess::ChildProcess(ChildProcess&& o) noexcept
    : pid_(std::exchange(o.pid_, -1)), in_(std::exchange(o.in_, -1)), out_(std::exchange(o.out_, -1)),
      buf_(std::move(o.buf_)) {}

ChildProcess& ChildProcess::operator=(ChildProcess&& o) noexcept {
    if (this != &o) {
        terminate(std::chrono::milliseconds(0));
        pid_ = std::exchange(o.pid_, -1);
        in_ = std::exchange(o.in_, -1);
        out_ = std::exchange(o.out_, -1);
        buf_ = std::move(o.buf_);
    }
    return *this;
}

bool ChildProcess::write_line(std::string_view line) {
    if (in_ < 0) return false;
    size_t done = 0;
    while (done < line.size()) {
        const ssize_t n = write(in_, line.data() + done, line.size() - done);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return false;  // EAGAIN (pipe full), EPIPE (child gone), ...
        done += static_cast<size_t>(n);
        if (done < line.size()) return false;  // partial line written: stream is desynchronised
    }
    return true;
}

ChildProcess::ReadStatus ChildProcess::read_line(std::string& line, std::chrono::steady_clock::time_point deadline,
                                                 const std::atomic<bool>& cancel, std::size_t max_bytes) {
    using clock = std::chrono::steady_clock;
    bool polled = false;
    for (;;) {
        const size_t nl = buf_.find('\n');
        if (nl != std::string::npos) {
            if (nl > max_bytes) return ReadStatus::TooLong;
            line.assign(buf_, 0, nl);
            buf_.erase(0, nl + 1);
            return ReadStatus::Line;
        }
        if (buf_.size() > max_bytes) return ReadStatus::TooLong;
        if (cancel.load()) return ReadStatus::Cancelled;
        if (out_ < 0) return ReadStatus::Closed;

        // Checked on every pass, not only when poll() times out: a trickling child must not hold us past it.
        if (polled && clock::now() >= deadline) return ReadStatus::Timeout;
        polled = true;
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - clock::now());
        const int slice = static_cast<int>(std::clamp<long long>(left.count(), 0, 5));
        pollfd p{out_, POLLIN, 0};
        const int rc = poll(&p, 1, slice);
        if (rc < 0 && errno != EINTR) return ReadStatus::Closed;
        if (rc > 0) {
            char chunk[4096];
            const ssize_t n = read(out_, chunk, sizeof chunk);
            if (n == 0) return ReadStatus::Closed;
            if (n < 0 && errno != EINTR && errno != EAGAIN) return ReadStatus::Closed;
            if (n > 0) buf_.append(chunk, static_cast<size_t>(n));
        }
    }
}

void ChildProcess::terminate(std::chrono::milliseconds grace) {
    if (in_ >= 0) close(in_);
    if (out_ >= 0) close(out_);
    in_ = out_ = -1;
    if (pid_ <= 0) return;
    const auto until = std::chrono::steady_clock::now() + grace;
    // Wait without reaping: an unreaped child keeps its pid, so the group signal below can't hit a reused id.
    bool still_ours = true;
    for (;;) {
        siginfo_t info{};
        const int rc = waitid(P_PID, static_cast<id_t>(pid_), &info, WEXITED | WNOHANG | WNOWAIT);
        if (rc < 0 && errno == EINTR) continue;
        if (rc < 0) {
            still_ours = false;  // already reaped elsewhere: the pid may belong to someone else now
            break;
        }
        if (info.si_pid == pid_) break;
        if (std::chrono::steady_clock::now() >= until) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    if (still_ours) {
        // The group signal ends what the child started; the child itself is signalled too, as it may have left
        // its group.
        kill(-pid_, SIGKILL);
        kill(pid_, SIGKILL);
        int st = 0;
        while (waitpid(pid_, &st, 0) < 0 && errno == EINTR) {
        }
    }
    pid_ = -1;
    buf_.clear();
}

ChildProcess Executor::spawn_with_pipes(const std::vector<std::string>& args, const std::filesystem::path& cwd) {
    if (args.empty()) return {};
    static std::once_flag sigpipe_once;
    std::call_once(sigpipe_once, [] { signal(SIGPIPE, SIG_IGN); });

    int to_child[2], from_child[2];
    if (pipe2(to_child, O_CLOEXEC) != 0) return {};
    if (pipe2(from_child, O_CLOEXEC) != 0) {
        close(to_child[0]);
        close(to_child[1]);
        return {};
    }
    int log_fd = -1;
    if (!cwd.empty()) {
        const int log_flags = O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC;
        log_fd = open((cwd / "plugin.log").c_str(), log_flags, 0600);
    }

    std::vector<char*> argv;
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, to_child[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, from_child[1], STDOUT_FILENO);
    if (log_fd >= 0) posix_spawn_file_actions_adddup2(&actions, log_fd, STDERR_FILENO);
    else posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    if (!cwd.empty()) posix_spawn_file_actions_addchdir_np(&actions, cwd.c_str());

    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    sigset_t sigpipe_only;
    sigemptyset(&sigpipe_only);
    sigaddset(&sigpipe_only, SIGPIPE);
    posix_spawnattr_setsigdefault(&attr, &sigpipe_only);
    // Its own process group (pgid = pid), so terminate() can reach the processes it starts too.
    posix_spawnattr_setpgroup(&attr, 0);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETPGROUP);

    pid_t pid = 0;
    ChildEnvironment env;
    const int rc = posix_spawn(&pid, argv[0], &actions, &attr, argv.data(), env.get());
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    close(to_child[0]);
    close(from_child[1]);
    if (log_fd >= 0) close(log_fd);
    if (rc != 0) {
        close(to_child[1]);
        close(from_child[0]);
        return {};
    }
    fcntl(to_child[1], F_SETFL, fcntl(to_child[1], F_GETFL) | O_NONBLOCK);
    return ChildProcess(pid, to_child[1], from_child[0]);
}

utils::Status Executor::open_path_or_url(std::string_view target) {
    if (target.empty()) return utils::Status::error("can't open: nothing to open");
    return spawn_detached({"xdg-open", std::string(target)});
}

}  // namespace nexus::core
