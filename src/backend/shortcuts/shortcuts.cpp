#include "backend/shortcuts/shortcuts.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <unistd.h>
#include <glaze/json/read.hpp>
#include <xkbcommon/xkbcommon.h>

#include "backend/ipc.hpp"
#include "backend/wminfo/detect.hpp"
#include "utils/log.hpp"
#include "utils/memory.hpp"

using namespace std;

// Outside the anonymous namespace: glaze reflects only types with linkage.
namespace Shortcuts::Detail {

/// @brief The fields read from an entry of Hyprland's `j/binds`.
struct HyprlandBind {
	uint32_t modmask{};
	string   submap{};
	string   key{};
};

}

namespace {

using Shortcuts::Callback;
using Shortcuts::Detail::HyprlandBind;
using Utils::release;

constexpr string_view k_tag{"Shortcuts"};
constexpr string_view k_event_prefix{"custom>>tide-island:"};

struct Modifier {
	string_view name;
	uint32_t    mask; // Hyprland's modmask bit
};

constexpr array k_modifiers{
	Modifier{.name = "SUPER", .mask = 64},
	Modifier{.name = "CTRL", .mask = 4},
	Modifier{.name = "ALT", .mask = 8},
	Modifier{.name = "SHIFT", .mask = 1},
};

struct Keys {
	uint32_t     modmask{};
	xkb_keysym_t keysym{XKB_KEY_NoSymbol};

	bool operator==(const Keys&) const = default;
};

struct Shortcut {
	uint32_t id{};
	Keys     keys{};
	Callback callback{};
};

string           socket_dir{};
int              event_fd{-1};
string           line_buffer{};
vector<Shortcut> shortcuts{};
uint32_t         next_id{1};

string_view trim(string_view text) {
	const size_t first{text.find_first_not_of(" \t")};
	return first == string_view::npos ? string_view{} : text.substr(first, text.find_last_not_of(" \t") - first + 1);
}

xkb_keysym_t find_keysym(string_view name) {
	return xkb_keysym_to_lower(xkb_keysym_from_name(string{name}.c_str(), XKB_KEYSYM_CASE_INSENSITIVE));
}

optional<Keys> parse_keys(string_view text) {
	Keys keys{};
	while(true) {
		const size_t      end{text.find('+')};
		const string_view token{trim(text.substr(0, end))};
		if(end == string_view::npos) {
			keys.keysym = find_keysym(token);
			return keys.keysym == XKB_KEY_NoSymbol ? nullopt : optional{keys};
		}

		string name{token};
		ranges::transform(name,
			name.begin(),
			[](char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; });
		const auto modifier{ranges::find(k_modifiers, name, &Modifier::name)};
		if(modifier == k_modifiers.end())
			return nullopt;
		keys.modmask |= modifier->mask;
		text.remove_prefix(end + 1);
	}
}

string to_string(const Keys& keys) {
	string out{};
	for(const auto& [name, mask] : k_modifiers)
		if(keys.modmask & mask)
			out += format("{} + ", name);
	array<char, 64> key{};
	xkb_keysym_get_name(keys.keysym, key.data(), key.size());
	return out + key.data();
}

bool eval(string_view code) {
	const string reply{Ipc::Hyprland::request(socket_dir, format("eval {}", code), k_tag)};
	if(reply.starts_with("ok"))
		return true;
	Log::logger(Log::LogLevel::Warning, "{}: Hyprland rejected a request, reply: {}", k_tag, reply);
	return false;
}

// Drops what an island that did not exit cleanly left behind. A config reload clears the table itself.
bool reset_binds() {
	return eval("for _, b in pairs(tide_island_binds or {}) do b:remove() end tide_island_binds = {}");
}

bool is_taken(const Keys& keys) {
	vector<HyprlandBind> binds{};
	const string         json{Ipc::Hyprland::request(socket_dir, "j/binds", k_tag)};
	if(const auto error{glz::read<glz::opts{.error_on_unknown_keys = false}>(binds, json)}) {
		Log::logger(Log::LogLevel::Warning, "{}: cannot read Hyprland's binds, assuming no conflict", k_tag);
		return false;
	}
	return ranges::any_of(binds,
		[&](const HyprlandBind& b) {
			return b.submap.empty() && b.modmask == keys.modmask && find_keysym(b.key) == keys.keysym;
		});
}

bool add_bind(const Shortcut& shortcut) {
	const string keys{to_string(shortcut.keys)};
	if(is_taken(shortcut.keys)) {
		Log::logger(Log::LogLevel::Warning, "{}: {} is already bound in Hyprland", k_tag, keys);
		return false;
	}
	return eval(format(
		R"_(tide_island_binds[{0}] = hl.bind("{1}", hl.dsp.event("tide-island:{0}"), {{ description = "Tide Island" }}))_",
		shortcut.id,
		keys));
}

void remove_bind(uint32_t id) {
	static_cast<void>(eval(format(
		"local t = tide_island_binds or {{}} if t[{0}] then t[{0}]:remove() t[{0}] = nil end",
		id)));
}

void disconnect() {
	if(event_fd != -1)
		close(event_fd);
	event_fd = -1;
	release(socket_dir);
	release(line_buffer);
	release(shortcuts);
}

bool connect() {
	if(event_fd != -1)
		return true;

	if(const auto compositor{WmInfo::detect_compositor().compositor}; compositor != WmInfo::Compositor::Hyprland) {
		Log::logger(Log::LogLevel::Warning, "{}: not supported on {}", k_tag, WmInfo::get_name(compositor));
		return false;
	}
	auto dir{Ipc::Hyprland::get_socket_dir(k_tag)};
	if(!dir)
		return false;
	socket_dir = std::move(*dir);

	// Connect before the first bind so a reload in between is not missed.
	event_fd = Ipc::connect_unix(format("{}.socket2.sock", socket_dir), k_tag);
	if(event_fd == -1) {
		disconnect();
		return false;
	}
	if(const int flags{fcntl(event_fd, F_GETFL)}; flags == -1 || fcntl(event_fd, F_SETFL, flags | O_NONBLOCK) == -1) {
		Log::logger(Log::LogLevel::Warning, "{}: cannot make the event socket non-blocking: {}", k_tag, strerror(errno));
		disconnect();
		return false;
	}
	if(!reset_binds()) {
		disconnect();
		return false;
	}
	return true;
}

// Returns false once the compositor closed the socket.
bool read_events() {
	array<char, 4096> buf{};
	while(true) {
		const ssize_t n{read(event_fd, buf.data(), buf.size())};
		if(n > 0) {
			line_buffer.append(buf.data(), static_cast<size_t>(n));
			continue;
		}
		if(n == -1 && errno == EINTR)
			continue;
		return n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK);
	}
}

}

namespace Shortcuts {

bool bind(string_view keys, Callback callback) {
	const auto parsed{parse_keys(keys)};
	if(!parsed || !callback) {
		Log::logger(Log::LogLevel::Warning, R"_({}: invalid shortcut, keys="{}")_", k_tag, keys);
		return false;
	}
	if(!connect())
		return false;

	const Shortcut shortcut{.id = next_id, .keys = *parsed, .callback = callback};
	if(ranges::contains(shortcuts, *parsed, &Shortcut::keys) || !add_bind(shortcut)) {
		Log::logger(Log::LogLevel::Warning, "{}: {} was not registered", k_tag, to_string(*parsed));
		if(shortcuts.empty())
			disconnect();
		return false;
	}
	++next_id;
	shortcuts.push_back(shortcut);
	Log::logger(Log::LogLevel::Debug, "{}: registered {}", k_tag, to_string(*parsed));
	return true;
}

bool unbind(string_view keys) {
	const auto parsed{parse_keys(keys)};
	if(!parsed)
		return false;
	const auto it{ranges::find(shortcuts, *parsed, &Shortcut::keys)};
	if(it == shortcuts.end())
		return false;

	remove_bind(it->id);
	shortcuts.erase(it);
	if(shortcuts.empty())
		disconnect();
	return true;
}

void stop() {
	if(event_fd == -1)
		return;
	static_cast<void>(reset_binds());
	disconnect();
}

int get_fd() {
	return event_fd;
}

void process() {
	if(event_fd == -1)
		return;

	const bool       is_open{read_events()};
	bool             is_reloaded{};
	vector<uint32_t> pressed{};
	size_t           begin{};
	for(size_t end; (end = line_buffer.find('\n', begin)) != string::npos; begin = end + 1) {
		string_view line{string_view{line_buffer}.substr(begin, end - begin)};
		if(line.starts_with("configreloaded>>")) {
			is_reloaded = true;
		} else if(line.starts_with(k_event_prefix)) {
			line.remove_prefix(k_event_prefix.size());
			uint32_t id{};
			if(from_chars(line.data(), line.data() + line.size(), id).ec == errc{})
				pressed.push_back(id);
		}
	}
	line_buffer.erase(0, begin);
	if(line_buffer.size() > Ipc::k_hyprland_max_line)
		line_buffer.clear();

	if(!is_open) {
		Log::logger(Log::LogLevel::Warning, "{}: event socket closed", k_tag);
		disconnect();
		return;
	}

	// A shortcut the new config now uses itself is skipped here and tried again on the next reload.
	if(is_reloaded && reset_binds())
		for(const Shortcut& shortcut : shortcuts)
			static_cast<void>(add_bind(shortcut));

	// Looked up one by one, since a callback may bind or unbind.
	for(const uint32_t id : pressed)
		if(const auto it{ranges::find(shortcuts, id, &Shortcut::id)}; it != shortcuts.end())
			it->callback();
}

}
