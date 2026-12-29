#pragma once

#include <cstdint>

#include "scene/context.hpp"
#include "utils/struct.hpp"

// Collapsed island: the clock, with lyrics (drag right) and the custom page (drag left).
namespace SwipeView {

/// @brief Registers the context and page callback.
/// `on_page` runs when a swipe settles or the shown page changes width.
void init(Object::Context& ctx, void (*on_page)(StateType));

/// @brief Builds the pages on the background, showing `page` (Clock, Lyrics or Custom).
void start(Object::Handle bg, StateType page);

/// @brief Destroys the pages and unbinds the drag handlers.
void stop();

/// @brief Returns the width a drag can reach, or 0 when no drag is running.
[[nodiscard]] float get_drag_width();

/// @brief Returns the island width in pixels for a collapsed page.
[[nodiscard]] uint32_t get_width(StateType state);

}
