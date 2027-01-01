#include "todo_store.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>

#include "backend/wminfo/detect.hpp"

namespace {

QString get_config_dir() {
	return QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation);
}

bool has_spotify() {
	const QStringList flatpak_dirs{
		QStringLiteral("/var/lib/flatpak/exports/bin"),
		QDir::homePath() + QStringLiteral("/.local/share/flatpak/exports/bin"),
	};
	return !QStandardPaths::findExecutable(QStringLiteral("spotify")).isEmpty() ||
		!QStandardPaths::findExecutable(QStringLiteral("spotify-launcher")).isEmpty() ||
		!QStandardPaths::findExecutable(QStringLiteral("com.spotify.Client"), flatpak_dirs).isEmpty();
}

QString get_niri_config() {
	if(const QString path{qEnvironmentVariable("NIRI_CONFIG")}; !path.isEmpty())
		return path;
	const QString path{get_config_dir() + QStringLiteral("/niri/config.kdl")};
	return QFile::exists(path) ? path : QStringLiteral("/etc/niri/config.kdl");
}

// Drops comments and nodes disabled with "/-"; strings are matched first, since they may contain either.
QString strip_comments(const QString& text) {
	static const QRegularExpression pattern{
		QStringLiteral(R"re(("(?:\\.|[^"\\])*")|//[^\n]*|/\*.*?\*/|/-[^{}\n]*(?:\{[^{}]*\})?)re"),
		QRegularExpression::DotMatchesEverythingOption};
	return QString{text}.replace(pattern, QStringLiteral("\\1"));
}

bool binds_launcher(const QString& path, QSet<QString>& visited) {
	const QFileInfo info{path};
	const QString   canonical{info.canonicalFilePath()};
	if(canonical.isEmpty() || visited.contains(canonical))
		return false;
	visited.insert(canonical);

	QFile file{canonical};
	if(!file.open(QIODevice::ReadOnly))
		return false;
	const QString text{strip_comments(QString::fromUtf8(file.readAll()))};

	static const QRegularExpression launcher{QStringLiteral(R"re(tide-island-new[^;{}]*--launcher\b)re")};
	if(text.contains(launcher))
		return true;

	static const QRegularExpression include{
		QStringLiteral(R"re(^\s*include\b[^"\n]*"([^"]+)")re"), QRegularExpression::MultilineOption};
	for(const auto& match : include.globalMatch(text)) {
		QString target{match.captured(1)};
		if(target.startsWith(QStringLiteral("~/")))
			target.replace(0, 1, QDir::homePath());
		if(binds_launcher(info.dir().absoluteFilePath(target), visited))
			return true;
	}
	return false;
}

}

TodoStore::TodoStore(QObject* parent) : QObject{parent} {
	is_niri_ = WmInfo::detect_compositor().compositor == WmInfo::Compositor::Niri;
	refresh();
}

void TodoStore::refresh() {
	needs_spotify_favorites_ =
		has_spotify() && !QFile::exists(get_config_dir() + QStringLiteral("/tide-island/spotify-bridge.json"));
	QSet<QString> visited{};
	needs_niri_launcher_ = is_niri_ && !binds_launcher(get_niri_config(), visited);
	emit changed();
}
