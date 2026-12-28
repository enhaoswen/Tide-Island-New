#pragma once

#include "scene/context.hpp"

namespace Wayland {
class Surface;
}

namespace WorkspaceOverview {

/// @brief Shows the workspaces and their windows on page, which gets the size they need on the focused monitor.
/// Needs WmInfo::start.
/// @param surface The surface the page is on; it must be ready and outlive stop().
/// @param on_focus Runs after a click has focused a window or workspace, for the caller to close the overview.
void start(Object::Context& context, Object::Handle page, const Wayland::Surface& surface, void (*on_focus)());

/// @brief Removes everything start() put on the page.
void stop();

}
