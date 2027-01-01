#include "backend/control.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <optional>
#include <string>

#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>

#include "utils/log.hpp"

using namespace std;

namespace {

constexpr size_t k_max_command{64};

int              server_fd{-1};
Control::Handler on_command{};

optional<sockaddr_un> get_address() {
	const char* const runtime{getenv("XDG_RUNTIME_DIR")};
	const char* const display{getenv("WAYLAND_DISPLAY")};
	if(!runtime || !*runtime)
		return nullopt;

	// The display may be a path.
	const string name{filesystem::path{display && *display ? display : "wayland-0"}.filename().string()};
	const string path{format("{}/tide-island-{}.sock", runtime, name)};
	sockaddr_un  address{.sun_family = AF_UNIX, .sun_path = {}};
	if(path.size() >= sizeof(address.sun_path))
		return nullopt;
	ranges::copy(path, address.sun_path);
	return address;
}

// One datagram is one command, so there are no connections to accept and no partial reads.
int open_socket() {
	return socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
}

bool send_to(const sockaddr_un& address, string_view command) {
	const int fd{open_socket()};
	if(fd == -1)
		return false;
	const bool is_sent{connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0 &&
		::send(fd, command.data(), command.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(command.size())};
	close(fd);
	return is_sent;
}

}

namespace Control {

bool send(string_view command) {
	const auto address{get_address()};
	if(address && send_to(*address, command))
		return true;
	Log::logger(Log::LogLevel::Error, "Control: no running island received the command \"{}\"", command);
	return false;
}

void start(Handler handler) {
	if(server_fd != -1)
		return;
	const auto address{get_address()};
	if(!address) {
		Log::logger(Log::LogLevel::Warning, "Control: no usable XDG_RUNTIME_DIR, commands are disabled");
		return;
	}
	if(send_to(*address, {})) {
		Log::logger(Log::LogLevel::Warning, "Control: another island is running and keeps receiving the commands");
		return;
	}

	unlink(address->sun_path); // left behind by an island that crashed
	server_fd = open_socket();
	if(server_fd == -1 || bind(server_fd, reinterpret_cast<const sockaddr*>(&*address), sizeof(*address)) == -1) {
		Log::logger(Log::LogLevel::Warning, "Control: cannot listen for commands: {}", strerror(errno));
		if(server_fd != -1)
			close(server_fd);
		server_fd = -1;
		return;
	}
	on_command = handler;
}

void stop() {
	if(server_fd == -1)
		return;
	close(server_fd);
	server_fd = -1;
	if(const auto address{get_address()})
		unlink(address->sun_path);
}

int get_fd() {
	return server_fd;
}

void process() {
	array<char, k_max_command> buffer{};
	for(ssize_t size; (size = recv(server_fd, buffer.data(), buffer.size(), 0)) >= 0;)
		if(size > 0) // an empty one only asks whether an island is running
			on_command({buffer.data(), static_cast<size_t>(size)});
}

}
