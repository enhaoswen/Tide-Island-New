#pragma once

#include <cstdint>
#include <filesystem>
#include <source_location>
#include <string>
#include <vector>

#include "utils/color.hpp"

namespace Config {

/// @brief A reading the custom page can show; stored in the config by its number.
enum class CustomItem : uint8_t {
	Cpu,
	Ram,
	Battery,
	Workspaces,
	Window, // the focused window's app
};

/// @brief Number of CustomItem values; anything at or above it is invalid.
inline constexpr uint8_t k_custom_item_count{5};

/// @brief Allowed range of the custom page refresh interval, in seconds.
inline constexpr uint16_t k_custom_interval_min{1};
inline constexpr uint16_t k_custom_interval_max{3600};

/// @brief Allowed range of how many workspaces the custom page shows at once.
inline constexpr uint8_t k_custom_workspaces_min{1};
inline constexpr uint8_t k_custom_workspaces_max{10};

/// @brief Allowed range of the gap between custom page items, in logical pixels.
inline constexpr uint8_t k_custom_gap_min{0};
inline constexpr uint8_t k_custom_gap_max{40};

/// @brief Allowed range of the island's scale.
inline constexpr float k_scale_min{0.5f};
inline constexpr float k_scale_max{2.f};

/// @brief Configuration persisted as JSON; member names are the serialized keys, initializers the defaults.
struct TideConfig {
	int16_t  zone{40};
	int16_t  anchor_top{2};
	bool     auto_hide{false}; // show the island only while the pointer is at the top edge
	float    scale{1.f}; // size of the whole island, on top of the output's own scale
	Color    color{"#00000044"};
	uint16_t fps{0};
	bool     blur{true};
	bool     twenty_four_h{false};
	// Custom page items, left to right.
	std::vector<CustomItem> custom_items{CustomItem::Cpu, CustomItem::Ram, CustomItem::Battery};
	// Seconds between custom page refreshes; every item refreshes on the same tick.
	uint16_t custom_interval{1};
	// Most workspaces the custom page shows; past it, a window centered on the active one.
	uint8_t custom_workspaces{5};
	// Logical pixels between custom page items.
	uint8_t custom_gap{14};
	// Image behind the workspace overview's cells; may start with ~/. Empty for none.
	std::string wallpaper_path{};
	// Keys that toggle the workspace overview, in the form Shortcuts::bind takes. Empty for none.
	std::string overview_shortcut{"ALT + Tab"};
};

/// @brief Loads the config file. If it is missing, it is first created as a copy of the shared config.json, or from
/// the defaults when there is none.
void init();

/// @brief Returns the defaults for the running compositor.
[[nodiscard]] TideConfig get_defaults();

/// @brief Returns the config loaded by init().
[[nodiscard]] const TideConfig& get_config();

/// @brief Returns the path to the user's config file for the running compositor, such as config_hyprland.json or
/// config_niri.json; config.json when the compositor is not recognized.
[[nodiscard]] std::filesystem::path get_path();

/// @brief Returns true if the config file exists.
[[nodiscard]] bool has_config();

/// @brief Reads JSON from the config file into t; returns true on success.
template<typename T>
bool read(T& t, std::source_location location = std::source_location::current());

/// @brief Merges t into the config file as JSON; returns true on success.
template<typename T>
bool write(const T& t, std::source_location location = std::source_location::current());

extern template bool read<TideConfig>(TideConfig&, std::source_location);

extern template bool write<TideConfig>(const TideConfig&, std::source_location);

}
