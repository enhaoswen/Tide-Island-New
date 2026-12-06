#include "config_store.hpp"

#include "backend/config.hpp"

ConfigStore::ConfigStore(QObject* parent) : QObject{parent} {
	Config::init();
	config_ = Config::get_config();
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

void ConfigStore::set_island_width(int value) {
	update(config_.island_width, value);
}

void ConfigStore::set_island_height(int value) {
	update(config_.island_height, value);
}

void ConfigStore::set_zone(int value) {
	update(config_.zone, value);
}

void ConfigStore::set_anchor_top(int value) {
	update(config_.anchor_top, value);
}

void ConfigStore::set_radius(double value) {
	update(config_.radius, value);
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
