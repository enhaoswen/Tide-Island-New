#pragma once

#include <chrono>
#include <cstdint>

#include "backend/wminfo/wminfo.hpp"

struct wl_display;

// Window images on KWin: private to its backend. KWin has no ext-image-copy-capture-v1; it streams a window over
// PipeWire once asked through zkde_screencast_unstable_v1, and sends a frame only when the window changes.

namespace KWin::Capture {

/// @brief Settings and the backend hooks capture needs; passed again on every start.
struct Options {
	std::chrono::milliseconds frame_interval{66};
	/// @brief Image-to-buffer ratio of a window whose buffer is this wide.
	double (*target_factor)(uint64_t address, uint32_t buffer_width){};
	/// @brief Called when a watched window has a new frame.
	void (*notify_images)(){};
};

/// @brief Connects to PipeWire and binds the screencast global; the latter is asynchronous, so this can run inside
/// a Wayland dispatch.
/// @param extra_fd Also makes get_fd() readable.
void start(wl_display* display, int extra_fd, const Options& options);

/// @brief Ends every stream and frees all resources.
void stop();

/// @brief Returns the fd to poll in place of the extra one, or -1 while there is no PipeWire.
[[nodiscard]] int get_fd();

/// @brief Handles poll results for get_fd().
void process();

/// @brief Starts the live image of a window; uuid is its KWin internal id.
bool watch(uint64_t address, const char* uuid);

/// @brief Stops the live image of one window.
void unwatch(uint64_t address);

/// @brief Stops every live image.
void unwatch_all();

/// @brief Returns the latest frame of a watched window, or nullptr before the first one.
[[nodiscard]] const WmInfo::Image* get_image(uint64_t address);

}
