#pragma once

#include <cstdint>

namespace WmInfo {

/// @brief What the workspace bar can show on the running compositor.
enum class Support : uint8_t {
	None,         // no backend can reach the compositor
	Workspaces,   // workspaces and the active one, but no window counts
	WindowCounts, // workspaces with the windows on each
};

/// @brief Predicts what WmInfo::start would get, without starting a backend: it looks for the compositors' IPC
/// sockets and asks the Wayland registry whether ext-workspace-v1 is offered. For KWin it assumes the
/// window-counting script loads.
[[nodiscard]] Support probe_support();

/// @brief Predicts whether WmInfo::has_focused_window would be true, the same way as probe_support.
[[nodiscard]] bool probe_focused_window();

/// @brief Predicts whether the workspace overview works on the running compositor, the same way as probe_support.
[[nodiscard]] bool probe_overview();

}
