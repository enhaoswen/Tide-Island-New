#pragma once

// Compositor-specific extras on top of ext-background-effect, which can only clip blur to whole logical pixels.
// A backend tells its compositor to follow the surface's alpha instead, so the blur edge matches the drawn shape.

namespace Wayland {
class Surface;
}

namespace CompositorEffects {

/// @brief Starts the backend of the detected compositor, if there is one, and applies the blur shape.
/// @param surface The island's surface; it must outlive stop().
/// @param tint_alpha Alpha of the island background; pixels well below it are left unblurred.
void start(Wayland::Surface& surface, float tint_alpha);

/// @brief Closes the connection and frees its memory; rules already sent stay until the compositor reloads.
void stop();

/// @brief Returns true while the compositor clips blur to the alpha of every surface in the island's namespace.
[[nodiscard]] bool is_blur_shaped();

/// @brief Returns the fd to poll for compositor events, or -1.
[[nodiscard]] int get_fd();

/// @brief Handles poll results for get_fd(); reapplies the blur shape when the compositor dropped it.
void process();

}
