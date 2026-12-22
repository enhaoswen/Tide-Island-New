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

/// @brief Creates the device and window surface for `surface` with an initial buffer size.
void init(wl_display* display, wl_surface* surface, uint32_t buffer_width, uint32_t buffer_height);

/// @brief Returns true once init has created the window surface.
[[nodiscard]] bool is_created();

/// @brief Announces the buffer size the next frames will be drawn at.
void resize(uint32_t buffer_width, uint32_t buffer_height);

/// @brief Returns the environment to pass to sg_setup.
[[nodiscard]] sg_environment get_environment();

/// @brief Acquires the frame's render target at the given buffer size; may be invalid (frame is skipped).
[[nodiscard]] sg_swapchain acquire(uint32_t buffer_width, uint32_t buffer_height);

/// @brief Presents the frame drawn after acquire; returns false if nothing was committed, which only Vulkan
/// does (no acquired image, or an out-of-date swapchain).
bool present();

/// @brief Blocks until queued GPU work completes and lets the driver drop its shader compiler state.
void finish();

/// @brief Returns true if rendering runs on the NVIDIA proprietary driver.
[[nodiscard]] bool is_nvidia();

/// @brief Destroys the window surface and device; call after sg_shutdown.
void shutdown();

}
