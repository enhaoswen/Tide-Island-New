#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <string>
#include <string_view>

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "backend/ipc.hpp"
#include "backend/effects/backend.hpp"
#include "backend/wayland.hpp"
#include "utils/log.hpp"
#include "utils/memory.hpp"

using namespace std;
using CompositorEffects::Detail::Event;

namespace {

using Ipc::I3::k_header_size;

constexpr uint32_t k_run_command{0};
constexpr uint32_t k_subscribe{2};
constexpr uint32_t k_event_workspace{0x80000000 | 0};
constexpr uint32_t k_event_shutdown{0x80000000 | 6};

string socket_path{};
int    event_fd{-1};
string event_buffer{};

using Utils::release;

// Runs one command on a fresh blocking socket and returns the reply payload, or an empty string on failure.
string run_command(string_view command) {
	const int fd{Ipc::connect_unix(socket_path, "SwayFX effects")};
	if(fd == -1)
		return {};
	auto reply{Ipc::I3::request(fd, k_run_command, command, "SwayFX effects")};
	close(fd);
	return reply ? std::move(*reply) : string{};
}

bool start() {
	if(event_fd != -1)
		return true;

	const char* path{getenv("SWAYSOCK")};
	if(!path || !*path) {
		Log::logger(Log::LogLevel::Warning, "SwayFX effects: SWAYSOCK is not set");
		return false;
	}
	socket_path = path;

	// Subscribe before the first rule so a reload in between is not missed.
	event_fd = Ipc::connect_unix(socket_path, "SwayFX effects");
	if(event_fd == -1 ||
		!Ipc::send_all(event_fd, Ipc::I3::frame(k_subscribe, R"(["workspace","shutdown"])"), "SwayFX effects")) {
		if(event_fd != -1)
			close(event_fd);
		event_fd = -1;
		release(socket_path);
		return false;
	}
	if(const int flags{fcntl(event_fd, F_GETFL)}; flags == -1 || fcntl(event_fd, F_SETFL, flags | O_NONBLOCK) == -1) {
		Log::logger(Log::LogLevel::Warning, "SwayFX effects: cannot make the event socket non-blocking: {}", strerror(errno));
		close(event_fd);
		event_fd = -1;
		release(socket_path);
		return false;
	}
	return true;
}

void stop() {
	if(event_fd != -1)
		close(event_fd);
	event_fd = -1;
	release(socket_path);
	release(event_buffer);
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
			event_buffer.append(buf.data(), static_cast<size_t>(n));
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
	while(event_buffer.size() - begin >= k_header_size) {
		const auto header{Ipc::I3::parse_header({event_buffer.data() + begin, k_header_size}, "SwayFX effects")};
		if(!header)
			return Event::Closed;
		const auto [length, type]{*header};
		if(event_buffer.size() - begin - k_header_size < length)
			break;
		const string_view payload{event_buffer.data() + begin + k_header_size, length};
		begin += k_header_size + length;

		if(type == k_event_shutdown)
			return Event::Closed;
		// A config reload drops every layer_effects rule given over IPC.
		if(type == k_event_workspace && payload.contains(R"("reload")"))
			event = Event::Reapply;
	}
	event_buffer.erase(0, begin);

	if(is_closed) {
		Log::logger(Log::LogLevel::Warning, "SwayFX effects: event socket closed");
		return Event::Closed;
	}
	return event;
}

// SwayFX masks blur with the surface's alpha at a fixed threshold of zero, so the threshold is unused.
bool apply(float) {
	// Plain Sway reports itself the same way as SwayFX; only SwayFX knows layer_effects.
	const string reply{run_command(
		format(R"_(layer_effects {} "blur enable; blur_ignore_transparent enable")_", Wayland::k_layer_namespace))};
	if(reply.contains(R"("success": true)") || reply.contains(R"("success":true)"))
		return true;
	Log::logger(Log::LogLevel::Debug, "SwayFX effects: layer_effects not accepted, reply: {}", reply);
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

const Backend& swayfx_backend() {
	return k_backend;
}

}
