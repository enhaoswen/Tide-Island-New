#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace SysInfo::Usage {

/// @brief Opens the proc files and takes a first sample. Does nothing if already started.
void start();

/// @brief Closes the proc files. Values read as nullopt / empty afterward.
void stop();

/// @brief Returns true between a successful start and stop.
[[nodiscard]] bool is_active();

/// @brief Re-reads CPU and memory usage; returns true if either changed. Does nothing while stopped.
bool sample();

// CPU is the busy share since the previous sample, so it stays nullopt until the second one.
/// @brief Returns CPU usage as 0..100, or nullopt while stopped or unavailable.
[[nodiscard]] std::optional<uint8_t> get_cpu();

/// @brief Returns used memory (total - MemAvailable) as 0..100, or nullopt while stopped or unavailable.
[[nodiscard]] std::optional<uint8_t> get_memory();

// The text getters point into static buffers rewritten on the next change; copy them to keep them.
/// @brief Returns CPU usage as text like "42%", or empty while stopped or unavailable.
[[nodiscard]] std::string_view get_cpu_text();

/// @brief Returns used memory as text like "78%", or empty while stopped or unavailable.
[[nodiscard]] std::string_view get_memory_text();

}
