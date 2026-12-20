#pragma once

#include <chrono>
#include <cstddef>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>

struct wl_compositor;
struct wl_display;

// Picks a single driver manifest for a loader (libglvnd for EGL, the Vulkan loader) without loading any
// driver in this process: every candidate is tried in a short-lived child, which keeps each driver and its
// compiler out of the island's memory.

namespace DriverProbe {

/// @brief What to probe and how long to wait.
struct Options {
	const char*                        env;         // loader variable naming the manifest to use
	std::initializer_list<const char*> directories; // manifest directories, searched in order
	std::chrono::milliseconds          probe_timeout;
	std::chrono::milliseconds          selection_timeout;
	// Runs in the child: fills out with what identifies the device in use; false on failure.
	bool (*query)(std::span<std::byte> out);
	std::size_t result_size;
};

/// @brief Returns the first manifest whose driver answers query exactly like the loader's default choice;
/// nullopt if there is nothing to choose from or no manifest matches.
[[nodiscard]] std::optional<std::string> select(const Options& options);

/// @brief Binds the display's wl_compositor with one roundtrip; nullptr on failure.
[[nodiscard]] wl_compositor* bind_compositor(wl_display* display);

}
