#pragma once

#include "scene/context.hpp"
#include "utils/struct.hpp"

// Collapsed page with CPU, memory and battery readings, workspaces and the focused window.
namespace CustomView {

/// @brief Builds the page inside `page`, a zero-width group whose x is the page center, and starts refreshing.
/// Readings refresh together, every `custom_interval` seconds from the settings; workspaces and the focused
/// window follow the window manager. `on_resize` runs whenever a refresh changes the width.
void start(Object::Context& ctx, Object::Handle page, FontHandle font, void (*on_resize)());

/// @brief Stops refreshing and destroys the page's nodes.
void stop();

/// @brief Returns true between start and stop.
[[nodiscard]] bool is_alive();

/// @brief Returns the island width the page needs; keeps the last measured width after stop.
[[nodiscard]] float get_width();

}
