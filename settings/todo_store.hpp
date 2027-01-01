#pragma once

#include <QObject>
#include <QtQml/qqmlregistration.h>

/// @brief Tells QML which optional setup steps the user can still do.
class TodoStore : public QObject {
	Q_OBJECT
	QML_ELEMENT
	QML_SINGLETON

	// True while Spotify is installed without the extension behind the heart.
	Q_PROPERTY(bool spotify_favorites READ get_spotify_favorites NOTIFY changed)
	// True while niri is running and its config has no key for the launcher.
	Q_PROPERTY(bool niri_launcher READ get_niri_launcher NOTIFY changed)
	// True while any step is left.
	Q_PROPERTY(bool has_any READ get_has_any NOTIFY changed)

public:
	explicit TodoStore(QObject* parent = nullptr);

	bool get_spotify_favorites() const { return needs_spotify_favorites_; }
	bool get_niri_launcher() const { return needs_niri_launcher_; }
	bool get_has_any() const { return needs_spotify_favorites_ || needs_niri_launcher_; }

	/// @brief Checks every step again.
	Q_INVOKABLE void refresh();

signals:
	void changed();

private:
	bool is_niri_{};
	bool needs_spotify_favorites_{};
	bool needs_niri_launcher_{};
};
