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
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <glaze/json/read.hpp>
#include <poll.h>
#include <unistd.h>

#include "backend/wminfo/detail.hpp"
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

struct WindowFocusChanged {
	optional<uint64_t> id;
};

struct Event {
	optional<WorkspacesChanged>     workspaces_changed;
	optional<WorkspaceActivated>    workspace_activated;
	optional<WindowsChanged>        windows_changed;
	optional<WindowOpenedOrChanged> window_opened_or_changed;
	optional<WindowClosed>          window_closed;
	optional<WindowFocusChanged>    window_focus_changed;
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
		&T::window_closed,
		"WindowFocusChanged",
		&T::window_focus_changed);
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
using namespace WmInfo::Detail;

constexpr glz::opts    k_read_opts{.error_on_unknown_keys = false};
constexpr milliseconds k_snapshot_timeout{1000};
// WindowsChanged carries every window with its title, so lines can be long.
constexpr size_t k_max_line{size_t{1024} * 1024};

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
Monitors                          monitors{&arena};

Workspaces workspaces{absent_workspaces()};
int32_t    active_workspace{};
Focus      focus{&arena};

void (*listener)(Update){};

// Connects to the niri socket and sends one request; returns the descriptor, or -1.
int open_request(string_view request) {
	const int fd{connect_unix(socket_path, "Niri")};
	if(fd == -1)
		return -1;
	if(!send_all(fd, format("\"{}\"\n", request), "Niri")) {
		close(fd);
		return -1;
	}
	return fd;
}

// Sends a request and returns its single-line reply.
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
	if(const auto error{glz::read<k_read_opts>(parsed, *reply)}) {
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

	Monitors new_monitors{&arena};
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
	return commit(monitors, workspaces, active_workspace, std::move(new_monitors), new_workspaces, new_active);
}

Update refresh_focus() {
	const auto it{ranges::find_if(raw_windows, &Niri::Raw::Window::is_focused)};
	if(it == raw_windows.end())
		return focus.clear();
	return focus.set(it->title ? string_view{*it->title} : string_view{},
		it->app_id ? string_view{*it->app_id} : string_view{});
}

void focus_window(optional<uint64_t> id) {
	for(auto& w : raw_windows)
		w.is_focused = id == w.id;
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

// What events left out of date.
struct Stale {
	bool has_workspaces_{}; // also when a window opens, closes or moves: workspaces count their windows
	bool has_focus_{};
};

void handle_event(string_view line, Stale& stale) {
	Niri::Raw::Event event;
	if(const auto error{glz::read<k_read_opts>(event, line)}) {
		Log::logger(Log::LogLevel::Warning, "Niri: bad event: {}", glz::format_error(error, line));
		return;
	}

	if(event.workspaces_changed) {
		raw_workspaces.assign_range(event.workspaces_changed->workspaces | views::as_rvalue);
		refresh_outputs();
		has_workspaces        = true;
		stale.has_workspaces_ = true;
	}
	if(event.workspace_activated) {
		activate(event.workspace_activated->id, event.workspace_activated->focused);
		stale.has_workspaces_ = true;
	}
	if(event.windows_changed) {
		raw_windows.assign_range(event.windows_changed->windows | views::as_rvalue);
		has_windows = true;
		stale       = {.has_workspaces_ = true, .has_focus_ = true};
	}
	if(event.window_opened_or_changed) {
		auto& win{event.window_opened_or_changed->window};
		if(win.is_focused)
			focus_window(win.id);
		const auto it{ranges::find(raw_windows, win.id, &Niri::Raw::Window::id)};
		if(it == raw_windows.end() || it->workspace_id != win.workspace_id)
			stale.has_workspaces_ = true;
		stale.has_focus_ = true;
		if(it != raw_windows.end())
			*it = std::move(win);
		else
			raw_windows.push_back(std::move(win));
	}
	if(event.window_closed) {
		erase_if(raw_windows, [id{event.window_closed->id}](const auto& w) { return w.id == id; });
		stale = {.has_workspaces_ = true, .has_focus_ = true};
	}
	if(event.window_focus_changed) {
		focus_window(event.window_focus_changed->id);
		stale.has_focus_ = true;
	}
}

bool read_events(Stale& stale) {
	const bool is_open{read_available(event_fd, line_buffer, "Niri")};

	size_t start{};
	for(size_t end; (end = line_buffer.find('\n', start)) != string::npos; start = end + 1)
		handle_event(string_view{line_buffer}.substr(start, end - start), stale);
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
	if(!set_nonblocking(event_fd, "Niri")) {
		stop();
		return false;
	}

	const auto deadline{steady_clock::now() + k_snapshot_timeout};
	Stale      stale{};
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
		if(!read_events(stale)) {
			stop();
			return false;
		}
	}
	static_cast<void>(rebuild());
	static_cast<void>(refresh_focus());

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
	focus.release();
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

	Stale stale{};
	if(!read_events(stale)) {
		stop();
		notify(listener, Update::Active | Update::Workspaces | Update::Focus);
		return;
	}
	Update update{Update::None};
	if(stale.has_workspaces_)
		update = update | rebuild();
	if(stale.has_focus_)
		update = update | refresh_focus();
	notify(listener, update);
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
