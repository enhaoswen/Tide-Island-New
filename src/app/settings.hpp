#pragma once

#include <cstdint>
#include <vector>

#include "backend/config.hpp"

namespace Settings {

/// @brief A reading the custom page can show.
using CustomItem = Config::CustomItem;

/// @brief Application-wide settings loaded from the config file.
struct AppSettings {
	uint16_t                fps_{}; // frame cap; 0 = uncapped
	bool                    is_blur_{false};
	bool                    is_24h_{true};
	std::vector<CustomItem> custom_items_{};    // left to right, no duplicates
	uint16_t                custom_interval_{1}; // seconds between custom page refreshes
	uint8_t                 custom_workspaces_{5}; // most workspaces the custom page shows
	uint8_t                 custom_gap_{14};       // logical pixels between custom page items
};

/// @brief Returns the loaded application settings.
[[nodiscard]] const AppSettings& get_settings();

/// @brief Applies the loaded config to the settings.
void init();

}
