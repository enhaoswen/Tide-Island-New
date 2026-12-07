#include "app/settings.hpp"

#include "backend/config.hpp"

namespace {

Settings::AppSettings settings{};

}

namespace Settings {

const AppSettings& get_settings() {
	return settings;
}

void init() {
	const Config::TideConfig& config{Config::get_config()};
	settings.fps_     = config.fps;
	settings.is_blur_ = config.blur;
	settings.is_24h_  = config.twenty_four_h;

	settings.has_custom_cpu_     = (config.custom_info & Config::k_cpu) != 0;
	settings.has_custom_ram_     = (config.custom_info & Config::k_ram) != 0;
	settings.has_custom_battery_ = (config.custom_info & Config::k_battery) != 0;
}

}
