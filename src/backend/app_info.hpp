#pragma once

#include <string>
#include <string_view>

// Display names of apps, read from their freedesktop desktop entries.
namespace AppInfo {

/// @brief Returns the localized Name of the desktop entry for a Wayland app id or X11 class, found by file name,
/// then by StartupWMClass; without one, a name derived from the app id. Reads the disk on every call, so callers
/// should cache.
[[nodiscard]] std::string get_name(std::string_view app_id);

}
