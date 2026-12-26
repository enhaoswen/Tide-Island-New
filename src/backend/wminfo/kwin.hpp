#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "backend/wminfo/wminfo.hpp"

// KWin backend over D-Bus: private to the wminfo layer. KWin publishes no window list, so a small KWin script is
// loaded that reports the desktops, screens and windows back to this process. Until its first report only the
// desktops are known, from KWin's VirtualDesktopManager, and has_window_counts() is false.

namespace KWin {

namespace Raw {

/// @brief What the script reports, as JSON; member names are the keys.
struct Desktop {
	std::string id;
	int32_t     window_count{};
};

struct Focused {
	std::string id; // empty, like the rest, when no window has the focus
	std::string title;
	std::string app_id;
};

struct Screen {
	std::string            name;
	int32_t                x{};
	int32_t                y{};
	int32_t                width{};
	int32_t                height{};
	double                 scale{1.0};
	std::array<int32_t, 4> reserved{}; // left, top, right, bottom
	std::string            desktop;    // id of the desktop it shows
	bool                   is_active{};
};

struct Window {
	std::string id;
	std::string desktop; // the one to draw it on
	int32_t     screen{};
	int32_t     x{}; // decorations included
	int32_t     y{};
	int32_t     width{};
	int32_t     height{};
};

struct Report {
	uint32_t               run{}; // which start of a script it comes from
	std::vector<Desktop>   desktops;
	std::string            current; // id of the desktop shown
	std::optional<Focused> focused; // absent while a panel such as the island has the focus
	std::vector<Screen>    screens;
	std::vector<Window>    windows; // bottom to top; empty unless the Windows layer runs
};

}

using WmInfo::Image;
using WmInfo::k_workspace_count;
using WmInfo::Monitor;
using WmInfo::Update;
using WmInfo::Window;
using WmInfo::Workspace;

bool                                            start();
void                                            stop();
bool                                            is_active();
int                                             get_fd();
void                                            process();
void                                            set_listener(void (*listener)(Update));
std::span<const Monitor>                        get_monitors();
const std::array<Workspace, k_workspace_count>& get_workspaces();
int32_t                                         get_active_workspace();
int32_t                                         get_workspace_limit();
bool                                            has_window_counts();
bool                                            has_focused_window();
WmInfo::FocusedWindow                           get_focused_window();

}

namespace KWin::Windows {

using WmInfo::Windows::Options;

bool                    start(const Options& options = {});
void                    stop();
bool                    is_active();
std::span<const Window> get_windows();
bool                    watch(uint64_t address);
void                    unwatch(uint64_t address);
void                    unwatch_all();
const Image*            get_image(uint64_t address);
bool                    focus(uint64_t address);
bool                    focus_workspace(int32_t id);
bool                    close(uint64_t address);
bool                    move_to_workspace(uint64_t address, int32_t id);
bool                    move_to(uint64_t address, int32_t x, int32_t y);

}
