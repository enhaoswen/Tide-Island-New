#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "backend/wminfo/wminfo.hpp"

// Sway backend over i3 IPC: private to the wminfo layer. Tracks workspaces, window counts and the active
// workspace; the Windows layer is not supported.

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
	std::string                     type;
	std::optional<int32_t>          num;
	bool                            focused{};
	std::optional<std::string>      name;              // the title of a window
	std::optional<std::string>      app_id;            // null for X11 windows
	std::optional<WindowProperties> window_properties; // X11 windows only
	std::vector<Node>               nodes;
	std::vector<Node>               floating_nodes;
};

}

using WmInfo::k_workspace_count;
using WmInfo::Monitor;
using WmInfo::Update;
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
