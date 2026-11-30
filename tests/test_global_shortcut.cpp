// The X11 listener starts only when the X11 backend is selected. Session type comes from the environment;
// the bus address is bogus so no real portal is ever asked.
#include "nexus/ui/global_shortcut.hpp"
#include "check.hpp"
#include <QCoreApplication>
#include <cstdlib>
#include <string>

namespace {
void set_session(const char* type, const char* wayland_display, const char* desktop) {
    setenv("XDG_SESSION_TYPE", type, 1);
    setenv("XDG_CURRENT_DESKTOP", desktop, 1);
    if (wayland_display) {
        setenv("WAYLAND_DISPLAY", wayland_display, 1);
    } else {
        unsetenv("WAYLAND_DISPLAY");
    }
}
}  // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    setenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent/nexus-test-bus", 1);
    // No X server needed: with the X11 backend the listener thread starts, fails to open the display and exits.
    unsetenv("DISPLAY");

    set_session("x11", nullptr, "KDE");
    {
        nexus::ui::GlobalShortcutManager manager;
        CHECK_EQ(static_cast<int>(manager.backend()), static_cast<int>(nexus::utils::HotkeyBackend::X11Grab));
        assert(manager.start());
        manager.stop();
    }

    // Wayland without a portal: nothing delivers the key, so no X11 listener must start.
    set_session("wayland", "wayland-nexus-test", "sway");
    {
        nexus::ui::GlobalShortcutManager manager;
        CHECK_EQ(static_cast<int>(manager.backend()), static_cast<int>(nexus::utils::HotkeyBackend::None));
        assert(!manager.start());
        // Nothing can bind the key here, so a saved shortcut is honestly reported as not grabbed.
        assert(!manager.apply_shortcut("Ctrl+Alt+Space"));
    }

    set_session("wayland", "wayland-nexus-test", "GNOME");
    {
        nexus::ui::GlobalShortcutManager manager;
        CHECK_EQ(static_cast<int>(manager.backend()), static_cast<int>(nexus::utils::HotkeyBackend::GnomeCustom));
        assert(!manager.start());
        // The GNOME custom keybinding is written from the saved shortcut, so applying it succeeds.
        assert(manager.apply_shortcut("Ctrl+Alt+Space"));
        assert(!manager.apply_shortcut("Ctrl+Alt+"));
    }
    return 0;
}
