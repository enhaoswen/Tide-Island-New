#pragma once

#include <cstdint>
#include <string_view>

namespace WmInfo {

/// @brief A Wayland compositor the island can recognize; only some of them have a backend.
enum class Compositor : uint8_t {
	Unknown,
	Hyprland,
	Niri,
	Sway,
	River,
	Wayfire,
	Labwc,
	Dwl,
	KWin,
	Mutter,
	Cosmic,
	Weston,
};

/// @brief How a compositor was recognized, from most to least reliable.
enum class DetectSource : uint8_t {
	None,
	Process, // the process that owns the Wayland socket
	Ipc,     // a compositor-specific IPC variable such as HYPRLAND_INSTANCE_SIGNATURE
	Desktop, // XDG_CURRENT_DESKTOP or XDG_SESSION_DESKTOP
};

/// @brief The detected compositor and the evidence behind it.
struct Detection {
	Compositor   compositor{Compositor::Unknown};
	DetectSource source{DetectSource::None};
};

/// @brief Detects the running Wayland compositor. Asks the owner of the Wayland socket first, since environment
/// variables can be inherited from another session, then falls back to the environment.
[[nodiscard]] Detection detect_compositor();

/// @brief Returns a display name such as "Hyprland", or "unknown".
[[nodiscard]] std::string_view get_name(Compositor compositor);

/// @brief Returns a display name such as "socket owner", or "none".
[[nodiscard]] std::string_view get_name(DetectSource source);

}
