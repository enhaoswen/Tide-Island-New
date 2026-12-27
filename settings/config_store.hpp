#pragma once

#include <QObject>
#include <QString>
#include <QList>
#include <QtQml/qqmlregistration.h>

#include "config/config.hpp"

/// @brief Exposes the island's config file to QML and saves every change immediately.
class ConfigStore : public QObject {
	Q_OBJECT
	QML_ELEMENT
	QML_SINGLETON

	Q_PROPERTY(int zone READ get_zone WRITE set_zone NOTIFY changed)
	Q_PROPERTY(int anchor_top READ get_anchor_top WRITE set_anchor_top NOTIFY changed)
	Q_PROPERTY(bool auto_hide READ get_auto_hide WRITE set_auto_hide NOTIFY changed)
	Q_PROPERTY(int scale_percent READ get_scale_percent WRITE set_scale_percent NOTIFY changed)
	Q_PROPERTY(int scale_percent_min READ get_scale_percent_min CONSTANT)
	Q_PROPERTY(int scale_percent_max READ get_scale_percent_max CONSTANT)
	Q_PROPERTY(QString color READ get_color WRITE set_color NOTIFY changed)
	Q_PROPERTY(int fps READ get_fps WRITE set_fps NOTIFY changed)
	Q_PROPERTY(bool blur READ get_blur WRITE set_blur NOTIFY changed)
	Q_PROPERTY(bool twenty_four_h READ get_twenty_four_h WRITE set_twenty_four_h NOTIFY changed)
	Q_PROPERTY(QList<int> custom_items READ get_custom_items WRITE set_custom_items NOTIFY changed)
	Q_PROPERTY(int custom_interval READ get_custom_interval WRITE set_custom_interval NOTIFY changed)
	Q_PROPERTY(int custom_interval_min READ get_custom_interval_min CONSTANT)
	Q_PROPERTY(int custom_interval_max READ get_custom_interval_max CONSTANT)
	Q_PROPERTY(int custom_workspaces READ get_custom_workspaces WRITE set_custom_workspaces NOTIFY changed)
	Q_PROPERTY(int custom_workspaces_min READ get_custom_workspaces_min CONSTANT)
	Q_PROPERTY(int custom_workspaces_max READ get_custom_workspaces_max CONSTANT)
	Q_PROPERTY(int custom_gap READ get_custom_gap WRITE set_custom_gap NOTIFY changed)
	Q_PROPERTY(int custom_gap_min READ get_custom_gap_min CONSTANT)
	Q_PROPERTY(int custom_gap_max READ get_custom_gap_max CONSTANT)
	Q_PROPERTY(QString wallpaper_path READ get_wallpaper_path WRITE set_wallpaper_path NOTIFY changed)
	Q_PROPERTY(QString overview_shortcut READ get_overview_shortcut WRITE set_overview_shortcut NOTIFY changed)
	Q_PROPERTY(QString overview_shortcut_default READ get_overview_shortcut_default CONSTANT)
	Q_PROPERTY(QString resource_dir READ get_resource_dir CONSTANT)
	// 0: no workspaces on this compositor, 1: workspaces without window counts, 2: with window counts.
	Q_PROPERTY(int workspace_support READ get_workspace_support CONSTANT)
	// True when the island can tell which window has focus on this compositor.
	Q_PROPERTY(bool focused_window_support READ get_focused_window_support CONSTANT)
	// True when the workspace overview works on this compositor.
	Q_PROPERTY(bool overview_support READ get_overview_support CONSTANT)

public:
	/// @brief Loads the config file, creating it with defaults if it is missing.
	explicit ConfigStore(QObject* parent = nullptr);

	int     get_zone() const { return config_.zone; }
	int     get_anchor_top() const { return config_.anchor_top; }
	bool    get_auto_hide() const { return config_.auto_hide; }
	int     get_scale_percent() const { return to_percent(config_.scale); }
	int     get_scale_percent_min() const { return to_percent(Config::k_scale_min); }
	int     get_scale_percent_max() const { return to_percent(Config::k_scale_max); }
	QString get_color() const;
	int     get_fps() const { return config_.fps; }
	bool    get_blur() const { return config_.blur; }
	bool    get_twenty_four_h() const { return config_.twenty_four_h; }
	QList<int>  get_custom_items() const;
	int         get_custom_interval() const { return config_.custom_interval; }
	int         get_custom_interval_min() const { return Config::k_custom_interval_min; }
	int         get_custom_interval_max() const { return Config::k_custom_interval_max; }
	int         get_custom_workspaces() const { return config_.custom_workspaces; }
	int         get_custom_workspaces_min() const { return Config::k_custom_workspaces_min; }
	int         get_custom_workspaces_max() const { return Config::k_custom_workspaces_max; }
	int         get_custom_gap() const { return config_.custom_gap; }
	int         get_custom_gap_min() const { return Config::k_custom_gap_min; }
	int         get_custom_gap_max() const { return Config::k_custom_gap_max; }
	QString     get_wallpaper_path() const { return QString::fromStdString(config_.wallpaper_path); }
	QString     get_overview_shortcut() const { return QString::fromStdString(config_.overview_shortcut); }
	QString     get_overview_shortcut_default() const;
	QString     get_resource_dir() const { return QStringLiteral(TIDE_RESOURCE_DIR); }
	int         get_workspace_support() const { return workspace_support_; }
	bool        get_focused_window_support() const { return is_focused_window_supported_; }
	bool        get_overview_support() const { return is_overview_supported_; }

	void set_zone(int value);
	void set_anchor_top(int value);
	void set_auto_hide(bool value);
	void set_scale_percent(int value);
	void set_color(const QString& value);
	void set_fps(int value);
	void set_blur(bool value);
	void set_twenty_four_h(bool value);
	void set_custom_items(const QList<int>& value);
	void set_custom_interval(int value);
	void set_custom_workspaces(int value);
	void set_custom_gap(int value);
	void set_wallpaper_path(const QString& value);
	void set_overview_shortcut(const QString& value);

signals:
	void changed();

private:
	Config::TideConfig config_{};
	int                workspace_support_{};
	bool               is_focused_window_supported_{};
	bool               is_overview_supported_{};

	static int to_percent(float scale) { return qRound(scale * 100.f); }

	template<typename T, typename U>
	void update(T& field, U value);
};
