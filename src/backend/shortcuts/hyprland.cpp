#include <algorithm>
#include <charconv>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <glaze/json/read.hpp>
#include <unistd.h>

#include "backend/ipc.hpp"
#include "backend/shortcuts/backend.hpp"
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

using Shortcuts::Detail::Events;
using Shortcuts::Detail::HyprlandBind;
using Shortcuts::Detail::k_tag;
using Shortcuts::Detail::Keys;
using Utils::release;

constexpr string_view k_event_prefix{"custom>>tide-island:"};

string socket_dir{};
int    event_fd{-1};
string line_buffer{};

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
	return ranges::any_of(binds, [&](const HyprlandBind& b) {
		return b.submap.empty() && b.modmask == keys.modmask && Shortcuts::Detail::find_keysym(b.key) == keys.keysym;
	});
}

void disconnect() {
	if(event_fd != -1)
		close(event_fd);
	event_fd = -1;
	release(socket_dir);
	release(line_buffer);
}

bool connect() {
	auto dir{Ipc::Hyprland::get_socket_dir(k_tag)};
	if(!dir)
		return false;
	socket_dir = std::move(*dir);

	// Connect before the first bind so a reload in between is not missed.
	event_fd = Shortcuts::Detail::connect_events(format("{}.socket2.sock", socket_dir));
	if(event_fd != -1 && reset_binds())
		return true;
	disconnect();
	return false;
}

int get_fd() {
	return event_fd;
}

Events read_events() {
	Events events{.is_closed = !Shortcuts::Detail::read_available(event_fd, line_buffer)};
	size_t begin{};
	for(size_t end; (end = line_buffer.find('\n', begin)) != string::npos; begin = end + 1) {
		string_view line{string_view{line_buffer}.substr(begin, end - begin)};
		if(line.starts_with("configreloaded>>")) {
			events.is_reloaded = true;
		} else if(line.starts_with(k_event_prefix)) {
			line.remove_prefix(k_event_prefix.size());
			uint32_t id{};
			if(from_chars(line.data(), line.data() + line.size(), id).ec == errc{})
				events.pressed.push_back(id);
		}
	}
	line_buffer.erase(0, begin);
	if(line_buffer.size() > Ipc::k_hyprland_max_line)
		line_buffer.clear();
	if(events.is_reloaded && !events.is_closed)
		events.is_reloaded = reset_binds();
	return events;
}

bool add(uint32_t id, const Keys& keys) {
	const string name{to_string(keys)};
	if(is_taken(keys)) {
		Log::logger(Log::LogLevel::Warning, "{}: {} is already bound in Hyprland", k_tag, name);
		return false;
	}
	return eval(format(
		R"_(tide_island_binds[{0}] = hl.bind("{1}", hl.dsp.event("tide-island:{0}"), {{ description = "Tide Island" }}))_",
		id,
		name));
}

void remove(uint32_t id, const Keys&) {
	static_cast<void>(
		eval(format("local t = tide_island_binds or {{}} if t[{0}] then t[{0}]:remove() t[{0}] = nil end", id)));
}

constexpr Shortcuts::Detail::Backend k_backend{
	.connect     = connect,
	.disconnect  = disconnect,
	.get_fd      = get_fd,
	.read_events = read_events,
	.add         = add,
	.remove      = remove,
};

}

namespace Shortcuts::Detail {

const Backend& hyprland_backend() {
	return k_backend;
}

}
