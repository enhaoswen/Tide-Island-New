#pragma once

#include "scene/context.hpp"
#include "utils/struct.hpp"

// Collapsed page with CPU, memory and battery readings.
namespace CustomView {

/// @brief Island width in pixels while this page is shown.
inline constexpr float k_width{240.f};

/// @brief Builds the page inside `page`, a zero-width group whose x is the page center, and starts refreshing.
/// Every item refreshes together, every `custom_interval` seconds from the settings.
void start(Object::Context& ctx, Object::Handle page, FontHandle font);

/// @brief Stops refreshing and destroys the page's nodes.
void stop();

/// @brief Returns true between start and stop.
[[nodiscard]] bool is_alive();

}
