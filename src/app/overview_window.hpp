#pragma once

#include <chrono>

// The workspace overview: a window of its own that floats above all others, independent of the island.

namespace OverviewWindow {

/// @brief Opens the overview on the focused monitor, or closes it if it is open.
void toggle();

/// @brief Starts to close the overview; it is destroyed once it has faded out. Safe in its own scene's callbacks.
void close();

/// @brief Destroys the overview at once. Must not be called from its own scene's callbacks.
void shutdown();

/// @brief Asks for a frame after a change to the scene.
void request_redraw();

/// @brief Returns true while a frame is wanted, for a change or an animation.
[[nodiscard]] bool is_frame_wanted();

/// @brief Returns how long the frame cap holds the next frame back; zero or less when it is due.
[[nodiscard]] std::chrono::nanoseconds get_frame_delay(std::chrono::nanoseconds frame_interval);

/// @brief Draws a frame if one is wanted, due and the compositor is ready for it.
void draw_if_ready(std::chrono::nanoseconds frame_interval);

/// @brief Runs the callbacks of input gathered since the last call; call it after every wait of the main loop.
void dispatch_events();

}
