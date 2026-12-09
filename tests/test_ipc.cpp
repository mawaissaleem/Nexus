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
#include <unistd.h>

using namespace nexus;

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    const QString name = QString("nexus_test_ipc_%1").arg(getpid());

    // Name choice is pure: a usable runtime dir wins, otherwise the name carries the uid. No socket is touched.
    const std::string run_dir = std::filesystem::temp_directory_path().string();
    CHECK_EQ(ui::ipc_socket_name_for(run_dir.c_str(), 1234, "/tmp").toStdString(), run_dir + "/nexus_launcher_ipc");
    CHECK_EQ(ui::ipc_socket_name_for(nullptr, 1234, "/tmp").toStdString(), std::string("nexus_launcher_ipc_1234"));
    CHECK_EQ(ui::ipc_socket_name_for("", 1234, "/tmp").toStdString(), std::string("nexus_launcher_ipc_1234"));
    CHECK_EQ(ui::ipc_socket_name_for("relative/dir", 7, "/tmp").toStdString(), std::string("nexus_launcher_ipc_7"));
    CHECK_EQ(ui::ipc_socket_name_for("/nonexistent_nexus_run_dir", 7, "/tmp").toStdString(),
             std::string("nexus_launcher_ipc_7"));
    assert(name != ui::ipc_socket_name_for(run_dir.c_str(), getuid(), "/tmp"));
    assert(name != ui::ipc_socket_name_for(nullptr, getuid(), "/tmp"));

    // A 200-char runtime dir or TMPDIR would overflow sun_path: the bare name, or a full path in /tmp.
    const std::filesystem::path long_base =
        std::filesystem::temp_directory_path() / ("nexus_test_ipc_" + std::to_string(getpid()));
    const std::string long_dir = (long_base / std::string(200, 'y')).string();
    std::filesystem::create_directories(long_dir);
    CHECK_EQ(ui::ipc_socket_name_for(nullptr, 7, long_dir).toStdString(), std::string("/tmp/nexus_launcher_ipc_7"));
    CHECK_EQ(ui::ipc_socket_name_for(long_dir.c_str(), 7, "/tmp").toStdString(), std::string("nexus_launcher_ipc_7"));

    // Client and server both read the name from the environment: with that long TMPDIR it is the /tmp path.
    const char* old_tmp = std::getenv("TMPDIR");
    const char* old_run = std::getenv("XDG_RUNTIME_DIR");
    const std::string saved_tmp = old_tmp ? old_tmp : "";
    const std::string saved_run = old_run ? old_run : "";
    setenv("TMPDIR", long_dir.c_str(), 1);
    unsetenv("XDG_RUNTIME_DIR");
    CHECK_EQ(ui::ipc_socket_name().toStdString(), "/tmp/nexus_launcher_ipc_" + std::to_string(getuid()));
    if (old_tmp) {
        setenv("TMPDIR", saved_tmp.c_str(), 1);
    } else {
        unsetenv("TMPDIR");
    }
    if (old_run) setenv("XDG_RUNTIME_DIR", saved_run.c_str(), 1);
    std::error_code cleanup_ec;
    std::filesystem::remove_all(long_base, cleanup_ec);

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
