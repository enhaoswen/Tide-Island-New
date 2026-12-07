#pragma once

#include <QObject>
#include <QString>
#include <QtQml/qqmlregistration.h>

#include "backend/config.hpp"

/// @brief Exposes the island's config file to QML and saves every change immediately.
class ConfigStore : public QObject {
	Q_OBJECT
	QML_ELEMENT
	QML_SINGLETON

	Q_PROPERTY(int zone READ get_zone WRITE set_zone NOTIFY changed)
	Q_PROPERTY(int anchor_top READ get_anchor_top WRITE set_anchor_top NOTIFY changed)
	Q_PROPERTY(QString color READ get_color WRITE set_color NOTIFY changed)
	Q_PROPERTY(int fps READ get_fps WRITE set_fps NOTIFY changed)
	Q_PROPERTY(bool blur READ get_blur WRITE set_blur NOTIFY changed)
	Q_PROPERTY(bool twenty_four_h READ get_twenty_four_h WRITE set_twenty_four_h NOTIFY changed)
	Q_PROPERTY(bool custom_cpu READ get_custom_cpu WRITE set_custom_cpu NOTIFY changed)
	Q_PROPERTY(bool custom_ram READ get_custom_ram WRITE set_custom_ram NOTIFY changed)
	Q_PROPERTY(bool custom_battery READ get_custom_battery WRITE set_custom_battery NOTIFY changed)

public:
	/// @brief Loads the config file, creating it with defaults if it is missing.
	explicit ConfigStore(QObject* parent = nullptr);

	int     get_zone() const { return config_.zone; }
	int     get_anchor_top() const { return config_.anchor_top; }
	QString get_color() const;
	int     get_fps() const { return config_.fps; }
	bool    get_blur() const { return config_.blur; }
	bool    get_twenty_four_h() const { return config_.twenty_four_h; }
	bool    get_custom_cpu() const { return (config_.custom_info & Config::k_cpu) != 0; }
	bool    get_custom_ram() const { return (config_.custom_info & Config::k_ram) != 0; }
	bool    get_custom_battery() const { return (config_.custom_info & Config::k_battery) != 0; }

	void set_zone(int value);
	void set_anchor_top(int value);
	void set_color(const QString& value);
	void set_fps(int value);
	void set_blur(bool value);
	void set_twenty_four_h(bool value);
	void set_custom_cpu(bool value);
	void set_custom_ram(bool value);
	void set_custom_battery(bool value);

signals:
	void changed();

private:
	Config::TideConfig config_{};

	template<typename T, typename U>
	void update(T& field, U value);

	void update_custom_info(uint8_t flag, bool value);
};
