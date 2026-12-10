#include "nexus/ui/ipc.hpp"
#include "nexus/utils/logger.hpp"
#include <QDir>
#include <QLocalSocket>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

namespace nexus::ui {

namespace {

// sun_path holds 108 bytes on Linux; stay well below it.
constexpr std::size_t kMaxSocketPath = 100;

// Makes `dir` as a user-only folder, or accepts an existing one only if it is really ours and closed to others.
bool ensure_private_dir(const std::string& dir) {
    if (mkdir(dir.c_str(), 0700) == 0) return true;
    struct stat st {};
    // lstat, not stat: a symlink planted at this name must not be followed.
    if (errno == EEXIST && lstat(dir.c_str(), &st) == 0) {
        const bool real_dir = S_ISDIR(st.st_mode);
        // The real process uid, not the one naming the folder: only this user's own folder is trusted.
        const bool ours = st.st_uid == getuid();
        const bool closed = (st.st_mode & (S_IRWXG | S_IRWXO)) == 0;
        if (real_dir && ours && closed) return true;
    }
    NEXUS_LOG_WARN("Not using " + dir + " for the launcher socket (not a private folder of this user); no IPC");
    return false;
}

}  // namespace

QString ipc_socket_name_for(const char* runtime_dir, unsigned uid, const std::string& temp_dir,
                            const std::string& fallback_base) {
    std::error_code ec;
    const std::filesystem::path dir = runtime_dir ? runtime_dir : "";
    if (dir.is_absolute() && std::filesystem::is_directory(dir, ec)) {
        const std::string path = (dir / "nexus_launcher_ipc").string();
        if (path.size() < kMaxSocketPath) return QString::fromStdString(path);
    }
    // Shared temp dir: the socket lives in a folder only this user can enter, so nobody can squat the name.
    const std::string user_folder = "/nexus-" + std::to_string(uid);
    // A temp dir too long for sun_path falls back to the short base, so a second start still finds the first.
    const bool temp_fits = (temp_dir + user_folder + "/ipc").size() < kMaxSocketPath;
    const std::string& base = temp_fits ? temp_dir : fallback_base;
    const std::string folder = base + user_folder;
    const std::string path = folder + "/ipc";
    if (path.size() >= kMaxSocketPath) {
        NEXUS_LOG_WARN("Temp dir path is too long for the launcher socket; no IPC");
        return {};
    }
    if (!ensure_private_dir(folder)) return {};
    return QString::fromStdString(path);
}

QString ipc_socket_name() {
    return ipc_socket_name_for(std::getenv("XDG_RUNTIME_DIR"), getuid(), QDir::tempPath().toStdString(), "/tmp");
}

const char* ipc_command_for_args(const std::vector<std::string>& args) {
    for (const std::string& arg : args) {
        if (arg == "--hide") return "HIDE";
        if (arg == "--show") return "SHOW";
        if (arg == "--settings" || arg == "settings" || arg == "config") return kIpcSettings;
        if (arg == "--toggle" || arg == "-t") return "TOGGLE";
    }
    for (const std::string& arg : args) {
        if (arg == "-session") return kIpcNoop;
    }
    return "TOGGLE";
}

bool peer_is_same_user(int fd) {
    ucred peer{};
    socklen_t len = sizeof(peer);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) != 0) return false;
    return peer.uid == getuid();
}

bool send_ipc_command(const QString& socket_name, const char* cmd) {
    if (socket_name.isEmpty()) return false;
    QLocalSocket socket;
    socket.connectToServer(socket_name);
    if (!socket.waitForConnected(200)) return false;
    // Another local user could pre-create a socket in shared /tmp; never hand our commands to their process.
    if (!peer_is_same_user(static_cast<int>(socket.socketDescriptor()))) {
        NEXUS_LOG_WARN("Ignoring launcher socket owned by another user: " + socket_name.toStdString());
        socket.abort();
        return false;
    }
    socket.write(cmd);
    socket.flush();
    socket.waitForBytesWritten(200);
    return true;
}

bool handle_ipc_clipboard_command(const QString& msg, providers::ClipboardProvider& clipboard) {
    if (msg != kIpcClearClipboard) return false;
    clipboard.clear();
    return true;
}

}  // namespace nexus::ui
