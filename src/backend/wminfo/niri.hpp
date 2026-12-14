#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>

#include "backend/wminfo/wminfo.hpp"

namespace Niri {

namespace Raw {

struct Workspace {
	uint64_t                   id{};
	int32_t                    idx{}; // 1-based position on its output
	std::optional<std::string> name;
	std::optional<std::string> output;
	bool                       is_active{};
	bool                       is_focused{};
};

struct Window {
	uint64_t                   id{};
	std::optional<uint64_t>    workspace_id;
	std::optional<std::string> title;
	std::optional<std::string> app_id;
	bool                       is_focused{};
};

struct Logical {
	int32_t  x{};
	int32_t  y{};
	uint32_t width{}; // scale and rotation applied
	uint32_t height{};
	double   scale{1.0};
};

struct Output {
	std::string            name;
	std::optional<Logical> logical; // absent while the output is disabled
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
