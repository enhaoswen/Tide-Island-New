#pragma once
#include "scene/context.hpp"

#include <utility>

namespace WorkspaceOverview {

/// @brief Size of a workspace cell relative to the monitor's usable area.
inline constexpr float k_workspace_scale{0.18f};

/// @brief Shows the workspaces and their windows on page. on_focus runs after a click has focused a window or
/// workspace, for the caller to close the overview.
void start(Object::Context& context, Object::Handle page, std::pair<float, float> workspace_size, void (*on_focus)());

/// @brief Removes everything start() put on the page.
void stop();

}
