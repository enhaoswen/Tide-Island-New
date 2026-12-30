#pragma once

#include <string>
#include <string_view>
#include <vector>

// Installed apps, read from their freedesktop desktop entries.
namespace AppInfo {

/// @brief An installed app as a launcher shows it.
struct App {
	std::string name; // localized
	std::string icon; // absolute path of a PNG or SVG; empty without an icon
	std::string exec; // unparsed Exec value, still with field codes such as %U
	bool        is_terminal{};
};

/// @brief Returns the apps meant to be shown on the current desktop, sorted by name. Reads the disk on every call.
/// @param icon_size Pixels an icon is drawn at, which decides between the sizes an app ships.
[[nodiscard]] std::vector<App> get_apps(int icon_size);

/// @brief Returns the localized Name of the desktop entry for a Wayland app id or X11 class, found by file name,
/// then by StartupWMClass; without one, a name derived from the app id. Reads the disk on every call, so callers
/// should cache.
[[nodiscard]] std::string get_name(std::string_view app_id);

}
