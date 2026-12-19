#include "backend/wminfo/detect.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <format>
#include <optional>
#include <string>
#include <string_view>

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "utils/log.hpp"

using namespace std;

namespace WmInfo {

namespace {

struct Signature {
	Compositor  compositor;
	string_view name;
	string_view process; // prefix of /proc/<pid>/comm, which the kernel truncates to 15 characters
	string_view ipc_env; // empty when the compositor exports no IPC variable
	string_view desktop; // XDG_CURRENT_DESKTOP token, compared case-insensitively
};

constexpr array k_signatures{
	Signature{.compositor = Compositor::Hyprland,
	          .name       = "Hyprland",
	          .process    = "Hyprland",
	          .ipc_env    = "HYPRLAND_INSTANCE_SIGNATURE",
	          .desktop    = "Hyprland",},
	Signature{.compositor = Compositor::Niri,
	          .name       = "niri",
	          .process    = "niri",
	          .ipc_env    = "NIRI_SOCKET",
	          .desktop    = "niri",},
	Signature{.compositor = Compositor::Sway,
	          .name       = "Sway",
	          .process    = "sway",
	          .ipc_env    = "SWAYSOCK",
	          .desktop    = "sway",},
	Signature{.compositor = Compositor::River, .name = "river", .process = "river", .ipc_env = "", .desktop = "river"},
	Signature{.compositor = Compositor::Wayfire,
	          .name       = "Wayfire",
	          .process    = "wayfire",
	          .ipc_env    = "WAYFIRE_SOCKET",
	          .desktop    = "Wayfire",},
	Signature{.compositor = Compositor::Labwc,
	          .name       = "labwc",
	          .process    = "labwc",
	          .ipc_env    = "LABWC_PID",
	          .desktop    = "labwc",},
	Signature{.compositor = Compositor::Dwl, .name = "dwl", .process = "dwl", .ipc_env = "", .desktop = "dwl"},
	Signature{.compositor = Compositor::KWin,
	          .name       = "KWin",
	          .process    = "kwin_wayland",
	          .ipc_env    = "",
	          .desktop    = "KDE",},
	Signature{.compositor = Compositor::Cosmic,
	          .name       = "COSMIC",
	          .process    = "cosmic-comp",
	          .ipc_env    = "",
	          .desktop    = "COSMIC",},
	Signature{.compositor = Compositor::Weston,
	          .name       = "Weston",
	          .process    = "weston",
	          .ipc_env    = "",
	          .desktop    = "weston",},
};

bool is_set(const char* value) {
	return value && *value;
}

bool equals_ignore_case(string_view a, string_view b) {
	return ranges::equal(a,
		b,
		[](char x, char y) {
			const auto lower{[](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }};
			return lower(x) == lower(y);
		});
}

optional<string> get_socket_path() {
	const char*       display{getenv("WAYLAND_DISPLAY")};
	const string_view name{is_set(display) ? display : "wayland-0"};
	if(name.starts_with('/'))
		return string{name};

	const char* runtime{getenv("XDG_RUNTIME_DIR")};
	if(!is_set(runtime))
		return nullopt;
	return format("{}/{}", runtime, name);
}

// Name of the process that listens on the Wayland socket, read through SO_PEERCRED.
optional<string> get_socket_owner() {
	const auto  path{get_socket_path()};
	sockaddr_un addr{.sun_family = AF_UNIX, .sun_path = {}};
	if(!path || path->size() >= sizeof(addr.sun_path))
		return nullopt;
	ranges::copy(*path, addr.sun_path);

	const int fd{socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)};
	if(fd == -1)
		return nullopt;

	ucred      cred{};
	socklen_t  len{sizeof(cred)};
	const bool is_queried{connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0 &&
		getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0};
	// errno only explains a failed call; a missing pid sets none.
	const string_view reason{is_queried ? "no peer pid" : strerror(errno)};
	close(fd);
	if(!is_queried || cred.pid <= 0) {
		Log::logger(Log::LogLevel::Debug,
			R"_(WmInfo: cannot query the Wayland socket owner: {}, path="{}")_",
			reason,
			*path);
		return nullopt;
	}

	const int comm_fd{open(format("/proc/{}/comm", cred.pid).c_str(), O_RDONLY | O_CLOEXEC)};
	if(comm_fd == -1)
		return nullopt;
	array<char, 64> buffer{};
	const ssize_t   n{read(comm_fd, buffer.data(), buffer.size())};
	close(comm_fd);
	if(n <= 0)
		return nullopt;

	string comm{buffer.data(), static_cast<size_t>(n)};
	while(!comm.empty() && (comm.back() == '\n' || comm.back() == '\0'))
		comm.pop_back();
	return comm;
}

Compositor match_process(string_view comm) {
	for(const auto& s : k_signatures)
		if(comm.starts_with(s.process))
			return s.compositor;
	return Compositor::Unknown;
}

Compositor match_ipc_env() {
	for(const auto& s : k_signatures)
		if(!s.ipc_env.empty() && is_set(getenv(string{s.ipc_env}.c_str())))
			return s.compositor;
	return Compositor::Unknown;
}

// XDG_CURRENT_DESKTOP is a colon-separated list such as "ubuntu:GNOME"; the first known token wins.
Compositor match_desktop(string_view list) {
	while(!list.empty()) {
		const size_t      end{list.find(':')};
		const string_view token{list.substr(0, end)};
		for(const auto& s : k_signatures)
			if(equals_ignore_case(token, s.desktop))
				return s.compositor;
		if(end == string_view::npos)
			break;
		list.remove_prefix(end + 1);
	}
	return Compositor::Unknown;
}

Compositor match_desktop_env() {
	for(const char* var : {"XDG_CURRENT_DESKTOP", "XDG_SESSION_DESKTOP", "DESKTOP_SESSION"})
		if(const char* value{getenv(var)}; is_set(value))
			if(const Compositor c{match_desktop(value)}; c != Compositor::Unknown)
				return c;
	return Compositor::Unknown;
}

}

Detection detect_compositor() {
	if(const auto owner{get_socket_owner()}) {
		if(const Compositor c{match_process(*owner)}; c != Compositor::Unknown)
			return {.compositor = c, .source = DetectSource::Process};
		Log::logger(Log::LogLevel::Debug, R"_(WmInfo: unrecognized Wayland socket owner, process="{}")_", *owner);
	}
	if(const Compositor c{match_ipc_env()}; c != Compositor::Unknown)
		return {.compositor = c, .source = DetectSource::Ipc};
	if(const Compositor c{match_desktop_env()}; c != Compositor::Unknown)
		return {.compositor = c, .source = DetectSource::Desktop};
	return {};
}

string_view get_name(Compositor compositor) {
	for(const auto& s : k_signatures)
		if(s.compositor == compositor)
			return s.name;
	return "unknown";
}

string_view get_name(DetectSource source) {
	switch(source) {
		case DetectSource::Process:
			return "socket owner";
		case DetectSource::Ipc:
			return "IPC variable";
		case DetectSource::Desktop:
			return "desktop variable";
		case DetectSource::None:
			break;
	}
	return "none";
}

}
