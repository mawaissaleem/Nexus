#pragma once

#include "nexus/providers/clipboard_provider.hpp"
#include <QString>
#include <string>
#include <vector>

namespace nexus::ui {

inline constexpr const char* kIpcClearClipboard = "CLEAR_CLIPBOARD";
inline constexpr const char* kIpcSettings = "SETTINGS";
inline constexpr const char* kIpcNoop = "NOOP";  // the server ignores it: used to hand over without any effect

// Socket path for one user: inside an absolute, existing `runtime_dir` when it fits the unix socket limit, else
// `<temp_dir>/nexus-<uid>/ipc` in a user-only (0700) folder; `fallback_base` replaces a temp dir too long for
// that limit. Empty means no safe folder: run without IPC.
QString ipc_socket_name_for(const char* runtime_dir, unsigned uid, const std::string& temp_dir,
                            const std::string& fallback_base);

// The path this user's launcher listens on, from $XDG_RUNTIME_DIR, the temp dir and the current uid.
QString ipc_socket_name();

// The command a second start sends to a running instance, found anywhere in the arguments because Qt options
// (-style fusion, -platform xcb) can come first. The first command wins; a session-restore start (-session)
// sends the no-op so it neither toggles nor shows anything; no command at all means toggle.
const char* ipc_command_for_args(const std::vector<std::string>& args);

// True only when the process at the other end of unix socket `fd` runs as this user. False for a bad fd.
bool peer_is_same_user(int fd);

// Single-instance client: hands the fixed command `cmd` to the instance listening on `socket_name`.
// False for an empty name, when none is listening, or when the listener belongs to another user
// (a squatted socket in /tmp).
bool send_ipc_command(const QString& socket_name, const char* cmd);

// Server side of the commands that touch services rather than windows. True when `msg` was one of them.
bool handle_ipc_clipboard_command(const QString& msg, providers::ClipboardProvider& clipboard);

}  // namespace nexus::ui
