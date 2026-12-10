#include "nexus/ui/gui_app.hpp"
#include "nexus/app/services.hpp"
#include "nexus/core/gnome_keybinding.hpp"
#include "nexus/index/file_watcher.hpp"
#include "nexus/ui/global_shortcut.hpp"
#include "nexus/ui/ipc.hpp"
#include "nexus/ui/launcher_window.hpp"
#include "nexus/ui/settings_dialog.hpp"
#include "nexus/utils/logger.hpp"
#include "nexus/utils/shortcut.hpp"
#include <QApplication>
#include <QClipboard>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QMimeData>
#include <QIcon>
#include <QLocalServer>
#include <QLocalSocket>
#include <QMenu>
#include <QMessageBox>
#include <QStringList>
#include <QSystemTrayIcon>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>

namespace nexus::ui {
namespace {

// Shows "failed" tray messages for actions that could not start and for shell commands whose exit is seen on a
// reaper thread. Reaper threads are detached and can outlive the GUI, so close() makes later reports no-ops and
// waits out one in progress.
class FailureRelay {
public:
    explicit FailureRelay(QSystemTrayIcon* tray) : tray_(tray) {}

    void report(const std::string& command, const std::string& reason) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (tray_ == nullptr) return;
        const QString text = QString::fromStdString("\"" + command + "\" failed:\n" + reason);
        QSystemTrayIcon* tray = tray_;
        QMetaObject::invokeMethod(
            tray, [tray, text]() { tray->showMessage("Nexus", text, QSystemTrayIcon::Warning, 8000); },
            Qt::QueuedConnection);
    }

    void close() {
        std::lock_guard<std::mutex> lock(mutex_);
        tray_ = nullptr;
    }

private:
    std::mutex mutex_;
    QSystemTrayIcon* tray_;
};

// Owns the launcher, tray, IPC server, shortcut grab, settings dialog, watchers and index threads.
// Member order is destruction order in reverse: threads and watchers outlive the widgets their callbacks touch.
class GuiApp {
public:
    GuiApp(QApplication& app, core::ConfigManager& config, core::AliasManager& aliases)
        : app_(app), config_(config), aliases_(aliases), services_(app::make_services(config, aliases)),
          file_watcher_(
              services_.db,
              [this]() { QMetaObject::invokeMethod(&app_, [this]() { start_rebuild(); }, Qt::QueuedConnection); }),
          theme_(config.get_theme()), failures_(std::make_shared<FailureRelay>(&tray_icon_)),
          launcher_(std::make_unique<LauncherWindow>(
              services_.engine, theme_, config, ConfirmFn{},
              [relay = failures_](const std::string& command, const std::string& reason) {
                  relay->report(command, reason);
              })) {
        // First (and every startup) file index build runs off the UI thread. Until the very first build lands,
        // `file ` queries return nothing; afterwards they keep serving the previous index while a rebuild runs.
        startup_index_thread_ = std::thread([this, options = app::file_index_options(config_)]() {
            // Apps installed while Nexus was off; also starts the app and file watchers (stopped in run()).
            app::rebuild_indexes(services_, file_watcher_, config_, options, quitting_);
            QMetaObject::invokeMethod(&app_, [this]() { rebuild_finished(); }, Qt::QueuedConnection);
        });

        // Clipboard history: every change is offered to the provider, which applies the disable switch and dedup.
        QObject::connect(QGuiApplication::clipboard(), &QClipboard::dataChanged, [this]() {
            const auto* data = QGuiApplication::clipboard()->mimeData();
            if (!data || !data->hasText()) return;
            const bool secret = data->data("x-kde-passwordManagerHint") == "secret";
            services_.clipboard->add(data->text().toStdString(), secret);
        });
        QObject::connect(launcher_.get(), &LauncherWindow::settings_requested, [this]() { show_settings(); });
        setup_ipc();
        setup_shortcut();
        setup_tray();
        report_startup_problems();
    }

    int run(bool start_with_settings) {
        // Show initially so user sees it right away on first run
        if (start_with_settings) {
            show_settings();
        } else {
            launcher_->show_launcher();
        }

        NEXUS_LOG_INFO("Nexus is running in the background. Press " + config_.get_shortcut() + " to toggle.");
        const int rc = app_.exec();
        failures_->close();  // a command that fails after this point is no longer reported
        quitting_ = true;    // walkers poll this, so quit mid-build returns within one directory entry
        if (startup_index_thread_.joinable()) startup_index_thread_.join();
        if (rebuild_thread_.joinable())
            rebuild_thread_.join();  // quit during a rebuild: wait, never destroy a joinable thread
        file_watcher_.stop();
        services_.app_indexer->stop_watching();
        app::shutdown_services(services_);
        return rc;
    }

private:
    QString shortcut_text() const { return QString::fromStdString(config_.get_shortcut()); }

    // One dialog at a time: created on first use, then shown again.
    void show_settings() {
        if (!settings_) {
            SettingsHooks hooks;
            hooks.apply_shortcut = [this](const std::string& text) { return apply_shortcut(text); };
            if (shortcut_mgr_.backend() == utils::HotkeyBackend::GnomeCustom) {
                hooks.setup_gnome_shortcut = [this]() { return setup_gnome_shortcut(); };
            }
            // Search directories added/removed in Settings take effect without a restart.
            hooks.directories_changed = [this]() { start_rebuild(); };
            // Switching files or applications on starts its indexing, off stops its watcher; no restart needed.
            hooks.provider_toggled = [this](const std::string& id) {
                if (app::is_indexed_provider(id)) start_rebuild();
            };
            for (const auto& p : services_.engine->providers()) hooks.providers.emplace_back(p->id(), p->name());
            settings_ = std::make_unique<SettingsDialog>(config_, aliases_, theme_, std::move(hooks));
        }
        settings_->refresh_from_config();
        settings_->show();
        settings_->raise();
        settings_->activateWindow();
    }

    // Settings dialog applies a new shortcut: persist, re-grab, refresh labels.
    utils::Status apply_shortcut(const std::string& text) {
        utils::Status saved = config_.set_shortcut(text);
        if (!saved) return saved;
        tray_icon_.setToolTip("Nexus Launcher (" + shortcut_text() + ")");
        toggle_action_->setText("Toggle Launcher (" + shortcut_text() + ")");
        if (!shortcut_mgr_.apply_shortcut(text)) {
            return utils::Status::error("saved " + text + ", but can't grab it: global shortcuts don't work here");
        }
        if (shortcut_mgr_.backend() == utils::HotkeyBackend::GnomeCustom) {
            // An existing GNOME keybinding of ours would keep the old key; move it too.
            const auto updated = core::update_gnome_binding(text, core::system_gsettings());
            if (updated && !updated->ok) return utils::Status::error("saved " + text + ", but " + updated->message);
        }
        return {};
    }

    // The Settings button: writes the GNOME custom keybinding for the configured shortcut.
    std::string setup_gnome_shortcut() {
        const std::string binary = QCoreApplication::applicationFilePath().toStdString();
        return core::setup_gnome_shortcut(config_.get_shortcut(), binary, core::system_gsettings()).message;
    }

    // Single-instance IPC server for instant toggle from shortcuts.
    void setup_ipc() {
        ipc_server_ = std::make_unique<QLocalServer>(&app_);
        const QString socket_name = ipc_socket_name();
        if (socket_name.isEmpty()) return;  // no safe socket folder (already logged): run without IPC
        ipc_server_->setSocketOptions(QLocalServer::UserAccessOption);
        QLocalServer::removeServer(socket_name);  // Clean any previous stale socket file
        if (!ipc_server_->listen(socket_name)) {
            NEXUS_LOG_WARN("Could not start IPC server: " + ipc_server_->errorString().toStdString());
            return;
        }
        NEXUS_LOG_INFO("Nexus IPC server listening on: " + socket_name.toStdString());
        QObject::connect(ipc_server_.get(), &QLocalServer::newConnection, [this]() {
            QLocalSocket* client = ipc_server_->nextPendingConnection();
            if (!client) return;
            QObject::connect(client, &QLocalSocket::readyRead, [this, client]() {
                const QString msg = QString::fromUtf8(client->readAll()).trimmed();
                if (msg == "TOGGLE") {
                    launcher_->toggle_launcher();
                } else if (msg == "SHOW") {
                    launcher_->show_launcher();
                } else if (msg == "HIDE") {
                    launcher_->hide_launcher();
                } else if (msg == "SETTINGS") {
                    show_settings();
                } else {
                    handle_ipc_clipboard_command(msg, *services_.clipboard);  // unknown messages: ignored
                }
            });
        });
    }

    // Global hotkey manager (native X11 listener for X11 sessions).
    void setup_shortcut() {
        QObject::connect(&shortcut_mgr_, &GlobalShortcutManager::activated, [this]() { launcher_->toggle_launcher(); });
        QObject::connect(&shortcut_mgr_, &GlobalShortcutManager::grab_failed, [this](const QString& msg) {
            // Without a portal the single tray notice covers it; don't stack a second popup for the same cause.
            const bool portal = shortcut_mgr_.backend() == utils::HotkeyBackend::Portal;
            if (utils::is_wayland_session() && !portal) {
                NEXUS_LOG_WARN("Global shortcut grab failed: " + msg.toStdString());
                return;
            }
            // A portal failure message already says where to set the key; picking another in Settings won't help.
            if (portal) {
                QMessageBox::warning(nullptr, "Nexus global shortcut", msg);
                return;
            }
            QMessageBox::warning(nullptr, "Nexus global shortcut", msg + "\nChoose another one in Settings.");
        });
        QObject::connect(&shortcut_mgr_, &GlobalShortcutManager::compositor_decides, [this](const QString& msg) {
            QString text = msg;
            auto icon = QSystemTrayIcon::Information;
            // Merged-in startup problems are warnings, so the balloon keeps their icon.
            if (startup_balloon_unread()) {
                text = startup_balloon_text_ + "\n\n" + msg;
                icon = QSystemTrayIcon::Warning;
            }
            tray_icon_.showMessage("Nexus", text, icon, 8000);
        });
        shortcut_mgr_.apply_shortcut(config_.get_shortcut());
    }

    void setup_tray() {
        QIcon icon = QIcon::fromTheme("system-search");
        if (icon.isNull()) icon = QIcon::fromTheme("application-x-executable");
        tray_icon_.setIcon(icon);
        tray_icon_.setToolTip("Nexus Launcher (" + shortcut_text() + ")");

        toggle_action_ = tray_menu_.addAction("Toggle Launcher (" + shortcut_text() + ")");
        QObject::connect(toggle_action_, &QAction::triggered, [this]() { launcher_->toggle_launcher(); });
        QObject::connect(tray_menu_.addAction("Settings..."), &QAction::triggered, [this]() { show_settings(); });
        QObject::connect(tray_menu_.addAction("Rebuild Indexes"), &QAction::triggered, [this]() { start_rebuild(); });
        tray_menu_.addSeparator();
        QObject::connect(tray_menu_.addAction("Quit"), &QAction::triggered, [this]() {
            shortcut_mgr_.stop();
            app_.quit();
        });

        tray_icon_.setContextMenu(&tray_menu_);
        QObject::connect(&tray_icon_, &QSystemTrayIcon::activated, [this](QSystemTrayIcon::ActivationReason reason) {
            if (reason == QSystemTrayIcon::Trigger) launcher_->toggle_launcher();
        });

        if (QSystemTrayIcon::isSystemTrayAvailable()) tray_icon_.show();
    }

    // Once per process start, only when no hotkey backend works; empty otherwise.
    std::string shortcut_hint() const {
        const auto backend = shortcut_mgr_.backend();
        if (backend == utils::HotkeyBackend::GnomeCustom) {
            return "Global shortcuts don't work on Wayland. Open Nexus Settings and click \"Set up GNOME shortcut\", "
                   "or bind `nexus --toggle` in GNOME's keyboard settings.";
        }
        if (backend == utils::HotkeyBackend::None) {
            return "Global shortcuts don't work on Wayland. Bind `nexus --toggle` to a key in your "
                   "compositor settings.";
        }
        return "";
    }

    // A later balloon replaces the startup one; while that is still on screen, the new one carries both.
    bool startup_balloon_unread() const {
        return startup_balloon_age_.isValid() && startup_balloon_age_.elapsed() < kStartupBalloonMs;
    }

    // Once per start: settings, aliases or history that fell back to defaults or memory would otherwise only be logged.
    void report_startup_problems() {
        const bool tray = QSystemTrayIcon::isSystemTrayAvailable();
        const std::string hint = shortcut_hint();
        if (!hint.empty()) NEXUS_LOG_WARN(hint);
        // Without a tray the hint is only logged. With one it shares the balloon: a second would replace the first.
        const std::string balloon_hint = tray ? hint : std::string();
        const std::string problems = app::startup_problems(config_, aliases_, *services_.db, balloon_hint);
        if (problems.empty()) return;
        const QString text = QString::fromStdString(problems);
        if (tray) {
            startup_balloon_text_ = text;
            startup_balloon_age_.start();
            tray_icon_.showMessage("Nexus", text, QSystemTrayIcon::Warning, kStartupBalloonMs);
            return;
        }
        // No tray (common on GNOME): a box that doesn't block startup.
        auto* box = new QMessageBox(QMessageBox::Warning, "Nexus", text);
        box->setAttribute(Qt::WA_DeleteOnClose);
        box->show();
    }

    // One index build at a time (UI-thread state): a request during a build is remembered and run once it finishes,
    // so a build with an older directory list can never overwrite a newer one.
    void rebuild_finished() {
        rebuilding_ = false;
        if (std::exchange(rebuild_requested_, false)) start_rebuild();
    }

    // Rescan off the UI thread. Every rebuild is bracketed by arm()/resume() (see FileWatcher); builds are
    // serialised above, so arm/resume never overlap. A kernel event overflow also asks for a full rebuild.
    void start_rebuild() {
        if (rebuilding_) {
            rebuild_requested_ = true;
            return;
        }
        rebuilding_ = true;
        if (rebuild_thread_.joinable()) rebuild_thread_.join();  // previous worker already finished
        tray_icon_.showMessage("Nexus", "Rebuilding indexes...", QSystemTrayIcon::Information, 3000);
        rebuild_thread_ = std::thread([this, options = app::file_index_options(config_)]() {
            const app::IndexCounts counts = app::rebuild_indexes(services_, file_watcher_, config_, options, quitting_);
            QMetaObject::invokeMethod(
                &tray_icon_,
                [this, counts]() {
                    tray_icon_.showMessage("Nexus", rebuilt_message(counts), QSystemTrayIcon::Information, 3000);
                    rebuild_finished();
                },
                Qt::QueuedConnection);
        });
    }

    // A switched-off provider was not indexed, so the tray leaves it out instead of reporting 0.
    static QString rebuilt_message(const app::IndexCounts& counts) {
        QStringList parts;
        if (counts.apps) parts << QString("%1 apps").arg(*counts.apps);
        if (counts.files) parts << QString("%1 files").arg(*counts.files);
        if (parts.isEmpty()) return "Application and file indexing is switched off";
        return QString("Indexes rebuilt (%1)").arg(parts.join(", "));
    }

    QApplication& app_;
    core::ConfigManager& config_;
    core::AliasManager& aliases_;
    app::Services services_;
    std::atomic<bool> quitting_{false};
    static constexpr int kStartupBalloonMs = 15000;
    QString startup_balloon_text_;
    QElapsedTimer startup_balloon_age_;
    bool rebuilding_ = true;  // the startup build counts: until it lands, requests are queued
    bool rebuild_requested_ = false;
    index::FileWatcher file_watcher_;
    std::thread startup_index_thread_;
    std::thread rebuild_thread_;
    ThemeController theme_;
    std::shared_ptr<FailureRelay> failures_;  // declared before launcher_, which holds a copy
    std::unique_ptr<LauncherWindow> launcher_;
    std::unique_ptr<QLocalServer> ipc_server_;
    GlobalShortcutManager shortcut_mgr_;
    QSystemTrayIcon tray_icon_;
    QMenu tray_menu_;
    QAction* toggle_action_ = nullptr;
    std::unique_ptr<SettingsDialog> settings_;
};

}  // namespace

int run_gui(QApplication& app, const std::vector<std::string>& args, core::ConfigManager& config,
            core::AliasManager& aliases) {
    // Another instance already running: hand the command over and exit.
    const char* cmd = ipc_command_for_args(args);
    if (send_ipc_command(ipc_socket_name(), cmd)) {
        NEXUS_LOG_INFO(std::string("Nexus already running, sent ") + cmd);
        return 0;
    }

    // No instance and the user asked for settings: start one with the dialog open.
    GuiApp gui(app, config, aliases);
    return gui.run(std::string_view(cmd) == kIpcSettings);
}

}  // namespace nexus::ui
