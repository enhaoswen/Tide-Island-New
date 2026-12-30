#include "backend/app_info.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

#include <unistd.h>

using namespace std;
namespace Fs = std::filesystem;

namespace {

struct Entry {
	string name;
	string wm_class;
	string type;
	string icon;
	string exec;
	string try_exec;
	string only_show_in;
	string not_show_in;
	bool   is_hidden{}; // Hidden or NoDisplay
	bool   is_terminal{};
};

struct IconDir {
	string path;
	int    pixels{};
};

string get_env(const char* name) {
	const char* value{getenv(name)};
	return value ? value : "";
}

string lower(string_view s) {
	string out{s};
	ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(tolower(c)); });
	return out;
}

bool equals_icase(string_view a, string_view b) {
	return ranges::equal(a, b, [](unsigned char x, unsigned char y) { return tolower(x) == tolower(y); });
}

string_view trim(string_view s) {
	const auto is_space{[](char c) { return c == ' ' || c == '\t' || c == '\r'; }};
	while(!s.empty() && is_space(s.front()))
		s.remove_prefix(1);
	while(!s.empty() && is_space(s.back()))
		s.remove_suffix(1);
	return s;
}

bool is_file(const Fs::path& p) {
	error_code ec;
	return Fs::is_regular_file(p, ec);
}

// $XDG_DATA_HOME first, then $XDG_DATA_DIRS, with the defaults of the XDG base directory spec.
vector<Fs::path> data_dirs() {
	vector<Fs::path> out;
	if(const string home{get_env("XDG_DATA_HOME")}; !home.empty())
		out.emplace_back(home);
	else if(const string user{get_env("HOME")}; !user.empty())
		out.emplace_back(Fs::path{user} / ".local/share");

	string dirs{get_env("XDG_DATA_DIRS")};
	if(dirs.empty())
		dirs = "/usr/local/share:/usr/share";
	for(const auto part : views::split(dirs, ':'))
		if(!part.empty())
			out.emplace_back(string_view{part});
	return out;
}

// Name keys from most to least specific for the message locale, e.g. Name[zh_CN], Name[zh], Name.
vector<string> name_keys() {
	string locale{get_env("LC_ALL")};
	if(locale.empty())
		locale = get_env("LC_MESSAGES");
	if(locale.empty())
		locale = get_env("LANG");
	locale = locale.substr(0, locale.find_first_of(".@"));

	vector<string> keys;
	if(!locale.empty() && locale != "C" && locale != "POSIX") {
		keys.push_back(format("Name[{}]", locale));
		if(const size_t sep{locale.find('_')}; sep != string::npos)
			keys.push_back(format("Name[{}]", locale.substr(0, sep)));
	}
	keys.emplace_back("Name");
	return keys;
}

// Reads only the [Desktop Entry] group; actions and other groups have their own Name keys.
optional<Entry> read_entry(const Fs::path& path, const vector<string>& keys) {
	ifstream in{path};
	if(!in)
		return nullopt;

	Entry  entry;
	size_t name_rank{keys.size()};
	bool   is_in_group{};
	for(string raw; getline(in, raw);) {
		const string_view line{trim(raw)};
		if(line.starts_with('[')) {
			if(is_in_group)
				break;
			is_in_group = line == "[Desktop Entry]";
			continue;
		}
		const size_t eq{line.find('=')};
		if(!is_in_group || eq == string_view::npos)
			continue;
		const string_view key{trim(line.substr(0, eq))};
		const string_view value{trim(line.substr(eq + 1))};
		if(key == "StartupWMClass") {
			entry.wm_class = value;
		} else if(key == "Type") {
			entry.type = value;
		} else if(key == "Icon") {
			entry.icon = value;
		} else if(key == "Exec") {
			entry.exec = value;
		} else if(key == "TryExec") {
			entry.try_exec = value;
		} else if(key == "OnlyShowIn") {
			entry.only_show_in = value;
		} else if(key == "NotShowIn") {
			entry.not_show_in = value;
		} else if(key == "Hidden" || key == "NoDisplay") {
			entry.is_hidden |= value == "true";
		} else if(key == "Terminal") {
			entry.is_terminal = value == "true";
		} else if(const auto it{ranges::find(keys, key)}; it != keys.end()) {
			if(const auto rank{static_cast<size_t>(it - keys.begin())}; rank < name_rank) {
				name_rank  = rank;
				entry.name = value;
			}
		}
	}
	return entry;
}

// By file name first, which is what the app id is meant to match; then any entry claiming the id as its
// StartupWMClass, which is how X11 classes and odd app ids find their entry.
optional<Entry> find_entry(string_view app_id, const vector<Fs::path>& dirs, const vector<string>& keys) {
	for(const string& name : {string{app_id}, lower(app_id)})
		for(const auto& dir : dirs)
			if(const Fs::path p{dir / "applications" / format("{}.desktop", name)}; is_file(p))
				return read_entry(p, keys);

	for(const auto& dir : dirs) {
		error_code ec;
		for(Fs::directory_iterator it{dir / "applications", ec}, end; !ec && it != end; it.increment(ec)) {
			const Fs::path& p{it->path()};
			if(p.extension() != ".desktop")
				continue;
			const bool is_named{equals_icase(p.stem().string(), app_id)};
			auto       entry{read_entry(p, keys)};
			if(entry && (is_named || equals_icase(entry->wm_class, app_id)))
				return entry;
		}
	}
	return nullopt;
}

// "org.gnome.Nautilus" -> "Nautilus", "firefox" -> "Firefox".
string derive_name(string_view app_id) {
	if(const size_t dot{app_id.rfind('.')}; dot != string_view::npos && dot + 1 < app_id.size())
		app_id.remove_prefix(dot + 1);
	string out{app_id};
	if(!out.empty())
		out[0] = static_cast<char>(toupper(static_cast<unsigned char>(out[0])));
	return out;
}

// True if the ';'-separated `list` names one of the ':'-separated `desktops`.
bool names_desktop(string_view list, string_view desktops) {
	return ranges::any_of(views::split(list, ';'), [&](const auto part) {
		const string_view name{part};
		return !name.empty() &&
			ranges::any_of(views::split(desktops, ':'), [&](const auto d) { return string_view{d} == name; });
	});
}

bool is_executable(const string& program) {
	if(program.contains('/'))
		return access(program.c_str(), X_OK) == 0;
	const string path{get_env("PATH")};
	return ranges::any_of(views::split(path, ':'), [&](const auto dir) {
		return access(format("{}/{}", string_view{dir}, program).c_str(), X_OK) == 0;
	});
}

bool is_listed(const Entry& e, string_view desktops) {
	return e.type == "Application" && !e.is_hidden && !e.name.empty() && !e.exec.empty() &&
		(e.only_show_in.empty() || names_desktop(e.only_show_in, desktops)) &&
		!names_desktop(e.not_show_in, desktops) && (e.try_exec.empty() || is_executable(e.try_exec));
}

int to_int(string_view s) {
	int value{};
	from_chars(s.data(), s.data() + s.size(), value);
	return value;
}

// The existing directories of a theme that may hold app icons. A theme can be spread over several roots, of which
// only one needs an index.theme; every group but [Icon Theme] describes one directory.
vector<IconDir> read_icon_theme(string_view theme, const vector<Fs::path>& roots) {
	constexpr array<string_view, 4> k_contexts{"Applications", "Categories", "Devices", "Legacy"};

	ifstream in;
	for(const auto& root : roots) {
		in.open(root / theme / "index.theme");
		if(in)
			break;
		in.clear();
	}
	if(!in.is_open())
		return {};

	vector<IconDir> dirs;
	string          group;
	string          context;
	int             size{};
	int             scale{1};

	const auto finish_group{[&] {
		if(size > 0 && ranges::contains(k_contexts, context))
			for(const auto& root : roots) {
				string path{(root / theme / group).string()};
				if(error_code ec; Fs::is_directory(path, ec))
					dirs.push_back({.path = std::move(path), .pixels = size * scale});
			}
		context.clear();
		size  = 0;
		scale = 1;
	}};
	for(string raw; getline(in, raw);) {
		const string_view line{trim(raw)};
		if(line.starts_with('[') && line.ends_with(']')) {
			finish_group();
			group = line.substr(1, line.size() - 2);
			continue;
		}
		const size_t eq{line.find('=')};
		if(eq == string_view::npos)
			continue;
		const string_view key{trim(line.substr(0, eq))};
		const string_view value{trim(line.substr(eq + 1))};
		if(key == "Context")
			context = value;
		else if(key == "Size")
			size = to_int(value);
		else if(key == "Scale")
			scale = to_int(value);
	}
	finish_group();
	return dirs;
}

// Finds icon files by name: in hicolor and pixmaps, where apps install their own icons, then in the other installed
// themes. Those are large, so each is only read once all before it lack an icon.
class IconFinder {
public:
	IconFinder(const vector<Fs::path>& data_dirs, int size) : size_{size} {
		if(const string home{get_env("HOME")}; !home.empty())
			roots_.emplace_back(Fs::path{home} / ".icons");
		for(const auto& dir : data_dirs)
			roots_.push_back(dir / "icons");
		app_dirs_ = read_theme(k_app_theme);
		for(const auto& dir : data_dirs)
			app_dirs_.push_back({.path = (dir / "pixmaps").string()});
	}

	string find(string_view icon) {
		if(icon.empty())
			return {};
		if(icon.starts_with('/'))
			return is_file(icon) ? string{icon} : string{};
		for(const string_view extension : {".png", ".svg", ".xpm"})
			if(icon.ends_with(extension))
				icon.remove_suffix(extension.size());

		if(string file{find_in(app_dirs_, icon)}; !file.empty())
			return file;
		if(!has_theme_names_)
			list_themes();
		for(size_t i{0}; i < theme_names_.size(); ++i) {
			if(i == themes_.size())
				themes_.push_back(read_theme(theme_names_[i]));
			if(string file{find_in(themes_[i], icon)}; !file.empty())
				return file;
		}
		return {};
	}

private:
	static constexpr string_view k_app_theme{"hicolor"};

	// A PNG that is large enough, else an SVG, else the largest PNG.
	[[nodiscard]] string find_in(const vector<IconDir>& dirs, string_view icon) const {
		string small_png;
		for(const auto& dir : dirs)
			if(string file{format("{}/{}.png", dir.path, icon)}; access(file.c_str(), R_OK) == 0) {
				if(dir.pixels >= size_)
					return file;
				small_png = std::move(file);
				break;
			}
		for(const auto& dir : dirs)
			if(string file{format("{}/{}.svg", dir.path, icon)}; access(file.c_str(), R_OK) == 0)
				return file;
		return small_png;
	}

	// The best size first: the smallest that is large enough, up to the largest, then ever smaller ones.
	[[nodiscard]] vector<IconDir> read_theme(string_view name) const {
		auto dirs{read_icon_theme(name, roots_)};
		ranges::stable_sort(dirs, {}, [this](const IconDir& dir) {
			const bool is_small{dir.pixels < size_};
			return pair{is_small, is_small ? -dir.pixels : dir.pixels};
		});
		return dirs;
	}

	void list_themes() {
		has_theme_names_ = true;
		for(const auto& root : roots_) {
			error_code ec;
			for(Fs::directory_iterator it{root, ec}, end; !ec && it != end; it.increment(ec))
				if(string name{it->path().filename().string()}; name != k_app_theme)
					theme_names_.push_back(std::move(name));
		}
		ranges::sort(theme_names_);
		theme_names_.erase(ranges::unique(theme_names_).begin(), theme_names_.end());
	}

	int                     size_{};
	vector<Fs::path>        roots_;
	vector<IconDir>         app_dirs_;
	vector<string>          theme_names_;
	vector<vector<IconDir>> themes_; // read so far, in the order of theme_names_
	bool                    has_theme_names_{};
};

}

namespace AppInfo {

vector<App> get_apps(int icon_size) {
	const auto            dirs{data_dirs()};
	const auto            keys{name_keys()};
	const string          desktops{get_env("XDG_CURRENT_DESKTOP")};
	IconFinder            icons{dirs, icon_size};
	unordered_set<string> seen;
	vector<App>           apps;
	for(const auto& dir : dirs) {
		const Fs::path root{dir / "applications"};
		error_code     ec;
		for(Fs::recursive_directory_iterator it{root, Fs::directory_options::follow_directory_symlink, ec}, end;
			!ec && it != end;
			it.increment(ec)) {
			const Fs::path& path{it->path()};
			if(path.extension() != ".desktop")
				continue;
			string id{path.lexically_relative(root).string()};
			ranges::replace(id, '/', '-');
			// Earlier directories win, even with an entry that only hides the app.
			if(!seen.insert(std::move(id)).second)
				continue;
			if(auto entry{read_entry(path, keys)}; entry && is_listed(*entry, desktops))
				apps.push_back({
					.name        = std::move(entry->name),
					.icon        = icons.find(entry->icon),
					.exec        = std::move(entry->exec),
					.is_terminal = entry->is_terminal,
				});
		}
	}
	ranges::sort(apps, {}, [](const App& a) { return lower(a.name); });
	return apps;
}

string get_name(string_view app_id) {
	if(app_id.empty())
		return {};
	const auto entry{find_entry(app_id, data_dirs(), name_keys())};
	return entry && !entry->name.empty() ? entry->name : derive_name(app_id);
}

}
