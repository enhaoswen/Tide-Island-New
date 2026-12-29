#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "utils/page_allocator.hpp"

namespace Wayland {
class Surface;
}

namespace WmInfo {

/// @brief Bitmask of what changed in a single notification.
enum class Update : uint8_t {
	None       = 0,
	Active     = 1, // the active workspace of a monitor, or which monitor is focused
	Workspaces = 2, // monitors or workspaces, including window counts
	Windows    = 4, // window positions, sizes or membership
	Images     = 8, // at least one watched window has a new frame
	Focus      = 16, // the focused window, or its title or app id
};

/// @brief Combines update flags.
[[nodiscard]] constexpr Update operator|(Update a, Update b) {
	return static_cast<Update>(std::to_underlying(a) | std::to_underlying(b));
}

/// @brief Returns true if flag u is set in set.
[[nodiscard]] constexpr bool has_flag(Update set, Update u) {
	return (std::to_underlying(set) & std::to_underlying(u)) != 0;
}

/// @brief An enabled monitor, in logical layout coordinates.
struct Monitor {
	int8_t                  id{};
	int32_t                 x{};
	int32_t                 y{};
	uint16_t                width{}; // scale and rotation applied
	uint16_t                height{};
	float                   scale{1.f};
	std::array<uint16_t, 4> reserved{}; // left, top, right, bottom space taken by bars
	int32_t                 active_workspace{};
	bool                    is_focused{};
	std::string             name;

	/// @brief Compares all fields.
	bool operator==(const Monitor&) const = default;
};

/// @brief Workspaces 1 to k_workspace_count are tracked; special and higher ones are ignored.
inline constexpr int32_t k_workspace_count{10};

/// @brief One of workspaces 1 to k_workspace_count.
struct Workspace {
	int32_t  id{};
	int8_t   monitor{-1}; // -1 while absent
	uint16_t window_count{};
	bool     is_present{}; // the compositor only keeps workspaces that hold windows or are shown
	/// @brief Compares all fields.
	bool operator==(const Workspace&) const = default;
};

/// @brief The focused window; both fields are empty when no window has focus or the backend cannot tell.
struct FocusedWindow {
	std::string_view title;
	std::string_view app_id; // the Wayland app id, or the class of an X11 window
};

/// @brief A mapped window on workspaces 1 to k_workspace_count. Position is in global layout coordinates:
/// subtract its monitor's x and y.
struct Window {
	uint64_t address{};
	uint64_t stable_id{};
	int32_t  workspace{};
	int8_t   monitor{};
	int32_t  x{};
	int32_t  y{};
	uint16_t width{};
	uint16_t height{};
	uint16_t focus_order{}; // 0 = focused most recently
	bool     is_floating{}; // can be moved freely; every window on KWin
	bool     is_hidden{}; // inactive tab of a group
	/// @brief Compares all fields.
	bool operator==(const Window&) const = default;
};

/// @brief A window's latest frame: straight-alpha RGBA8, top-down, tightly packed.
struct Image {
	uint16_t            width{};
	uint16_t            height{};
	uint32_t            serial{}; // increases with every new frame
	PageVector<uint8_t> rgba;
};

/// @brief The parts of the app that use window info at the same time, each with its own start, stop and listener.
enum class Client : uint8_t {
	Island,
	Overview,
};

/// @brief Connects to the running window manager for `client`; clients share one connection. Logs and stays
/// inactive when none is available, since the rest of the island still works without window info. Starting twice
/// is the same as once.
/// Needs Timer::init.
void start(Client client);

/// @brief Ends the use by `client`; the connection closes, and Windows stops, once no client is left. While
/// another one is, whoever started Windows has to stop it.
void stop(Client client);

/// @brief Drops every client and listener and closes the connection.
void shutdown();

/// @brief Returns true between a successful start and stop.
[[nodiscard]] bool is_active();

/// @brief Returns the event descriptor to poll with POLLIN, or -1 while stopped.
[[nodiscard]] int get_fd();

/// @brief Reads pending events and notifies the listeners of changes.
void process();

/// @brief Sets the listener of `client`, invoked with what changed, or removes it with nullptr. Independent of
/// start and stop; every client hears of every change.
void set_listener(Client client, void (*listener)(Update));

/// @brief Returns the enabled monitors; empty while stopped.
[[nodiscard]] std::span<const Monitor> get_monitors();

/// @brief Returns the Wayland::Output::id of the focused monitor, or 0 when unknown, which as SurfaceDesc::output
/// leaves the choice to the compositor.
[[nodiscard]] uint32_t get_focused_output();

/// @brief Returns workspaces 1 to k_workspace_count, index id - 1; all absent while stopped.
[[nodiscard]] const std::array<Workspace, k_workspace_count>& get_workspaces();

/// @brief Returns the active workspace of the focused monitor, or 0 when unknown. May lie outside 1 to 10.
[[nodiscard]] int32_t get_active_workspace();

/// @brief Returns how many workspaces the user can have, at most k_workspace_count. Less only where their number is
/// set in advance, as KWin's virtual desktops are; elsewhere the compositor creates them as needed.
[[nodiscard]] int32_t get_workspace_limit();

/// @brief Returns true if Workspace::window_count is known. Some compositors publish no window list; their
/// counts stay 0, which must not be read as empty.
[[nodiscard]] bool has_window_counts();

/// @brief Returns true if the active backend reports the focused window: Hyprland, niri, Sway and KWin do.
[[nodiscard]] bool has_focused_window();

/// @brief Returns the focused window. Its views stay valid until the next process() or stop(). Always empty
/// when has_focused_window() is false.
[[nodiscard]] FocusedWindow get_focused_window();

namespace Windows {

/// @brief Refresh rates of the Windows layer.
struct Options {
	std::chrono::milliseconds poll_interval{100}; // window geometry
	std::chrono::milliseconds frame_interval{66};
	// Window images are this fraction of the window's logical size, times the scale of the surface
	// showing them so that one image pixel lands on one of its pixels.
	float                   image_scale{0.2f};
	const Wayland::Surface* surface{}; // it must outlive stop(); nullptr for a scale of 1
};

/// @brief Starts tracking windows and capturing. Restarts with new options. Logs and stays inactive when
/// WmInfo::start or Wayland::init has not run.
/// Needs WmInfo::start and Wayland::init for images.
void start(const Options& options = {});

/// @brief Stops tracking windows and capturing and frees every resource of this layer.
void stop();

/// @brief Returns true between a successful start and stop.
[[nodiscard]] bool is_active();

/// @brief Returns the mapped windows on workspaces 1 to k_workspace_count; empty while stopped.
[[nodiscard]] std::span<const Window> get_windows();

/// @brief Starts the live image of the window at `address`, scaled by Options::image_scale; returns false if
/// it cannot be captured.
bool watch(uint64_t address);

/// @brief Stops the live image of one window and frees it.
void unwatch(uint64_t address);

/// @brief Stops every live image.
void unwatch_all();

/// @brief Returns the latest frame of a watched window, or nullptr before the first one.
[[nodiscard]] const Image* get_image(uint64_t address);

// The actions below return false, after logging, if the compositor refused. A window that is already gone is
// left to the next update. The moves are done on return: get_windows() has the new geometry and the listeners
// have been told.

/// @brief Focuses a window and shows its workspace.
bool focus(uint64_t address);

/// @brief Shows workspace `id` and focuses its monitor; the compositor creates the workspace if needed, but none
/// past get_workspace_limit().
bool focus_workspace(int32_t id);

/// @brief Asks a window to close; it may take its time or ask the user first.
bool close(uint64_t address);

/// @brief Moves a window to workspace `id` without following it.
bool move_to_workspace(uint64_t address, int32_t id);

/// @brief Moves a floating window's top-left corner to a point in global layout coordinates.
bool move_to(uint64_t address, int32_t x, int32_t y);

}

}
