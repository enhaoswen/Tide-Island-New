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

#include "backend/effects/backend.hpp"
#include "backend/wayland.hpp"
#include "utils/log.hpp"

using namespace std;
using CompositorEffects::Detail::Event;

namespace {

// i3 IPC: every message is this magic, a payload length and a type, both native-endian, then the payload.
constexpr string_view k_magic{"i3-ipc"};
constexpr size_t      k_header_size{k_magic.size() + 2 * sizeof(uint32_t)};
constexpr size_t      k_max_message{size_t{1024} * 1024};
constexpr timeval     k_ipc_timeout{.tv_sec = 1, .tv_usec = 0};

constexpr uint32_t k_run_command{0};
constexpr uint32_t k_subscribe{2};
constexpr uint32_t k_event_workspace{0x80000000 | 0};
constexpr uint32_t k_event_shutdown{0x80000000 | 6};

string socket_path{};
int    event_fd{-1};
string event_buffer{};

void release(string& s) {
	string{}.swap(s);
}

int connect_socket() {
	sockaddr_un addr{.sun_family = AF_UNIX, .sun_path = {}};
	if(socket_path.size() >= sizeof(addr.sun_path)) {
		Log::logger(Log::LogLevel::Warning, R"_(SwayFX effects: socket path too long, path="{}")_", socket_path);
		return -1;
	}
	memcpy(addr.sun_path, socket_path.data(), socket_path.size());

	const int fd{socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)};
	if(fd == -1) {
		Log::logger(Log::LogLevel::Warning, "SwayFX effects: socket failed: {}", strerror(errno));
		return -1;
	}
	if(connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == -1) {
		Log::logger(Log::LogLevel::Warning, R"_(SwayFX effects: connect failed: {}, path="{}")_", strerror(errno), socket_path);
		close(fd);
		return -1;
	}
	return fd;
}

bool write_message(int fd, uint32_t type, string_view payload) {
	string     out(k_header_size + payload.size(), '\0');
	const auto length{static_cast<uint32_t>(payload.size())};
	memcpy(out.data(), k_magic.data(), k_magic.size());
	memcpy(out.data() + k_magic.size(), &length, sizeof(length));
	memcpy(out.data() + k_magic.size() + sizeof(length), &type, sizeof(type));
	memcpy(out.data() + k_header_size, payload.data(), payload.size());

	for(size_t sent{}; sent < out.size();) {
		const ssize_t n{send(fd, out.data() + sent, out.size() - sent, MSG_NOSIGNAL)};
		if(n == -1 && errno == EINTR)
			continue;
		if(n <= 0) {
			Log::logger(Log::LogLevel::Warning, "SwayFX effects: send failed: {}", strerror(errno));
			return false;
		}
		sent += static_cast<size_t>(n);
	}
	return true;
}

bool read_exact(int fd, char* out, size_t size) {
	for(size_t got{}; got < size;) {
		const ssize_t n{read(fd, out + got, size - got)};
		if(n == -1 && errno == EINTR)
			continue;
		if(n <= 0)
			return false;
		got += static_cast<size_t>(n);
	}
	return true;
}

// Runs one command on a fresh blocking socket and returns the reply payload, or an empty string on failure.
string run_command(string_view command) {
	const int fd{connect_socket()};
	if(fd == -1)
		return {};
	// A hung compositor must not hang the island.
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &k_ipc_timeout, sizeof(k_ipc_timeout));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &k_ipc_timeout, sizeof(k_ipc_timeout));

	string                     payload;
	array<char, k_header_size> header{};
	if(write_message(fd, k_run_command, command) && read_exact(fd, header.data(), header.size()) &&
		string_view{header.data(), k_magic.size()} == k_magic) {
		uint32_t length{};
		memcpy(&length, header.data() + k_magic.size(), sizeof(length));
		if(length <= k_max_message) {
			payload.resize(length);
			if(!read_exact(fd, payload.data(), payload.size()))
				payload.clear();
		}
	}
	close(fd);
	return payload;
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
	event_fd = connect_socket();
	if(event_fd == -1 || !write_message(event_fd, k_subscribe, R"(["workspace","shutdown"])")) {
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
		const string_view header{event_buffer.data() + begin, k_header_size};
		if(!header.starts_with(k_magic)) {
			Log::logger(Log::LogLevel::Warning, "SwayFX effects: bad event header");
			return Event::Closed;
		}
		uint32_t length{};
		uint32_t type{};
		memcpy(&length, header.data() + k_magic.size(), sizeof(length));
		memcpy(&type, header.data() + k_magic.size() + sizeof(length), sizeof(type));
		if(length > k_max_message) {
			Log::logger(Log::LogLevel::Warning, "SwayFX effects: event of {} bytes is too long", length);
			return Event::Closed;
		}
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
