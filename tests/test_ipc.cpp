// IPC client and the clipboard-clear command. Uses a socket name unique to this process, never the launcher's.
#include "nexus/core/query.hpp"
#include "check.hpp"
#include "nexus/ui/ipc.hpp"
#include <QCoreApplication>
#include <QLocalServer>
#include <QLocalSocket>
#include <QString>
#include <QTimer>
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

using namespace nexus;

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    const QString name = QString("nexus_test_ipc_%1").arg(getpid());

    // Per-process temp root; every fallback folder below is made inside it, never in the shared /tmp.
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / ("nexus_test_ipc_root_" + std::to_string(getpid()));
    std::filesystem::create_directories(root);
    const std::string base = root.string();
    const unsigned uid = getuid();
    const std::string folder = base + "/nexus-" + std::to_string(uid);
    // Stands in for /tmp when the temp dir is too long; it must stay unused while the temp dir fits.
    const std::string fallback = base + "/fallback";
    std::filesystem::create_directory(fallback);

    // A usable runtime dir wins and needs no folder.
    CHECK_EQ(ui::ipc_socket_name_for(base.c_str(), uid, base, fallback).toStdString(), base + "/nexus_launcher_ipc");
    assert(!std::filesystem::exists(folder));

    // Unset, empty, relative or missing runtime dir: a fresh private folder (mode 0700) holds the socket.
    CHECK_EQ(ui::ipc_socket_name_for(nullptr, uid, base, fallback).toStdString(), folder + "/ipc");
    CHECK_EQ(static_cast<int>(std::filesystem::status(folder).permissions() & std::filesystem::perms::mask),
             static_cast<int>(std::filesystem::perms::owner_all));
    // Server and client call it again: the same path, the existing folder is accepted.
    CHECK_EQ(ui::ipc_socket_name_for("", uid, base, fallback).toStdString(), folder + "/ipc");
    CHECK_EQ(ui::ipc_socket_name_for("relative/dir", uid, base, fallback).toStdString(), folder + "/ipc");
    CHECK_EQ(ui::ipc_socket_name_for("/nonexistent_nexus_run_dir", uid, base, fallback).toStdString(), folder + "/ipc");

    // An existing folder open to the group is rejected: no socket path, nothing is changed.
    chmod(folder.c_str(), 0750);
    assert(ui::ipc_socket_name_for(nullptr, uid, base, fallback).isEmpty());
    chmod(folder.c_str(), 0707);
    assert(ui::ipc_socket_name_for(nullptr, uid, base, fallback).isEmpty());
    chmod(folder.c_str(), 0700);
    assert(!ui::ipc_socket_name_for(nullptr, uid, base, fallback).isEmpty());

    // A symlink to a real, private directory is rejected too (lstat, not stat).
    const std::string target = base + "/elsewhere";
    std::filesystem::create_directory(target);
    chmod(target.c_str(), 0700);
    const std::string link_uid = "4242";
    std::filesystem::create_directory_symlink(target, base + "/nexus-" + link_uid);
    assert(ui::ipc_socket_name_for(nullptr, 4242, base, fallback).isEmpty());
    assert(std::filesystem::is_empty(fallback));

    // A temp dir too long for sun_path: the same private folder under the fallback base, so IPC still works.
    const std::string long_dir = base + "/" + std::string(200, 'y');
    std::filesystem::create_directories(long_dir);
    const std::string fallback_folder = fallback + "/nexus-" + std::to_string(uid);
    CHECK_EQ(ui::ipc_socket_name_for(nullptr, uid, long_dir, fallback).toStdString(), fallback_folder + "/ipc");
    CHECK_EQ(static_cast<int>(std::filesystem::status(fallback_folder).permissions() & std::filesystem::perms::mask),
             static_cast<int>(std::filesystem::perms::owner_all));
    // Both too long: no socket, and no folder made in either.
    assert(ui::ipc_socket_name_for(nullptr, uid, long_dir, long_dir).isEmpty());
    assert(std::filesystem::is_empty(long_dir));
    // A runtime dir that exists but is too long for sun_path: the private temp folder instead.
    CHECK_EQ(ui::ipc_socket_name_for(long_dir.c_str(), uid, base, fallback).toStdString(), folder + "/ipc");
    // The accepted fallback path fits sun_path.
    sockaddr_un addr{};
    assert(ui::ipc_socket_name_for(nullptr, uid, base, fallback).toStdString().size() < sizeof(addr.sun_path));

    // Client and server both read the name from the environment: with TMPDIR set it is the private folder path.
    const char* old_tmp = std::getenv("TMPDIR");
    const char* old_run = std::getenv("XDG_RUNTIME_DIR");
    const std::string saved_tmp = old_tmp ? old_tmp : "";
    const std::string saved_run = old_run ? old_run : "";
    setenv("TMPDIR", base.c_str(), 1);
    unsetenv("XDG_RUNTIME_DIR");
    CHECK_EQ(ui::ipc_socket_name().toStdString(), folder + "/ipc");
    if (old_tmp) {
        setenv("TMPDIR", saved_tmp.c_str(), 1);
    } else {
        unsetenv("TMPDIR");
    }
    if (old_run) setenv("XDG_RUNTIME_DIR", saved_run.c_str(), 1);
    // An empty name is never contacted.
    assert(!ui::send_ipc_command(QString(), ui::kIpcClearClipboard));
    std::error_code cleanup_ec;
    std::filesystem::remove_all(root, cleanup_ec);

    // The client only talks to a listener of its own user; a bad fd never passes.
    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    assert(ui::peer_is_same_user(pair[0]));
    close(pair[0]);
    close(pair[1]);
    assert(!ui::peer_is_same_user(-1));

    providers::ClipboardProvider clip(10);
    clip.add("hello");
    auto count = [&] {
        std::atomic<bool> cancel{false};
        return clip.search(core::Query("clip ", "clip "), cancel).size();
    };
    assert(count() == 1);

    // Handler: only the fixed command clears; anything else is ignored.
    assert(!ui::handle_ipc_clipboard_command("TOGGLE", clip) && count() == 1);
    assert(!ui::handle_ipc_clipboard_command("clear_clipboard; rm -rf", clip) && count() == 1);
    assert(ui::handle_ipc_clipboard_command(ui::kIpcClearClipboard, clip) && count() == 0);

    // Command scan: Qt options may come before, between or after it.
    using Args = std::vector<std::string>;
    assert(std::string(ui::ipc_command_for_args(Args{})) == "TOGGLE");
    assert(std::string(ui::ipc_command_for_args(Args{"-style", "fusion"})) == "TOGGLE");
    assert(std::string(ui::ipc_command_for_args(Args{"--hide"})) == "HIDE");
    assert(std::string(ui::ipc_command_for_args(Args{"-style", "fusion", "--settings"})) == "SETTINGS");
    assert(std::string(ui::ipc_command_for_args(Args{"--settings", "-platform", "xcb"})) == "SETTINGS");
    assert(std::string(ui::ipc_command_for_args(Args{"-platform", "xcb", "--show"})) == "SHOW");
    assert(std::string(ui::ipc_command_for_args(Args{"-session", "abc"})) == ui::kIpcNoop);

    // No server listening: the send reports false, nothing else happens.
    QLocalServer::removeServer(name);
    assert(!ui::send_ipc_command(name, ui::kIpcClearClipboard));

    // With a server: the exact message arrives.
    QLocalServer server;
    assert(server.listen(name));
    QString got;
    QObject::connect(&server, &QLocalServer::newConnection, [&] {
        QLocalSocket* c = server.nextPendingConnection();
        QObject::connect(c, &QLocalSocket::readyRead, [&got, c] { got = QString::fromUtf8(c->readAll()); });
    });
    // The client blocks briefly while the server needs the event loop, so send from a pumped timer.
    bool sent = false;
    QTimer::singleShot(0, [&] { sent = ui::send_ipc_command(name, ui::kIpcClearClipboard); });
    QTimer::singleShot(500, &app, &QCoreApplication::quit);
    app.exec();
    assert(sent && got == ui::kIpcClearClipboard);
    return 0;
}
