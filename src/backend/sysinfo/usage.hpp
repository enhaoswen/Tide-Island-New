#pragma once

#include <string_view>

namespace SysInfo::Usage {

/// @brief Starts sampling once per second; changes arrive as Update::Usage. Does nothing if already started.
void start();

/// @brief Stops sampling and closes its files. Values read as nullopt afterward.
void stop();

/// @brief Returns true between a successful start and stop.
[[nodiscard]] bool is_active();

// Points into a static buffer that is rewritten on the next change; copy it if you need to keep it.
/// @brief Returns used memory as text like "78%", or empty while stopped or unavailable.
[[nodiscard]] std::string_view get_memory_text();

}
