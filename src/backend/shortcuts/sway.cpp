#include <array>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <glaze/json/read.hpp>
#include <unistd.h>

#include "backend/ipc.hpp"
#include "backend/shortcuts/backend.hpp"
#include "utils/log.hpp"
#include "utils/memory.hpp"

using namespace std;

// Outside the anonymous namespace: glaze reflects only types with linkage.
namespace Shortcuts::Detail {

struct SwayBinding {
	string command{};
};

/// @brief The fields read from a binding or workspace event.
struct SwayEvent {
	string      change{};
	SwayBinding binding{};
};

}

namespace {

using Ipc::I3::k_header_size;
using Shortcuts::Detail::Events;
using Shortcuts::Detail::k_tag;
using Shortcuts::Detail::Keys;
using Shortcuts::Detail::Modifier;
using Utils::release;

constexpr uint32_t    k_run_command{0};
constexpr uint32_t    k_subscribe{2};
constexpr uint32_t    k_event_workspace{0x80000000 | 0};
constexpr uint32_t    k_event_binding{0x80000000 | 5};
constexpr uint32_t    k_event_shutdown{0x80000000 | 6};
constexpr string_view k_command_prefix{"nop tide-island:"};

constexpr array<pair<Modifier, string_view>, 4> k_modifier_names{{
	{Modifier::Super, "Mod4"},
	{Modifier::Ctrl, "Ctrl"},
	{Modifier::Alt, "Mod1"},
	{Modifier::Shift, "Shift"},
}};

string socket_path{};
int    event_fd{-1};
string event_buffer{};

string get_combo(const Keys& keys) {
	string out{};
	for(const auto& [mask, name] : k_modifier_names)
		if(keys.modmask & mask)
			out += format("{}+", name);
	return out + Shortcuts::Detail::get_key_name(keys.keysym);
}

bool run_command(string_view command) {
	const int fd{Ipc::connect_unix(socket_path, k_tag)};
	if(fd == -1)
		return false;
	const auto reply{Ipc::I3::request(fd, k_run_command, command, k_tag)};
	close(fd);
	if(!reply)
		return false;
	if(reply->contains(R"("success": true)") || reply->contains(R"("success":true)"))
		return true;
	Log::logger(Log::LogLevel::Warning, "{}: Sway rejected a request, reply: {}", k_tag, *reply);
	return false;
}

void disconnect() {
	if(event_fd != -1)
		close(event_fd);
	event_fd = -1;
	release(socket_path);
	release(event_buffer);
}

bool connect() {
	const char* path{getenv("SWAYSOCK")};
	if(!path || !*path) {
		Log::logger(Log::LogLevel::Warning, "{}: SWAYSOCK is not set", k_tag);
		return false;
	}
	socket_path = path;

	// Subscribe before the first bind so a reload in between is not missed.
	event_fd = Shortcuts::Detail::connect_events(socket_path);
	if(event_fd != -1 &&
		Ipc::send_all(event_fd, Ipc::I3::frame(k_subscribe, R"(["binding","workspace","shutdown"])"), k_tag))
		return true;
	disconnect();
	return false;
}

int get_fd() {
	return event_fd;
}

Events read_events() {
	Events events{.is_closed = !Shortcuts::Detail::read_available(event_fd, event_buffer)};
	size_t begin{};
	while(event_buffer.size() - begin >= k_header_size) {
		const auto header{Ipc::I3::parse_header({event_buffer.data() + begin, k_header_size}, k_tag)};
		if(!header) {
			events.is_closed = true;
			break;
		}
		const auto [length, type]{*header};
		if(event_buffer.size() - begin - k_header_size < length)
			break;
		const string_view payload{event_buffer.data() + begin + k_header_size, length};
		begin += k_header_size + length;

		if(type == k_event_shutdown)
			events.is_closed = true;
		if(type != k_event_binding && type != k_event_workspace)
			continue;
		Shortcuts::Detail::SwayEvent event{};
		if(glz::read<glz::opts{.error_on_unknown_keys = false}>(event, payload))
			continue;
		if(type == k_event_workspace) {
			events.is_reloaded = events.is_reloaded || event.change == "reload";
			continue;
		}
		string_view command{event.binding.command};
		if(!command.starts_with(k_command_prefix))
			continue;
		command.remove_prefix(k_command_prefix.size());
		uint32_t id{};
		if(from_chars(command.data(), command.data() + command.size(), id).ec == errc{})
			events.pressed.push_back(id);
	}
	event_buffer.erase(0, begin);
	return events;
}

// Sway keeps bindings with and without --locked apart and prefers the latter while unlocked. So this neither
// replaces nor beats a binding of the user on the same keys, which Sway offers no way to look up.
bool add(uint32_t id, const Keys& keys) {
	return run_command(format("bindsym --locked {} {}{}", get_combo(keys), k_command_prefix, id));
}

void remove(uint32_t, const Keys& keys) {
	static_cast<void>(run_command(format("unbindsym --locked {}", get_combo(keys))));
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

const Backend& sway_backend() {
	return k_backend;
}

}
