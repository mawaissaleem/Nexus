#include "nexus/ui/ipc.hpp"
#include "nexus/utils/logger.hpp"
#include <QDir>
#include <QLocalSocket>
#include <cstdlib>
#include <filesystem>
#include <sys/socket.h>
#include <unistd.h>

namespace nexus::ui {

namespace {

// sun_path holds 108 bytes on Linux; stay well below it.
constexpr std::size_t kMaxSocketPath = 100;

}  // namespace

QString ipc_socket_name_for(const char* runtime_dir, unsigned uid, const std::string& temp_dir) {
    std::error_code ec;
    const std::filesystem::path dir = runtime_dir ? runtime_dir : "";
    if (dir.is_absolute() && std::filesystem::is_directory(dir, ec)) {
        const std::string path = (dir / "nexus_launcher_ipc").string();
        if (path.size() < kMaxSocketPath) return QString::fromStdString(path);
    }
    const std::string bare = "nexus_launcher_ipc_" + std::to_string(uid);
    if (temp_dir.size() + 1 + bare.size() < kMaxSocketPath) return QString::fromStdString(bare);
    // Too long for any TMPDIR/XDG_RUNTIME_DIR: /tmp, the same place Qt uses by default. The server still
    // makes the socket user-only (UserAccessOption) and removes only a stale socket there.
    return QString::fromStdString("/tmp/" + bare);
}

QString ipc_socket_name() {
    return ipc_socket_name_for(std::getenv("XDG_RUNTIME_DIR"), getuid(), QDir::tempPath().toStdString());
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
