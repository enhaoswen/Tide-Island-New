#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>

#include "backend/wminfo/wminfo.hpp"

// Hyprland backend: private to the wminfo layer. Its public types are the neutral WmInfo ones;
// only the entry points below are called by the dispatcher.

namespace Hyprland {

namespace Raw {

struct WorkspaceRef {
	std::optional<int32_t> id;
};

struct Monitor {
	int32_t                id{};
	std::string            name;
	int32_t                width{};
	int32_t                height{};
	int32_t                x{};
	int32_t                y{};
	float                  scale{1.f};
	int32_t                transform{};
	std::array<int32_t, 4> reserved{};
	WorkspaceRef           active_workspace;
	bool                   focused{};
	bool                   disabled{};
};

struct Workspace {
	std::optional<int32_t> id;
	std::optional<int32_t> monitor_id;
	int32_t                windows{};
};

struct Client {
	std::string            address;
	bool                   mapped{};
	bool                   hidden{};
	std::array<int32_t, 2> at{};
	std::array<int32_t, 2> size{};
	WorkspaceRef           workspace;
	bool                   floating{};
	int32_t                monitor{};
	int32_t                focus_history_id{};
	std::string            stable_id;
};

struct ActiveWindow {
	std::string title;
	std::string class_name;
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

namespace Hyprland::Windows {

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
