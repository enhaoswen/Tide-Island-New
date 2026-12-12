#pragma once

#include <chrono>
#include <cstdint>

#include "backend/wminfo/hyprland.hpp"

struct wl_display;

namespace Capture {

/// @brief Settings and the Hyprland-side hooks capture needs; passed again on every start.
struct Options {
	std::chrono::milliseconds frame_interval{66};
	/// @brief Buffer-to-image ratio of a window, or 1 when unknown.
	double (*target_factor)(uint64_t address){};
	/// @brief Whether a watched window still exists.
	bool (*is_window_alive)(uint64_t address){};
	/// @brief Called when at least one watched window has a new frame.
	void (*notify_images)(){};
};

/// @brief Binds the Wayland capture globals; asynchronous, so this can run inside a dispatch.
void start(wl_display* display, Options options);

/// @brief Destroys every watch, protocol object and buffer.
void stop();

/// @brief Starts the live image of a window; stable_id is its ext-foreign-toplevel identifier.
bool watch(uint64_t address, uint64_t stable_id);

/// @brief Stops the live image of one window.
void unwatch(uint64_t address);

/// @brief Stops every live image.
void unwatch_all();

/// @brief Drops watches of windows that no longer exist.
void retain();

/// @brief Rechecks the buffer-to-image ratio, which changes without a new frame.
void sync_scale();

/// @brief Returns the latest frame of a watched window, or nullptr before the first one.
const Hyprland::Image* get_image(uint64_t address);

}
