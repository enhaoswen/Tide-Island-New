#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "backend/wminfo/wminfo.hpp"

// Sway backend over i3 IPC: private to the wminfo layer. Window images need Sway 1.12, the first version that
// can capture a single window.

namespace Sway {

namespace Raw {

struct Rect {
	int32_t x{};
	int32_t y{};
	int32_t width{};
	int32_t height{};
};

struct Workspace {
	int32_t     num{-1}; // -1 for a workspace whose name does not start with a number
	bool        visible{};
	bool        focused{};
	Rect        rect; // the output's area left by bars
	std::string output;
};

struct Output {
	std::string                name;
	bool                       active{};
	Rect                       rect;
	double                     scale{1.0};
	std::optional<std::string> current_workspace;
	bool                       focused{};
};

struct WindowProperties {
	std::optional<std::string> class_name;
};

struct Node {
	int64_t                         id{};
	std::string                     type;
	std::optional<std::string>      layout;
	Rect                            rect;        // without the title bar
	Rect                            window_rect; // the content of a window, relative to rect
	Rect                            deco_rect;   // the title bar
	std::vector<int64_t>            focus;       // ids of the children, last focused first
	std::optional<int32_t>          num;
	bool                            focused{};
	std::optional<std::string>      name;              // the title of a window
	std::optional<std::string>      app_id;            // null for X11 windows
	std::optional<WindowProperties> window_properties; // X11 windows only
	std::optional<std::string>      foreign_toplevel_identifier;
	std::vector<Node>               nodes;
	std::vector<Node>               floating_nodes;
};

struct CommandResult {
	bool        success{};
	std::string error;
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
WmInfo::FocusedWindow                           get_focused_window();

}

namespace Sway::Windows {

using WmInfo::Windows::Options;

bool                    start(const Options& options = {});
void                    stop();
bool                    is_active();
std::span<const Window> get_windows();
bool                    watch(uint64_t address);
void                    unwatch(uint64_t address);
void                    unwatch_all();
const WmInfo::Image*    get_image(uint64_t address);
bool                    focus(uint64_t address);
bool                    focus_workspace(int32_t id);
bool                    close(uint64_t address);
bool                    move_to_workspace(uint64_t address, int32_t id);
bool                    move_to(uint64_t address, int32_t x, int32_t y);

}
