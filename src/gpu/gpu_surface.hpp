#pragma once

#include <cstdint>

#include <sokol_gfx.h>

struct wl_display;
struct wl_surface;

// The graphics-API half of the Wayland backend. Each executable compiles in one
// implementation: EGL + GLES3 (tide-island-new) or Vulkan (tide-island-new-vulkan).

namespace GpuSurface {

enum class Backend : uint8_t {
	Gles,
	Vulkan,
};

/// @brief Returns the graphics API this executable was built with.
[[nodiscard]] Backend get_backend();

/// @brief Pins the graphics driver to one vendor where possible; call at startup before any threads exist.
void select_driver();

/// @brief The drawable of one Wayland surface.
struct Window;

/// @brief Creates the drawable for `surface` with an initial buffer size. The first call also creates the device,
/// which every window shares and which lives until shutdown.
[[nodiscard]] Window* create_window(wl_display* display,
	wl_surface*                                 surface,
	uint32_t                                    buffer_width,
	uint32_t                                    buffer_height);

/// @brief Waits for the window's GPU work and destroys it; call before destroying its wl_surface.
void destroy_window(Window* window);

/// @brief Announces the buffer size the next frames will be drawn at.
void resize(Window& window, uint32_t buffer_width, uint32_t buffer_height);

/// @brief Returns the environment to pass to sg_setup; needs the device.
[[nodiscard]] sg_environment get_environment();

/// @brief Acquires the frame's render target at the given buffer size; may be invalid (frame is skipped).
[[nodiscard]] sg_swapchain acquire(Window& window, uint32_t buffer_width, uint32_t buffer_height);

/// @brief Presents the frame drawn after acquire; returns false if nothing was committed, which only Vulkan
/// does (no acquired image, or an out-of-date swapchain).
bool present(Window& window);

/// @brief Blocks until queued GPU work completes and lets the driver drop its shader compiler state.
void finish();

/// @brief Returns true if rendering runs on the NVIDIA proprietary driver.
[[nodiscard]] bool is_nvidia();

/// @brief Destroys the device; call after sg_shutdown and once every window is destroyed.
void shutdown();

}
