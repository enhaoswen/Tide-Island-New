#include "backend/wminfo/niri.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <format>
#include <map>
#include <memory_resource>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <malloc.h>
#include <poll.h>
#include <unistd.h>
#include <glaze/json/read.hpp>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>

#include "utils/log.hpp"
#include "utils/page_resource.hpp"

using namespace std;
using namespace std::chrono;

namespace Niri::Raw {

struct WorkspacesChanged {
	vector<Workspace> workspaces;
};

struct WorkspaceActivated {
	uint64_t id{};
	bool     focused{};
};

struct WindowsChanged {
	vector<Window> windows;
};

struct WindowOpenedOrChanged {
	Window window;
};

struct WindowClosed {
	uint64_t id{};
};

struct Event {
	optional<WorkspacesChanged>     workspaces_changed;
	optional<WorkspaceActivated>    workspace_activated;
	optional<WindowsChanged>        windows_changed;
	optional<WindowOpenedOrChanged> window_opened_or_changed;
	optional<WindowClosed>          window_closed;
};

struct OutputsResponse {
	map<string, Output> outputs;
};

struct OutputsReply {
	optional<OutputsResponse> ok;
	optional<string>          err;
};

}

template<>
struct glz::meta<Niri::Raw::Event> {
	using T                     = Niri::Raw::Event;
	static constexpr auto value = glz::object("WorkspacesChanged",
		&T::workspaces_changed,
		"WorkspaceActivated",
		&T::workspace_activated,
		"WindowsChanged",
		&T::windows_changed,
		"WindowOpenedOrChanged",
		&T::window_opened_or_changed,
		"WindowClosed",
		&T::window_closed);
};

template<>
struct glz::meta<Niri::Raw::OutputsResponse> {
	using T                     = Niri::Raw::OutputsResponse;
	static constexpr auto value = glz::object("Outputs", &T::outputs);
};

template<>
struct glz::meta<Niri::Raw::OutputsReply> {
	using T                     = Niri::Raw::OutputsReply;
	static constexpr auto value = glz::object("Ok", &T::ok, "Err", &T::err);
};

namespace {

using Niri::Update;

constexpr glz::opts    k_read_opts{.error_on_unknown_keys = false};
constexpr timeval      k_ipc_timeout{.tv_sec = 1, .tv_usec = 0};
constexpr milliseconds k_snapshot_timeout{1000};
constexpr size_t       k_max_line{size_t{1024} * 1024};

struct OutputInfo {
	string  name;
	int32_t x{};
	int32_t y{};
	int32_t width{};
	int32_t height{};
	float   scale{1.f};
};

PageResource arena;

pmr::string socket_path{&arena};
int         event_fd{-1};
pmr::string line_buffer{&arena};
bool        has_workspaces{};
bool        has_windows{};

pmr::vector<OutputInfo>           outputs{&arena};
pmr::vector<Niri::Raw::Workspace> raw_workspaces{&arena};
pmr::vector<Niri::Raw::Window>    raw_windows{&arena};
pmr::vector<Niri::Monitor>        monitors{&arena};

constexpr array<Niri::Workspace, Niri::k_workspace_count> absent_workspaces() {
	array<Niri::Workspace, Niri::k_workspace_count> out{};
	for(int32_t i{}; i < Niri::k_workspace_count; ++i)
		out[static_cast<size_t>(i)].id = i + 1;
	return out;
}

array<Niri::Workspace, Niri::k_workspace_count> workspaces{absent_workspaces()};
int32_t                                         active_workspace{};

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

uint16_t to_u16(int64_t v) {
	return static_cast<uint16_t>(clamp<int64_t>(v, 0, UINT16_MAX));
}

constexpr bool is_tracked(int32_t idx) {
	return idx >= 1 && idx <= Niri::k_workspace_count;
}

int open_request(string_view request) {
	sockaddr_un addr{.sun_family = AF_UNIX, .sun_path = {}};
	if(socket_path.size() >= sizeof(addr.sun_path)) {
		Log::logger(Log::LogLevel::Warning, R"_(Niri: socket path too long, path="{}")_", socket_path);
		return -1;
	}
	ranges::copy(socket_path, addr.sun_path);

	const int fd{socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)};
	if(fd == -1) {
		Log::logger(Log::LogLevel::Warning, "Niri: socket failed: {}", strerror(errno));
		return -1;
	}
	if(connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == -1) {
		Log::logger(Log::LogLevel::Warning, R"_(Niri: connect failed: {}, path="{}")_", strerror(errno), socket_path);
		close(fd);
		return -1;
	}
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &k_ipc_timeout, sizeof(k_ipc_timeout));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &k_ipc_timeout, sizeof(k_ipc_timeout));

	const string line{format("\"{}\"\n", request)};
	for(size_t sent{}; sent < line.size();) {
		const ssize_t n{send(fd, line.data() + sent, line.size() - sent, MSG_NOSIGNAL)};
		if(n == -1 && errno == EINTR)
			continue;
		if(n <= 0) {
			Log::logger(Log::LogLevel::Warning, "Niri: send {} failed: {}", request, strerror(errno));
			close(fd);
			return -1;
		}
		sent += static_cast<size_t>(n);
	}
	return fd;
}

optional<string> request(string_view request) {
	const int fd{open_request(request)};
	if(fd == -1)
		return nullopt;

	string            out;
	array<char, 4096> buf{};
	while(!out.ends_with('\n')) {
		const ssize_t n{read(fd, buf.data(), buf.size())};
		if(n > 0) {
			out.append(buf.data(), static_cast<size_t>(n));
			continue;
		}
		if(n == 0)
			break;
		if(errno == EINTR)
			continue;
		Log::logger(Log::LogLevel::Warning, "Niri: read {} failed: {}", request, strerror(errno));
		close(fd);
		return nullopt;
	}
	close(fd);
	return out;
}

void refresh_outputs() {
	const auto reply{request("Outputs")};
	if(!reply)
		return;
	Niri::Raw::OutputsReply parsed;
	if(const auto error{.count = glz::read<k_read_opts>(parsed, *reply)}) {
		Log::logger(Log::LogLevel::Warning, "Niri: bad Outputs reply: {}", glz::format_error(error, *reply));
		return;
	}
	if(!parsed.ok) {
		Log::logger(Log::LogLevel::Warning, "Niri: Outputs failed: {}", parsed.err.value_or("unknown error"));
		return;
	}

	outputs.clear();
	for(auto& [name, o] : parsed.ok->outputs) {
		if(!o.logical)
			continue;
		const auto& [x, y, width, height, scale]{*o.logical};
		outputs.push_back({
			.name   = name,
			.x      = x,
			.y      = y,
			.width  = static_cast<int32_t>(width),
			.height = static_cast<int32_t>(height),
			.scale  = scale > 0.0 ? static_cast<float>(scale) : 1.f,
		});
	}
}

int8_t find_output(const optional<string>& name) {
	if(!name)
		return -1;
	const auto it{ranges::find(outputs, *name, &OutputInfo::name)};
	return it == outputs.end() ? int8_t{-1} : static_cast<int8_t>(min<ptrdiff_t>(it - outputs.begin(), INT8_MAX));
}

Update rebuild() {
	const auto             focused{ranges::find_if(raw_workspaces, &Niri::Raw::Workspace::is_focused)};
	const optional<string> focused_output{focused == raw_workspaces.end() ? nullopt : focused->output};

	pmr::vector<Niri::Monitor> new_monitors{&arena};
	new_monitors.reserve(outputs.size());
	for(size_t i{}; i < outputs.size(); ++i) {
		const auto& o{outputs[i]};
		int32_t     active{};
		for(const auto& w : raw_workspaces)
			if(w.is_active && w.output == o.name)
				active = w.idx;
		new_monitors.push_back({
			.id               = static_cast<int8_t>(min<size_t>(i, INT8_MAX)),
			.x                = o.x,
			.y                = o.y,
			.width            = to_u16(o.width),
			.height           = to_u16(o.height),
			.scale            = o.scale,
			.reserved         = {},
			.active_workspace = active,
			.is_focused       = focused_output == o.name,
			.name             = o.name,
		});
	}

	auto new_workspaces{absent_workspaces()};
	for(const auto& w : raw_workspaces) {
		if(w.output != focused_output || !is_tracked(w.idx))
			continue;
		const auto count{ranges::count(raw_windows, optional{w.id}, &Niri::Raw::Window::workspace_id)};
		new_workspaces[static_cast<size_t>(w.idx - 1)] = {
			.id           = w.idx,
			.monitor      = find_output(w.output),
			.window_count = to_u16(count),
			.is_present   = count > 0 || w.is_active || w.name.has_value(),
		};
	}

	const int32_t new_active{focused == raw_workspaces.end() ? 0 : focused->idx};

	const auto focus{[](const Niri::Monitor& m) { return pair{m.active_workspace, m.is_focused}; }};
	Update     changed{};
	if(new_monitors != monitors || new_workspaces != workspaces)
		changed = Update::Workspaces;
	if(!ranges::equal(new_monitors, monitors, {}, focus, focus) || new_active != active_workspace)
		changed = changed | Update::Active;
	monitors         = std::move(new_monitors);
	workspaces       = new_workspaces;
	active_workspace = new_active;
	return changed;
}

void activate(uint64_t id, bool is_focused) {
	const auto target{ranges::find(raw_workspaces, id, &Niri::Raw::Workspace::id)};
	if(target == raw_workspaces.end())
		return;
	for(auto& w : raw_workspaces) {
		if(w.output == target->output)
			w.is_active = false;
		if(is_focused)
			w.is_focused = false;
	}
	target->is_active = true;
	if(is_focused)
		target->is_focused = true;
}

bool handle_event(string_view line) {
	Niri::Raw::Event event;
	if(const auto error{glz::read<k_read_opts>(event, line)}) {
		Log::logger(Log::LogLevel::Warning, "Niri: bad event: {}", glz::format_error(error, line));
		return false;
	}

	bool is_changed{};
	if(event.workspaces_changed) {
		raw_workspaces.assign(event.workspaces_changed->workspaces.begin(), event.workspaces_changed->workspaces.end());
		refresh_outputs();
		has_workspaces = true;
		is_changed     = true;
	}
	if(event.workspace_activated) {
		activate(event.workspace_activated->id, event.workspace_activated->focused);
		is_changed = true;
	}
	if(event.windows_changed) {
		raw_windows.assign(event.windows_changed->windows.begin(), event.windows_changed->windows.end());
		has_windows = true;
		is_changed  = true;
	}
	if(event.window_opened_or_changed) {
		const auto& win{event.window_opened_or_changed->window};
		if(const auto it{ranges::find(raw_windows, win.id, &Niri::Raw::Window::id)}; it != raw_windows.end())
			*it = win;
		else
			raw_windows.push_back(win);
		is_changed = true;
	}
	if(event.window_closed) {
		erase_if(raw_windows, [id{event.window_closed->id}](const auto& w) { return w.id == id; });
		is_changed = true;
	}
	return is_changed;
}

bool read_events(bool& is_changed) {
	array<char, 4096> buf{};
	bool              is_open{true};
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
			"Niri: event socket closed{}",
			n == 0 ? string{} : format(": {}", strerror(errno)));
		is_open = false;
		break;
	}

	size_t start{};
	for(size_t end; (end = line_buffer.find('\n', start)) != string::npos; start = end + 1)
		is_changed = handle_event(string_view{line_buffer}.substr(start, end - start)) || is_changed;
	line_buffer.erase(0, start);
	if(line_buffer.size() > k_max_line) {
		Log::logger(Log::LogLevel::Warning, "Niri: dropping an event line over {} bytes", k_max_line);
		line_buffer.clear();
	}
	return is_open;
}

}

namespace Niri {

bool start() {
	if(event_fd != -1)
		return true;

	const char* path{getenv("NIRI_SOCKET")};
	if(!path || !*path) {
		Log::logger(Log::LogLevel::Warning, "Niri: NIRI_SOCKET is not set, not running under niri");
		return false;
	}
	socket_path = path;

	event_fd = open_request("EventStream");
	if(event_fd == -1) {
		Log::logger(Log::LogLevel::Error, R"_(Niri: cannot open the event stream, path="{}")_", socket_path);
		stop();
		return false;
	}
	if(const int flags{fcntl(event_fd, F_GETFL)}; flags == -1 || fcntl(event_fd, F_SETFL, flags | O_NONBLOCK) == -1) {
		Log::logger(Log::LogLevel::Error, "Niri: cannot make the event socket non-blocking: {}", strerror(errno));
		stop();
		return false;
	}

	const auto deadline{steady_clock::now() + k_snapshot_timeout};
	bool       is_changed{};
	while(!has_workspaces || !has_windows) {
		const auto left{duration_cast<milliseconds>(deadline - steady_clock::now())};
		if(left <= milliseconds{})
			break;
		pollfd    pfd{.fd = event_fd, .events = POLLIN, .revents = 0};
		const int ready{poll(&pfd, 1, static_cast<int>(left.count()))};
		if(ready == -1 && errno == EINTR)
			continue;
		if(ready <= 0)
			break;
		if(!read_events(is_changed)) {
			stop();
			return false;
		}
	}
	static_cast<void>(rebuild());

	Log::logger(Log::LogLevel::Debug,
		"Niri: started, {} monitors, active workspace {}",
		monitors.size(),
		active_workspace);
	return true;
}

void stop() {
	if(event_fd != -1)
		close(event_fd);
	event_fd       = -1;
	has_workspaces = false;
	has_windows    = false;
	release(socket_path);
	release(line_buffer);
	release(outputs);
	release(raw_workspaces);
	release(raw_windows);
	release(monitors);
	arena.release();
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

	bool is_changed{};
	if(!read_events(is_changed)) {
		stop();
		notify(Update::Active | Update::Workspaces);
		return;
	}
	if(is_changed)
		notify(rebuild());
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

}
