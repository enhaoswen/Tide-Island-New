#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace SysInfo::Usage {

/// @brief Starts sampling once per second; changes arrive as Update::Usage. Does nothing if already started.
void start();

/// @brief Stops sampling and closes its files. Values read as nullopt / empty afterward.
void stop();

/// @brief Returns true between a successful start and stop.
[[nodiscard]] bool is_active();

// CPU needs two samples, so it stays nullopt for a moment after start().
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
