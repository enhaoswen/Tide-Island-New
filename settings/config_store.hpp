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

	Q_PROPERTY(int island_width READ get_island_width WRITE set_island_width NOTIFY changed)
	Q_PROPERTY(int island_height READ get_island_height WRITE set_island_height NOTIFY changed)
	Q_PROPERTY(int zone READ get_zone WRITE set_zone NOTIFY changed)
	Q_PROPERTY(int anchor_top READ get_anchor_top WRITE set_anchor_top NOTIFY changed)
	Q_PROPERTY(double radius READ get_radius WRITE set_radius NOTIFY changed)
	Q_PROPERTY(QString color READ get_color WRITE set_color NOTIFY changed)
	Q_PROPERTY(int fps READ get_fps WRITE set_fps NOTIFY changed)
	Q_PROPERTY(bool blur READ get_blur WRITE set_blur NOTIFY changed)
	Q_PROPERTY(bool twenty_four_h READ get_twenty_four_h WRITE set_twenty_four_h NOTIFY changed)

public:
	/// @brief Loads the config file, creating it with defaults if it is missing.
	explicit ConfigStore(QObject* parent = nullptr);

	int     get_island_width() const { return config_.island_width; }
	int     get_island_height() const { return config_.island_height; }
	int     get_zone() const { return config_.zone; }
	int     get_anchor_top() const { return config_.anchor_top; }
	double  get_radius() const { return config_.radius; }
	QString get_color() const;
	int     get_fps() const { return config_.fps; }
	bool    get_blur() const { return config_.blur; }
	bool    get_twenty_four_h() const { return config_.twenty_four_h; }

	void set_island_width(int value);
	void set_island_height(int value);
	void set_zone(int value);
	void set_anchor_top(int value);
	void set_radius(double value);
	void set_color(const QString& value);
	void set_fps(int value);
	void set_blur(bool value);
	void set_twenty_four_h(bool value);

signals:
	void changed();

private:
	Config::TideConfig config_{};

	template<typename T, typename U>
	void update(T& field, U value);
};
