#include "backend/shortcuts/shortcuts.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <fcntl.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

#include "backend/ipc.hpp"
#include "backend/shortcuts/backend.hpp"
#include "backend/wminfo/detect.hpp"
#include "utils/log.hpp"
#include "utils/memory.hpp"

using namespace std;

namespace {

using Shortcuts::Callback;
using Shortcuts::Detail::Backend;
using Shortcuts::Detail::k_tag;
using Shortcuts::Detail::Keys;
using Shortcuts::Detail::Modifier;

struct ModifierName {
	string_view name;
	Modifier    mask;
};

constexpr array k_modifiers{
	ModifierName{.name = "SUPER", .mask = Modifier::Super},
	ModifierName{.name = "CTRL", .mask = Modifier::Ctrl},
	ModifierName{.name = "ALT", .mask = Modifier::Alt},
	ModifierName{.name = "SHIFT", .mask = Modifier::Shift},
};

struct Shortcut {
	uint32_t id{};
	Keys     keys{};
	Callback callback{};
};

const Backend*   backend{}; // set while connected
vector<Shortcut> shortcuts{};
uint32_t         next_id{1};

string_view trim(string_view text) {
	const size_t first{text.find_first_not_of(" \t")};
	return first == string_view::npos ? string_view{} : text.substr(first, text.find_last_not_of(" \t") - first + 1);
}

optional<Keys> parse_keys(string_view text) {
	Keys keys{};
	while(true) {
		const size_t      end{text.find('+')};
		const string_view token{trim(text.substr(0, end))};
		if(end == string_view::npos) {
			keys.keysym = Shortcuts::Detail::find_keysym(token);
			return keys.keysym == XKB_KEY_NoSymbol ? nullopt : optional{keys};
		}

		string name{token};
		ranges::transform(name,
			name.begin(),
			[](char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; });
		const auto modifier{ranges::find(k_modifiers, name, &ModifierName::name)};
		if(modifier == k_modifiers.end())
			return nullopt;
		keys.modmask |= modifier->mask;
		text.remove_prefix(end + 1);
	}
}

const Backend* find_backend() {
	const auto compositor{WmInfo::detect_compositor().compositor};
	switch(compositor) {
		case WmInfo::Compositor::Hyprland:
			return &Shortcuts::Detail::hyprland_backend();
		case WmInfo::Compositor::Sway:
			return &Shortcuts::Detail::sway_backend();
#ifdef TIDE_HAS_KWIN
		case WmInfo::Compositor::KWin:
			return &Shortcuts::Detail::kwin_backend();
#endif
		default:
			Log::logger(Log::LogLevel::Warning, "{}: not supported on {}", k_tag, WmInfo::get_name(compositor));
			return nullptr;
	}
}

bool connect() {
	if(backend)
		return true;
	const Backend* const found{find_backend()};
	if(!found || !found->connect())
		return false;
	backend = found;
	return true;
}

void disconnect() {
	if(backend)
		backend->disconnect();
	backend = nullptr;
	Utils::release(shortcuts);
}

}

namespace Shortcuts::Detail {

xkb_keysym_t find_keysym(string_view name) {
	return xkb_keysym_to_lower(xkb_keysym_from_name(string{name}.c_str(), XKB_KEYSYM_CASE_INSENSITIVE));
}

string get_key_name(xkb_keysym_t keysym) {
	array<char, 64> name{};
	xkb_keysym_get_name(keysym, name.data(), name.size());
	return name.data();
}

string to_string(const Keys& keys) {
	string out{};
	for(const auto& [name, mask] : k_modifiers)
		if(keys.modmask & mask)
			out += format("{} + ", name);
	return out + get_key_name(keys.keysym);
}

int connect_events(string_view path) {
	const int fd{Ipc::connect_unix(path, k_tag)};
	if(fd == -1)
		return -1;
	if(const int flags{fcntl(fd, F_GETFL)}; flags != -1 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) != -1)
		return fd;
	Log::logger(Log::LogLevel::Warning, "{}: cannot make the event socket non-blocking: {}", k_tag, strerror(errno));
	close(fd);
	return -1;
}

bool read_available(int fd, string& out) {
	array<char, 4096> buf{};
	while(true) {
		const ssize_t n{read(fd, buf.data(), buf.size())};
		if(n > 0) {
			out.append(buf.data(), static_cast<size_t>(n));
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
	if(ranges::contains(shortcuts, *parsed, &Shortcut::keys) || !backend->add(shortcut.id, shortcut.keys)) {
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

	backend->remove(it->id, it->keys);
	shortcuts.erase(it);
	if(shortcuts.empty())
		disconnect();
	return true;
}

void stop() {
	if(!backend)
		return;
	for(const Shortcut& shortcut : shortcuts)
		backend->remove(shortcut.id, shortcut.keys);
	disconnect();
}

int get_fd() {
	return backend ? backend->get_fd() : -1;
}

void process() {
	if(!backend)
		return;

	const auto [pressed, is_reloaded, is_closed]{backend->read_events()};
	if(is_closed) {
		Log::logger(Log::LogLevel::Warning, "{}: event socket closed", k_tag);
		disconnect();
		return;
	}

	// A shortcut the new config now uses itself may be refused here and is tried again on the next reload.
	if(is_reloaded)
		for(const Shortcut& shortcut : shortcuts)
			static_cast<void>(backend->add(shortcut.id, shortcut.keys));

	// Looked up one by one, since a callback may bind or unbind.
	for(const uint32_t id : pressed)
		if(const auto it{ranges::find(shortcuts, id, &Shortcut::id)}; it != shortcuts.end())
			it->callback();
}

}
