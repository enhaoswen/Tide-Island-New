#pragma once
#include "scene/context.hpp"

namespace WorkspaceOverview {

/// @brief Size of a workspace cell relative to the monitor's usable area.
inline constexpr float k_workspace_scale{0.18f};

/// @brief Size of a workspace cell, and the scale of the window images shown in it.
struct Cell {
	float width{};
	float height{};
	float image_scale{k_workspace_scale};
};

struct Grid {
	int columns{};
	int rows{};
};

/// @brief Returns how the workspace cells are laid out: five a row, as many as the compositor can have.
[[nodiscard]] Grid get_grid();

/// @brief Shows the workspaces and their windows on page. on_focus runs after a click has focused a window or
/// workspace, for the caller to close the overview.
void start(Object::Context& context, Object::Handle page, const Cell& cell, void (*on_focus)());

/// @brief Removes everything start() put on the page.
void stop();

}
