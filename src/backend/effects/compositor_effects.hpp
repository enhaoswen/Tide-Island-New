#pragma once

// Compositor-specific extras on top of ext-background-effect, which can only clip blur to whole logical pixels.
// A backend tells its compositor to follow the surface's alpha instead, so the blur edge matches the drawn shape.

namespace CompositorEffects {

/// @brief Starts the backend of the detected compositor, if there is one, and applies the blur shape.
/// @param tint_alpha Alpha of the island background; pixels well below it are left unblurred.
void start(float tint_alpha);

/// @brief Closes the connection and frees its memory; rules already sent stay until the compositor reloads.
void stop();

/// @brief Returns the fd to poll for compositor events, or -1.
[[nodiscard]] int get_fd();

/// @brief Handles poll results for get_fd(); reapplies the blur shape when the compositor dropped it.
void process();

}
