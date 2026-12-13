#pragma once

#include <array>
#include <cstdint>
#include <span>

#include "backend/wminfo/wminfo.hpp"

// Generic backend over the ext-workspace-v1 Wayland protocol, for compositors without an IPC backend here
// (COSMIC, labwc, Jay, Mango and others). Private to the wminfo layer. It has its own Wayland connection.
//
// The protocol carries no window list and no focus, so window counts stay 0 and the focused monitor is the one
// whose workspace was activated last. Workspaces are numbered by their position in the focused monitor's group.

namespace ExtWorkspace {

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

}
