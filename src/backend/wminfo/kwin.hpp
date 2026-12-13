#pragma once

#include <array>
#include <cstdint>
#include <span>

#include "backend/wminfo/wminfo.hpp"

// KWin backend over D-Bus: private to the wminfo layer. Virtual desktops and the current one come from KWin's
// VirtualDesktopManager. KWin publishes no window list, so a small KWin script is loaded that reports the windows
// on each desktop back to this process; until its first report, has_window_counts() is false. Monitors stay
// empty: desktops span every output.

namespace KWin {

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
bool                                            has_window_counts();

}
