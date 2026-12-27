#include "config_store.hpp"

#include <algorithm>

#include "backend/wminfo/probe.hpp"
#include "config/config.hpp"

ConfigStore::ConfigStore(QObject* parent) : QObject{parent} {
	Config::init();
	config_            = Config::get_config();
	workspace_support_           = static_cast<int>(WmInfo::probe_support());
	is_focused_window_supported_ = WmInfo::probe_focused_window();
	is_overview_supported_       = WmInfo::probe_overview();
}

template<typename T, typename U>
void ConfigStore::update(T& field, U value) {
	const auto converted{static_cast<T>(value)};
	if(field == converted)
		return;
	field = converted;
	static_cast<void>(Config::write(config_));
	emit changed();
}

QString ConfigStore::get_color() const {
	return QString::fromStdString(config_.color.to_string());
}

void ConfigStore::set_zone(int value) {
	update(config_.zone, value);
}

void ConfigStore::set_anchor_top(int value) {
	update(config_.anchor_top, value);
}

void ConfigStore::set_auto_hide(bool value) {
	update(config_.auto_hide, value);
}

void ConfigStore::set_scale_percent(int value) {
	const int percent{std::clamp(value, get_scale_percent_min(), get_scale_percent_max())};
	update(config_.scale, static_cast<float>(percent) / 100.f);
}

void ConfigStore::set_color(const QString& value) {
	const auto parsed{Color::parse(value.toStdString())};
	if(!parsed || parsed->to_string() == config_.color.to_string())
		return;
	config_.color = *parsed;
	static_cast<void>(Config::write(config_));
	emit changed();
}

void ConfigStore::set_fps(int value) {
	update(config_.fps, value);
}

void ConfigStore::set_blur(bool value) {
	update(config_.blur, value);
}

void ConfigStore::set_twenty_four_h(bool value) {
	update(config_.twenty_four_h, value);
}

QList<int> ConfigStore::get_custom_items() const {
	QList<int> out{};
	for(const auto item : config_.custom_items)
		out.append(static_cast<int>(item));
	return out;
}

void ConfigStore::set_custom_items(const QList<int>& value) {
	std::vector<Config::CustomItem> next{};
	for(const int item : value)
		if(item >= 0 && item < Config::k_custom_item_count)
			next.push_back(static_cast<Config::CustomItem>(item));
	update(config_.custom_items, std::move(next));
}

void ConfigStore::set_custom_interval(int value) {
	update(config_.custom_interval,
		std::clamp(value, int{Config::k_custom_interval_min}, int{Config::k_custom_interval_max}));
}

void ConfigStore::set_custom_workspaces(int value) {
	update(config_.custom_workspaces,
		static_cast<uint8_t>(
			std::clamp(value, int{Config::k_custom_workspaces_min}, int{Config::k_custom_workspaces_max})));
}

void ConfigStore::set_custom_gap(int value) {
	update(config_.custom_gap, std::clamp(value, int{Config::k_custom_gap_min}, int{Config::k_custom_gap_max}));
}

void ConfigStore::set_wallpaper_path(const QString& value) {
	update(config_.wallpaper_path, value.trimmed().toStdString());
}

QString ConfigStore::get_overview_shortcut_default() const {
	return QString::fromStdString(Config::get_defaults().overview_shortcut);
}

void ConfigStore::set_overview_shortcut(const QString& value) {
	update(config_.overview_shortcut, value.toStdString());
}
