#include "app/settings.hpp"

#include <algorithm>
#include <cstdlib>
#include <string>
#include <utility>

#include "config/config.hpp"
#include "utils/log.hpp"

using namespace std;

namespace {

Settings::AppSettings settings{};

string expand_home(const string& path) {
	const char* const home{getenv("HOME")};
	return home && path.starts_with("~/") ? home + path.substr(1) : path;
}

}

namespace Settings {

const AppSettings& get_settings() {
	return settings;
}

void init() {
	const Config::TideConfig& config{Config::get_config()};
	settings.fps_          = config.fps;
	settings.is_blur_      = config.blur;
	settings.is_24h_       = config.twenty_four_h;
	settings.is_auto_hide_ = config.auto_hide;
	settings.scale_        = clamp(config.scale, Config::k_scale_min, Config::k_scale_max);

	settings.custom_interval_ =
		clamp(config.custom_interval, Config::k_custom_interval_min, Config::k_custom_interval_max);
	settings.custom_workspaces_ =
		clamp(config.custom_workspaces, Config::k_custom_workspaces_min, Config::k_custom_workspaces_max);
	settings.custom_gap_ = clamp(config.custom_gap, Config::k_custom_gap_min, Config::k_custom_gap_max);

	settings.wallpaper_path_ = expand_home(config.wallpaper_path);

	settings.custom_items_.clear();
	for(const CustomItem item : config.custom_items) {
		if(to_underlying(item) >= Config::k_custom_item_count) {
			Log::logger(Log::LogLevel::Warning, "Settings: unknown custom item {}", to_underlying(item));
			continue;
		}
		if(ranges::find(settings.custom_items_, item) == settings.custom_items_.end())
			settings.custom_items_.push_back(item);
	}
}

}
