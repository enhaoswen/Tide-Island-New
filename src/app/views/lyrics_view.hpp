#pragma once

#include "scene/context.hpp"
#include "utils/struct.hpp"

// Lyrics page: cover, current lyric line and visualizer.
namespace LyricsView {

/// @brief Builds the page into `page`, a zero-width group at the island's center that the caller owns.
void start(Object::Context& ctx, Object::Handle page, FontHandle font);

/// @brief Shows the current lyric and lays the page out for its width.
/// `should_slide` animates the line change, `should_animate` the layout.
void refresh(bool should_slide, bool should_animate);

/// @brief Reloads the cover image.
void refresh_artwork();

/// @brief Moves the visualizer to an animation phase.
void update_bars(float phase, bool is_active);

/// @brief Returns the island width the current line needs.
[[nodiscard]] float get_width();

}
