#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <format>
#include <string>
#include <string_view>

#include <fcntl.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>

#include "backend/ipc.hpp"
#include "backend/wayland.hpp"
#include "backend/effects/backend.hpp"
#include "utils/log.hpp"
#include "utils/memory.hpp"

using namespace std;
using CompositorEffects::Detail::Event;

namespace {


string socket_dir{}; // "$XDG_RUNTIME_DIR/hypr/$HYPRLAND_INSTANCE_SIGNATURE/"
int    event_fd{-1};
string line_buffer{};

using Utils::release;

int connect_socket(string_view name) {
	return Ipc::connect_unix(format("{}{}", socket_dir, name), "Hyprland effects");
}

// Sends one command over the request socket and returns the reply, or an empty string on failure.
string request(string_view command) {
	const int fd{connect_socket(".socket.sock")};
	if(fd == -1)
		return {};
	if(!Ipc::send_all(fd, command, "Hyprland effects")) {
		close(fd);
		return {};
	}

	string            reply;
	array<char, 1024> buf{};
	while(true) {
		const ssize_t n{read(fd, buf.data(), buf.size())};
		if(n > 0) {
			reply.append(buf.data(), static_cast<size_t>(n));
			continue;
		}
		if(n == -1 && errno == EINTR)
			continue;
		if(n == -1)
			Log::logger(Log::LogLevel::Warning, "Hyprland effects: read failed: {}", strerror(errno));
		break;
	}
	close(fd);
	return reply;
}

[[nodiscard]] bool is_ok(string_view reply) {
	return reply.starts_with("ok");
}

bool start() {
	if(event_fd != -1)
		return true;

	const char* runtime{getenv("XDG_RUNTIME_DIR")};
	const char* signature{getenv("HYPRLAND_INSTANCE_SIGNATURE")};
	if(!runtime || !*runtime || !signature || !*signature) {
		Log::logger(Log::LogLevel::Warning, "Hyprland effects: XDG_RUNTIME_DIR or HYPRLAND_INSTANCE_SIGNATURE is not set");
		return false;
	}
	socket_dir = format("{}/hypr/{}/", runtime, signature);

	// Connect before the first rule so a reload in between is not missed.
	event_fd = connect_socket(".socket2.sock");
	if(event_fd == -1) {
		release(socket_dir);
		return false;
	}
	if(const int flags{fcntl(event_fd, F_GETFL)}; flags == -1 || fcntl(event_fd, F_SETFL, flags | O_NONBLOCK) == -1) {
		Log::logger(Log::LogLevel::Warning, "Hyprland effects: cannot make the event socket non-blocking: {}", strerror(errno));
		close(event_fd);
		event_fd = -1;
		release(socket_dir);
		return false;
	}
	return true;
}

void stop() {
	if(event_fd != -1)
		close(event_fd);
	event_fd = -1;
	release(socket_dir);
	release(line_buffer);
}

int get_fd() {
	return event_fd;
}

Event process() {
	if(event_fd == -1)
		return Event::None;

	array<char, 4096> buf{};
	bool              is_closed{};
	while(true) {
		const ssize_t n{read(event_fd, buf.data(), buf.size())};
		if(n > 0) {
			line_buffer.append(buf.data(), static_cast<size_t>(n));
			continue;
		}
		if(n == -1 && errno == EINTR)
			continue;
		if(n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK))
			break;
		is_closed = true;
		break;
	}

	Event  event{};
	size_t begin{};
	for(size_t end; (end = line_buffer.find('\n', begin)) != string::npos; begin = end + 1) {
		if(string_view{line_buffer}.substr(begin, end - begin).starts_with("configreloaded>>"))
			event = Event::Reapply;
	}
	line_buffer.erase(0, begin);
	if(line_buffer.size() > Ipc::k_hyprland_max_line)
		line_buffer.clear();

	if(is_closed) {
		Log::logger(Log::LogLevel::Warning, "Hyprland effects: event socket closed");
		return Event::Closed;
	}
	return event;
}

bool apply(float threshold) {
	// Hyprland 0.54+ with a Lua config: a named rule, so sending it again updates it in place.
	string reply{request(format(R"_(eval hl.layer_rule({{ name = "tide-island-blur", match = {{ namespace = "^{}$" }}, ignore_alpha = {:.3f} }}))_",
		Wayland::k_layer_namespace,
		threshold))};
	if(is_ok(reply))
		return true;
	if(reply.empty())
		return false;

	// hyprlang config, with the match: rule syntax of 0.53 and the older positional one.
	reply = request(format("keyword layerrule match:namespace ^{}$, ignore_alpha {:.3f}", Wayland::k_layer_namespace, threshold));
	if(is_ok(reply))
		return true;
	reply = request(format("keyword layerrule ignorealpha {:.3f},^({})$", threshold, Wayland::k_layer_namespace));
	if(is_ok(reply))
		return true;

	Log::logger(Log::LogLevel::Warning, "Hyprland effects: no layer rule syntax accepted, last reply: {}", reply);
	return false;
}

constexpr CompositorEffects::Detail::Backend k_backend{
	.start_   = start,
	.stop_    = stop,
	.get_fd_  = get_fd,
	.process_ = process,
	.apply_   = apply,
};

}

namespace CompositorEffects::Detail {

const Backend& hyprland_backend() {
	return k_backend;
}

}
