#pragma once

#include <array>
#include <cstddef>

namespace SysInfo::Spectrum {

/// @brief Number of frequency bands returned by get_levels.
inline constexpr size_t k_bands{5};

/// @brief Starts capturing what the default output plays. Does nothing if already started or PipeWire is unavailable.
void start();

/// @brief Stops capturing and releases the stream. Levels read as zero afterward.
void stop();

/// @brief Returns true between a successful start and stop.
[[nodiscard]] bool is_active();

/// @brief Returns the smoothed level of each band, 0..1 from low to high frequencies.
/// All zero while stopped. Fades out by itself if the sink stops delivering audio.
[[nodiscard]] std::array<float, k_bands> get_levels();

}
