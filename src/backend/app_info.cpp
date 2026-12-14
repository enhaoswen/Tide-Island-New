#include "backend/app_info.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

using namespace std;
namespace Fs = std::filesystem;

namespace {

struct Entry {
	string name;
	string wm_class;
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

}

namespace AppInfo {

string get_name(string_view app_id) {
	if(app_id.empty())
		return {};
	const auto entry{find_entry(app_id, data_dirs(), name_keys())};
	return entry && !entry->name.empty() ? entry->name : derive_name(app_id);
}

}
