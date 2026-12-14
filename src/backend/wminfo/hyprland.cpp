#include "backend/wminfo/hyprland.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <malloc.h>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>
#include <wayland-client.h>
#include <glaze/json/read.hpp>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>

#include "ext-foreign-toplevel-list-v1-client-protocol.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include "backend/timer.hpp"
#include "backend/wayland.hpp"
#include "backend/wminfo/capture.hpp"
#include "backend/wminfo/detail.hpp"
#include "utils/log.hpp"
#include "utils/page_resource.hpp"

using namespace std;
using namespace std::chrono;

template<>
struct glz::meta<Hyprland::Raw::Monitor> {
	using T                     = Hyprland::Raw::Monitor;
	static constexpr auto value = glz::object("id",
		&T::id,
		"name",
		&T::name,
		"width",
		&T::width,
		"height",
		&T::height,
		"x",
		&T::x,
		"y",
		&T::y,
		"scale",
		&T::scale,
		"transform",
		&T::transform,
		"reserved",
		&T::reserved,
		"activeWorkspace",
		&T::active_workspace,
		"focused",
		&T::focused,
		"disabled",
		&T::disabled);
};

template<>
struct glz::meta<Hyprland::Raw::Workspace> {
	using T                     = Hyprland::Raw::Workspace;
	static constexpr auto value = glz::object("id", &T::id, "monitorID", &T::monitor_id, "windows", &T::windows);
};

template<>
struct glz::meta<Hyprland::Raw::ActiveWindow> {
	using T                     = Hyprland::Raw::ActiveWindow;
	static constexpr auto value = glz::object("title", &T::title, "class", &T::class_name);
};

template<>
struct glz::meta<Hyprland::Raw::Client> {
	using T                     = Hyprland::Raw::Client;
	static constexpr auto value = glz::object("address",
		&T::address,
		"mapped",
		&T::mapped,
		"hidden",
		&T::hidden,
		"at",
		&T::at,
		"size",
		&T::size,
		"workspace",
		&T::workspace,
		"floating",
		&T::floating,
		"monitor",
		&T::monitor,
		"focusHistoryID",
		&T::focus_history_id,
		"stableId",
		&T::stable_id);
};

namespace {

using Hyprland::Update;
using WmInfo::Detail::parse_hex;

constexpr glz::opts    k_read_opts{.error_on_unknown_keys = false};
constexpr timeval      k_ipc_timeout{.tv_sec = 1, .tv_usec = 0};
constexpr milliseconds k_refresh_delay{50};
constexpr size_t       k_max_line{size_t{64} * 1024};

// Events that change window counts, the active workspace or which monitor shows a workspace.
// Window geometry needs none: the Windows layer polls it. Hyprland sends both the plain and the
// v2 form of most events, so only one of each pair is listed.
constexpr array<string_view, 8> k_refresh_events{
	"openwindow",
	"closewindow",
	"movewindowv2",
	"workspacev2",
	"moveworkspacev2",
	"monitoraddedv2",
	"monitorremovedv2",
	"configreloaded",
};

// Each layer keeps its containers in its own arena, so stopping a layer returns all of its memory.
PageResource core_arena;
PageResource windows_arena;

pmr::string socket_dir{&core_arena}; // "$XDG_RUNTIME_DIR/hypr/$HYPRLAND_INSTANCE_SIGNATURE/"
int         event_fd{-1};
pmr::string line_buffer{&core_arena};

pmr::vector<Hyprland::Monitor> monitors{&core_arena};

constexpr array<Hyprland::Workspace, Hyprland::k_workspace_count> absent_workspaces() {
	array<Hyprland::Workspace, Hyprland::k_workspace_count> out{};
	for(int32_t i{}; i < Hyprland::k_workspace_count; ++i)
		out[static_cast<size_t>(i)].id = i + 1;
	return out;
}

array<Hyprland::Workspace, Hyprland::k_workspace_count> workspaces{absent_workspaces()};
int32_t                                                 active_workspace{};
WmInfo::Detail::Focus                                   focus{&core_arena};

Timer::EventHandle            refresh_timer{};
bool                          is_windows_active{};
Hyprland::Windows::Options    windows_options{};
pmr::vector<Hyprland::Window> windows{&windows_arena};
Timer::EventHandle            poll_timer{};
bool                          has_warned_stable_id{};

void (*listener)(Update){};

void notify(Update u) {
	if(u != Update::None && listener)
		listener(u);
}

template<typename C>
void release(C& c) {
	C{c.get_allocator()}.swap(c);
}

void trim_heap() {
#ifdef __GLIBC__
	malloc_trim(0);
#endif
}

void cancel_timer(Timer::EventHandle& timer) {
	Timer::cancel(timer);
	timer = {};
}

int connect_socket(string_view name) {
	sockaddr_un addr{.sun_family = AF_UNIX, .sun_path = {}};
	if(socket_dir.size() + name.size() >= sizeof(addr.sun_path)) {
		Log::logger(Log::LogLevel::Warning, R"_(Hyprland: socket path too long, path="{}{}")_", socket_dir, name);
		return -1;
	}
	ranges::copy(name, ranges::copy(socket_dir, addr.sun_path).out);
	const string_view path{addr.sun_path};

	const int fd{socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)};
	if(fd == -1) {
		Log::logger(Log::LogLevel::Warning, "Hyprland: socket failed: {}", strerror(errno));
		return -1;
	}
	if(connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == -1) {
		Log::logger(Log::LogLevel::Warning, R"_(Hyprland: connect failed: {}, path="{}")_", strerror(errno), path);
		close(fd);
		return -1;
	}
	return fd;
}

optional<PageString> request(string_view command) {
	const int fd{connect_socket(".socket.sock")};
	if(fd == -1)
		return nullopt;
	// Hyprland answers from its main thread; a hung compositor must not hang the island.
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &k_ipc_timeout, sizeof(k_ipc_timeout));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &k_ipc_timeout, sizeof(k_ipc_timeout));

	for(size_t sent{}; sent < command.size();) {
		const ssize_t n{send(fd, command.data() + sent, command.size() - sent, MSG_NOSIGNAL)};
		if(n == -1 && errno == EINTR)
			continue;
		if(n <= 0) {
			Log::logger(Log::LogLevel::Warning, "Hyprland: send {} failed: {}", command, strerror(errno));
			close(fd);
			return nullopt;
		}
		sent += static_cast<size_t>(n);
	}

	PageString out;
	size_t     used{};
	while(true) {
		if(out.size() - used < 4096)
			out.resize(max<size_t>(out.size() * 2, 8192));
		const ssize_t n{read(fd, out.data() + used, out.size() - used)};
		if(n > 0) {
			used += static_cast<size_t>(n);
			continue;
		}
		if(n == 0)
			break;
		if(errno == EINTR)
			continue;
		Log::logger(Log::LogLevel::Warning, "Hyprland: read {} failed: {}", command, strerror(errno));
		close(fd);
		return nullopt;
	}
	close(fd);
	out.resize(used);
	return out;
}

template<typename T>
[[nodiscard]] bool query(string_view command, T& out) {
	const auto reply{request(command)};
	if(!reply)
		return false;
	if(const auto error{glz::read<k_read_opts>(out, *reply)}) {
		Log::logger(Log::LogLevel::Warning, "Hyprland: bad {} reply: {}", command, glz::format_error(error, *reply));
		return false;
	}
	return true;
}

optional<int32_t> parse_int(string_view s) {
	int32_t    value{};
	const auto [end, ec]{from_chars(s.data(), s.data() + s.size(), value)};
	if(ec != errc{} || end != s.data() + s.size())
		return nullopt;
	return value;
}

constexpr bool is_tracked(const optional<int32_t>& id) {
	return id && *id >= 1 && *id <= Hyprland::k_workspace_count;
}

uint16_t to_u16(int64_t v) {
	return static_cast<uint16_t>(clamp<int64_t>(v, 0, UINT16_MAX));
}

// Monitor ids are small; -1 stands for none.
int8_t to_monitor(int32_t v) {
	return static_cast<int8_t>(clamp<int32_t>(v, -1, INT8_MAX));
}

// The buffer is in the window's monitor pixels; dividing by that monitor's scale gives logical size,
// which is steadier than the IPC size while the window resizes.
double target_factor(uint64_t address) {
	float monitor_scale{1.f};
	if(const auto win{ranges::find(windows, address, &Hyprland::Window::address)}; win != windows.end())
		if(const auto m{ranges::find(monitors, win->monitor, &Hyprland::Monitor::id)}; m != monitors.end())
			monitor_scale = m->scale;
	const float island_scale{Wayland::get_scale()};
	return min(1.0,
		static_cast<double>(windows_options.image_scale) * (island_scale > 0.f ? island_scale : 1.f) / monitor_scale);
}

bool is_window_alive(uint64_t address) {
	return ranges::contains(windows, address, &Hyprland::Window::address);
}

void notify_images() {
	notify(Update::Images);
}

Update refresh_workspaces() {
	pmr::vector<Hyprland::Raw::Monitor>   raw_monitors{&core_arena};
	pmr::vector<Hyprland::Raw::Workspace> raw_workspaces{&core_arena};
	if(!query("j/monitors", raw_monitors) || !query("j/workspaces", raw_workspaces))
		return Update::None;

	pmr::vector<Hyprland::Monitor> new_monitors{&core_arena};
	new_monitors.reserve(raw_monitors.size());
	for(auto& m : raw_monitors) {
		if(m.disabled)
			continue;
		const float    scale{m.scale > 0.f ? m.scale : 1.f};
		const uint16_t width{to_u16(lround(static_cast<float>(m.width) / scale))};
		const uint16_t height{to_u16(lround(static_cast<float>(m.height) / scale))};
		const bool     is_rotated{m.transform % 2 != 0};
		new_monitors.push_back({
			.id = to_monitor(m.id),
			.x = m.x,
			.y = m.y,
			.width = is_rotated ? height : width,
			.height = is_rotated ? width : height,
			.scale = scale,
			.reserved = {to_u16(m.reserved[0]), to_u16(m.reserved[1]), to_u16(m.reserved[2]), to_u16(m.reserved[3])},
			.active_workspace = m.active_workspace.id.value_or(0),
			.is_focused = m.focused,
			.name = std::move(m.name),
		});
	}

	auto new_workspaces{absent_workspaces()};
	for(const auto& w : raw_workspaces) {
		if(!is_tracked(w.id))
			continue;
		new_workspaces[static_cast<size_t>(*w.id - 1)] = {
			.id           = *w.id,
			.monitor      = to_monitor(w.monitor_id.value_or(-1)),
			.window_count = to_u16(w.windows),
			.is_present   = true,
		};
	}

	const auto focus{[](const Hyprland::Monitor& m) { return pair{m.active_workspace, m.is_focused}; }};
	const bool is_focus_same{ranges::equal(new_monitors, monitors, {}, focus, focus)};
	Update     changed{};
	if(new_monitors != monitors || new_workspaces != workspaces)
		changed = Update::Workspaces;
	if(!is_focus_same)
		changed = changed | Update::Active;
	monitors   = std::move(new_monitors);
	workspaces = new_workspaces;

	if(const auto focused{ranges::find_if(monitors, &Hyprland::Monitor::is_focused)};
		focused != monitors.end() && focused->active_workspace != active_workspace) {
		active_workspace = focused->active_workspace;
		changed          = changed | Update::Active;
	}
	return changed;
}

// The reply is {} while no window has focus, which leaves both fields empty.
Update refresh_focus() {
	Hyprland::Raw::ActiveWindow raw;
	if(!query("j/activewindow", raw))
		return Update::None;
	return focus.set(raw.title, raw.class_name);
}

Update refresh_windows() {
	pmr::vector<Hyprland::Raw::Client> raw_clients{&windows_arena};
	if(!query("j/clients", raw_clients))
		return Update::None;

	pmr::vector<Hyprland::Window> new_windows{&windows_arena};
	new_windows.reserve(raw_clients.size());
	for(auto& c : raw_clients) {
		if(!c.mapped || !is_tracked(c.workspace.id))
			continue;
		new_windows.push_back({
			.address     = parse_hex(c.address),
			.stable_id   = parse_hex(c.stable_id),
			.workspace   = *c.workspace.id,
			.monitor     = to_monitor(c.monitor),
			.x           = c.at[0],
			.y           = c.at[1],
			.width       = to_u16(c.size[0]),
			.height      = to_u16(c.size[1]),
			.focus_order = to_u16(c.focus_history_id),
			.is_floating = c.floating,
			.is_hidden   = c.hidden,
		});
	}
	if(new_windows == windows)
		return Update::None;
	windows = std::move(new_windows);
	Capture::retain();
	return Update::Windows;
}

void on_refresh_timer() {
	refresh_timer = {};
	Update changed{refresh_workspaces()};
	if(is_windows_active) {
		changed = changed | refresh_windows();
		Capture::sync_scale();
	}
	notify(changed);
}

void schedule_refresh() {
	if(!Timer::is_pending(refresh_timer))
		refresh_timer = Timer::push(k_refresh_delay, on_refresh_timer, 0.f);
}

void on_poll_timer() {
	poll_timer = Timer::push(windows_options.poll_interval, on_poll_timer, 0.f);
	const Update changed{refresh_windows()};
	Capture::sync_scale();
	notify(changed);
}

Update set_active(int32_t id) {
	if(const auto focused{ranges::find_if(monitors, &Hyprland::Monitor::is_focused)}; focused != monitors.end())
		focused->active_workspace = id;
	if(id == active_workspace)
		return Update::None;
	active_workspace = id;
	return Update::Active;
}

Update handle_event(string_view line) {
	const size_t sep{line.find(">>")};
	if(sep == string_view::npos)
		return Update::None;
	const string_view name{line.substr(0, sep)};
	const string_view data{line.substr(sep + 2)};

	Update changed{};
	if(name == "workspacev2") {
		if(const auto id{parse_int(data.substr(0, data.find(',')))})
			changed = set_active(*id);
	} else if(name == "focusedmonv2") {
		const size_t      comma{data.rfind(',')};
		const string_view monitor{data.substr(0, comma)};
		const auto        id{comma == string_view::npos ? nullopt : parse_int(data.substr(comma + 1))};
		if(!id)
			return Update::None;
		bool is_known{};
		for(auto& m : monitors) {
			const bool is_focused{m.name == monitor};
			if(m.is_focused != is_focused)
				changed = Update::Active;
			m.is_focused = is_focused;
			is_known     = is_known || is_focused;
		}
		changed = changed | set_active(*id);
		if(!is_known)
			schedule_refresh();
	} else if(name == "activewindow") {
		// "class,title", sent again when the focused window's title changes; a class holds no comma.
		const size_t comma{data.find(',')};
		if(comma == string_view::npos)
			return Update::None;
		changed = focus.set(data.substr(comma + 1), data.substr(0, comma));
	}

	if(ranges::contains(k_refresh_events, name))
		schedule_refresh();
	return changed;
}

}

namespace Hyprland {

bool start() {
	if(event_fd != -1)
		return true;

	const char* runtime{getenv("XDG_RUNTIME_DIR")};
	if(!runtime || !*runtime) {
		Log::logger(Log::LogLevel::Error, "Hyprland: XDG_RUNTIME_DIR is not set");
		return false;
	}

	const char* signature{getenv("HYPRLAND_INSTANCE_SIGNATURE")};
	if(!signature || !*signature) {
		Log::logger(Log::LogLevel::Warning,
			"Hyprland: HYPRLAND_INSTANCE_SIGNATURE is not set, not running under Hyprland");
		return false;
	}

	socket_dir = format("{}/hypr/{}/", runtime, signature);

	// Connect before the first query so no event between the two is lost.
	event_fd = connect_socket(".socket2.sock");
	if(event_fd == -1) {
		Log::logger(Log::LogLevel::Error, "Hyprland: no event socket at \"{}.socket2.sock\"", socket_dir);
		stop();
		return false;
	}
	if(const int flags{fcntl(event_fd, F_GETFL)}; flags == -1 || fcntl(event_fd, F_SETFL, flags | O_NONBLOCK) == -1) {
		const int code{errno};
		Log::logger(Log::LogLevel::Error, "Hyprland: cannot make the event socket non-blocking: {}", strerror(code));
		stop();
		return false;
	}

	static_cast<void>(refresh_workspaces());
	static_cast<void>(refresh_focus());
	Log::logger(Log::LogLevel::Debug,
		"Hyprland: started, {} monitors, active workspace {}",
		monitors.size(),
		active_workspace);
	return true;
}

void stop() {
	Windows::stop();
	cancel_timer(refresh_timer);
	if(event_fd != -1)
		close(event_fd);
	event_fd = -1;
	release(socket_dir);
	release(line_buffer);
	release(monitors);
	focus.release();
	core_arena.release();
	workspaces       = absent_workspaces();
	active_workspace = 0;
	trim_heap();
}

bool is_active() {
	return event_fd != -1;
}

int get_fd() {
	return event_fd;
}

void process() {
	if(event_fd == -1)
		return;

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
		Log::logger(Log::LogLevel::Warning,
			"Hyprland: event socket closed{}",
			n == 0 ? string{} : format(": {}", strerror(errno)));
		is_closed = true;
		break;
	}

	Update changed{};
	size_t start{};
	for(size_t end; (end = line_buffer.find('\n', start)) != string::npos; start = end + 1)
		changed = changed | handle_event(string_view{line_buffer}.substr(start, end - start));
	line_buffer.erase(0, start);
	if(line_buffer.size() > k_max_line) {
		Log::logger(Log::LogLevel::Warning, "Hyprland: dropping an event line over {} bytes", k_max_line);
		line_buffer.clear();
	}

	if(is_closed) {
		stop();
		changed = Update::Active | Update::Workspaces | Update::Windows | Update::Images | Update::Focus;
	}
	notify(changed);
}

void set_listener(void (*l)(Update)) {
	listener = l;
}

span<const Monitor> get_monitors() {
	return monitors;
}

const array<Workspace, k_workspace_count>& get_workspaces() {
	return workspaces;
}

int32_t get_active_workspace() {
	return active_workspace;
}

WmInfo::FocusedWindow get_focused_window() {
	return focus.get();
}

}

namespace Hyprland::Windows {

bool start(const Options& options) {
	if(event_fd == -1) {
		Log::logger(Log::LogLevel::Error, "Hyprland: window manager is not started; call WmInfo::start() first");
		return false;
	}
	if(Wayland::get_display() == nullptr) {
		Log::logger(Log::LogLevel::Error, "Hyprland: Wayland is not initialized; call Wayland::init() first");
		return false;
	}
	windows_options                = options;
	windows_options.poll_interval  = max(windows_options.poll_interval, 1ms);
	windows_options.frame_interval = max(windows_options.frame_interval, 0ms);
	windows_options.image_scale    = clamp(windows_options.image_scale, 0.01f, 1.f);
	Capture::start(Wayland::get_display(),
		{.frame_interval  = windows_options.frame_interval,
		 .target_factor   = target_factor,
		 .is_window_alive = is_window_alive,
		 .notify_images   = notify_images});
	Capture::sync_scale();
	cancel_timer(poll_timer);
	poll_timer = Timer::push(windows_options.poll_interval, on_poll_timer, 0.f);
	if(!is_windows_active) {
		is_windows_active = true;
		static_cast<void>(refresh_windows());
		Log::logger(Log::LogLevel::Debug, "Hyprland: tracking {} windows", windows.size());
	}
	return true;
}

void stop() {
	if(!is_windows_active)
		return;
	is_windows_active = false;
	cancel_timer(poll_timer);
	Capture::stop();
	release(windows);
	windows_arena.release();
	trim_heap();
}

bool is_active() {
	return is_windows_active;
}

span<const Window> get_windows() {
	return windows;
}

bool watch(uint64_t address) {
	if(!is_windows_active)
		return false;
	const auto it{ranges::find(windows, address, &Window::address)};
	if(it == windows.end())
		return false;
	if(it->stable_id == 0) {
		if(!has_warned_stable_id)
			Log::logger(Log::LogLevel::Warning, "Hyprland: this version reports no window stableId, no window images");
		has_warned_stable_id = true;
		return false;
	}
	return Capture::watch(address, it->stable_id);
}

void unwatch(uint64_t address) {
	Capture::unwatch(address);
}

void unwatch_all() {
	Capture::unwatch_all();
}

const Image* get_image(uint64_t address) {
	return Capture::get_image(address);
}

}
