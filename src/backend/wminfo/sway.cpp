#include "backend/wminfo/sway.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory_resource>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <glaze/json/read.hpp>
#include <unistd.h>

#include "backend/timer.hpp"
#include "backend/wminfo/detail.hpp"
#include "utils/log.hpp"
#include "utils/page_resource.hpp"

using namespace std;
using namespace std::chrono;

namespace Sway::Raw {

struct WindowEvent {
	std::string change;
	Node        container;
};

}

template<>
struct glz::meta<Sway::Raw::WindowProperties> {
	using T                     = Sway::Raw::WindowProperties;
	static constexpr auto value = glz::object("class", &T::class_name);
};

template<>
struct glz::meta<Sway::Raw::Node> {
	using T                     = Sway::Raw::Node;
	static constexpr auto value = glz::object("type",
		&T::type,
		"num",
		&T::num,
		"focused",
		&T::focused,
		"name",
		&T::name,
		"app_id",
		&T::app_id,
		"window_properties",
		&T::window_properties,
		"nodes",
		&T::nodes,
		"floating_nodes",
		&T::floating_nodes);
};

namespace {

using Sway::Update;
using namespace WmInfo::Detail;

// i3 IPC: every message is this magic, a payload length and a type, both native-endian, then the payload.
constexpr string_view k_magic{"i3-ipc"};
constexpr size_t      k_header_size{k_magic.size() + 2 * sizeof(uint32_t)};
constexpr size_t      k_max_message{size_t{16} * 1024 * 1024};

enum class Message : uint32_t {
	GetWorkspaces = 1,
	Subscribe     = 2,
	GetOutputs    = 3,
	GetTree       = 4,
};

constexpr uint32_t k_event_bit{0x80000000};
constexpr uint32_t k_event_window{k_event_bit | 3};
constexpr uint32_t k_event_shutdown{k_event_bit | 6};

constexpr glz::opts    k_read_opts{.error_on_unknown_keys = false};
constexpr milliseconds k_refresh_delay{50};

PageResource arena;

pmr::string socket_path{&arena};
int         event_fd{-1};
pmr::string event_buffer{&arena};
Monitors    monitors{&arena};
Workspaces  workspaces{absent_workspaces()};
int32_t     active_workspace{};
Focus       focus{&arena};

Timer::EventHandle refresh_timer{};

void (*listener)(Update){};

bool write_message(int fd, Message type, string_view payload) {
	string     out(k_header_size + payload.size(), '\0');
	const auto length{static_cast<uint32_t>(payload.size())};
	const auto code{to_underlying(type)};
	ranges::copy(k_magic, out.begin());
	memcpy(out.data() + k_magic.size(), &length, sizeof(length));
	memcpy(out.data() + k_magic.size() + sizeof(length), &code, sizeof(code));
	ranges::copy(payload, out.begin() + static_cast<ptrdiff_t>(k_header_size));
	return send_all(fd, out, "Sway");
}

bool read_exact(int fd, char* out, size_t size) {
	for(size_t got{}; got < size;) {
		const ssize_t n{read(fd, out + got, size - got)};
		if(n == -1 && errno == EINTR)
			continue;
		if(n <= 0) {
			Log::logger(Log::LogLevel::Warning,
				"Sway: read failed: {}",
				n == 0 ? "connection closed" : strerror(errno));
			return false;
		}
		got += static_cast<size_t>(n);
	}
	return true;
}

// Reads one reply on a blocking socket; events never arrive on a socket that has not subscribed.
optional<string> read_reply(int fd) {
	array<char, k_header_size> header{};
	if(!read_exact(fd, header.data(), header.size()))
		return nullopt;
	if(string_view{header.data(), k_magic.size()} != k_magic) {
		Log::logger(Log::LogLevel::Warning, "Sway: bad reply header");
		return nullopt;
	}
	uint32_t length{};
	memcpy(&length, header.data() + k_magic.size(), sizeof(length));
	if(length > k_max_message) {
		Log::logger(Log::LogLevel::Warning, "Sway: reply of {} bytes is too long", length);
		return nullopt;
	}
	string payload(length, '\0');
	if(!read_exact(fd, payload.data(), payload.size()))
		return nullopt;
	return payload;
}

template<typename T>
[[nodiscard]] bool query(int fd, Message type, T& out) {
	if(!write_message(fd, type, {}))
		return false;
	const auto reply{read_reply(fd)};
	if(!reply)
		return false;
	if(const auto error{glz::read<k_read_opts>(out, *reply)}) {
		Log::logger(Log::LogLevel::Warning,
			"Sway: bad reply to message {}: {}",
			to_underlying(type),
			glz::format_error(error, *reply));
		return false;
	}
	return true;
}

// Every leaf container is a window; workspaces and split containers only hold them.
uint16_t count_windows(const Sway::Raw::Node& node) {
	if(node.nodes.empty() && node.floating_nodes.empty())
		return node.type == "con" || node.type == "floating_con" ? 1 : 0;
	uint32_t count{};
	for(const auto& child : node.nodes)
		count += count_windows(child);
	for(const auto& child : node.floating_nodes)
		count += count_windows(child);
	return to_u16(count);
}

void count_workspaces(const Sway::Raw::Node& node, array<uint16_t, Sway::k_workspace_count>& counts) {
	if(node.type == "workspace") {
		if(node.num && is_tracked(*node.num))
			counts[static_cast<size_t>(*node.num - 1)] = count_windows(node);
		return;
	}
	for(const auto& child : node.nodes)
		count_workspaces(child, counts);
}

bool is_window(const Sway::Raw::Node& node) {
	return (node.type == "con" || node.type == "floating_con") && node.nodes.empty() && node.floating_nodes.empty();
}

const Sway::Raw::Node* find_focused(const Sway::Raw::Node& node) {
	if(node.focused)
		return &node;
	for(const auto* children : {&node.nodes, &node.floating_nodes})
		for(const auto& child : *children)
			if(const auto* found{find_focused(child)})
				return found;
	return nullptr;
}

// A focused workspace or split container is not a window, so it clears the focus.
Update set_focus(const Sway::Raw::Node* node) {
	if(!node || !is_window(*node))
		return focus.clear();
	const auto  text{[](const optional<string>& s) { return s ? string_view{*s} : string_view{}; }};
	string_view app_id{text(node->app_id)};
	if(app_id.empty() && node->window_properties)
		app_id = text(node->window_properties->class_name);
	return focus.set(text(node->name), app_id);
}

Update refresh() {
	const int fd{connect_unix(socket_path, "Sway")};
	if(fd == -1)
		return Update::None;
	vector<Sway::Raw::Output>    raw_outputs;
	vector<Sway::Raw::Workspace> raw_workspaces;
	Sway::Raw::Node              tree;
	const bool                   is_read{query(fd, Message::GetOutputs, raw_outputs) &&
		query(fd, Message::GetWorkspaces, raw_workspaces) && query(fd, Message::GetTree, tree)};
	close(fd);
	if(!is_read)
		return Update::None;

	erase_if(raw_outputs, [](const auto& o) { return !o.active; });
	const auto monitor_of{[&raw_outputs](string_view name) {
		const auto it{ranges::find(raw_outputs, name, &Sway::Raw::Output::name)};
		return it == raw_outputs.end() ? int8_t{-1}
									   : static_cast<int8_t>(min<ptrdiff_t>(it - raw_outputs.begin(), INT8_MAX));
	}};

	Monitors new_monitors{&arena};
	new_monitors.reserve(raw_outputs.size());
	for(size_t i{}; i < raw_outputs.size(); ++i) {
		const auto& o{raw_outputs[i]};
		const auto  shown{
			ranges::find_if(raw_workspaces, [&o](const auto& w) { return w.visible && w.output == o.name; })};
		array<uint16_t, 4> reserved{};
		int32_t            active{};
		if(shown != raw_workspaces.end()) {
			const auto& [x, y, w, h]{shown->rect};
			reserved = {to_u16(x - o.rect.x),
				to_u16(y - o.rect.y),
				to_u16(o.rect.x + o.rect.width - x - w),
				to_u16(o.rect.y + o.rect.height - y - h)};
			active   = shown->num;
		}
		new_monitors.push_back({
			.id               = static_cast<int8_t>(min<size_t>(i, INT8_MAX)),
			.x                = o.rect.x,
			.y                = o.rect.y,
			.width            = to_u16(o.rect.width),
			.height           = to_u16(o.rect.height),
			.scale            = o.scale > 0.0 ? static_cast<float>(o.scale) : 1.f,
			.reserved         = reserved,
			.active_workspace = active,
			.is_focused       = o.focused,
			.name             = o.name,
		});
	}

	array<uint16_t, Sway::k_workspace_count> counts{};
	count_workspaces(tree, counts);

	auto    new_workspaces{absent_workspaces()};
	int32_t new_active{};
	for(const auto& w : raw_workspaces) {
		if(w.focused)
			new_active = w.num > 0 ? w.num : 0;
		if(!is_tracked(w.num))
			continue;
		new_workspaces[static_cast<size_t>(w.num - 1)] = {
			.id           = w.num,
			.monitor      = monitor_of(w.output),
			.window_count = counts[static_cast<size_t>(w.num - 1)],
			.is_present   = true,
		};
	}
	return commit(monitors, workspaces, active_workspace, std::move(new_monitors), new_workspaces, new_active) |
		set_focus(find_focused(tree));
}

void on_refresh_timer() {
	refresh_timer = {};
	notify(listener, refresh());
}

void schedule_refresh() {
	if(!Timer::is_pending(refresh_timer))
		refresh_timer = Timer::push(k_refresh_delay, on_refresh_timer, 0.f);
}

// Focus and title changes carry the window, so they need no refresh; marks and urgency change nothing tracked.
Update handle_window_event(string_view payload) {
	Sway::Raw::WindowEvent event;
	if(glz::read<k_read_opts>(event, payload)) {
		schedule_refresh();
		return Update::None;
	}
	if(event.change == "focus" || (event.change == "title" && event.container.focused))
		return set_focus(&event.container);
	if(event.change == "new" || event.change == "close" || event.change == "move")
		schedule_refresh();
	return Update::None;
}

// Handles every complete message in the buffer; returns false on shutdown or a corrupt stream.
bool handle_events(Update& changed) {
	size_t start{};
	while(event_buffer.size() - start >= k_header_size) {
		const string_view header{string_view{event_buffer}.substr(start, k_header_size)};
		if(!header.starts_with(k_magic)) {
			Log::logger(Log::LogLevel::Warning, "Sway: bad event header");
			return false;
		}
		uint32_t length{};
		uint32_t type{};
		memcpy(&length, header.data() + k_magic.size(), sizeof(length));
		memcpy(&type, header.data() + k_magic.size() + sizeof(length), sizeof(type));
		if(length > k_max_message) {
			Log::logger(Log::LogLevel::Warning, "Sway: event of {} bytes is too long", length);
			return false;
		}
		if(event_buffer.size() - start - k_header_size < length)
			break;
		const string_view payload{string_view{event_buffer}.substr(start + k_header_size, length)};
		start += k_header_size + length;

		if(type == k_event_shutdown) {
			Log::logger(Log::LogLevel::Warning, "Sway: compositor is shutting down");
			return false;
		}
		if(type == k_event_window)
			changed = changed | handle_window_event(payload);
		else if((type & k_event_bit) != 0)
			schedule_refresh();
	}
	event_buffer.erase(0, start);
	return true;
}

}

namespace Sway {

bool start() {
	if(event_fd != -1)
		return true;

	const char* path{getenv("SWAYSOCK")};
	if(!path || !*path) {
		Log::logger(Log::LogLevel::Warning, "Sway: SWAYSOCK is not set, not running under Sway");
		return false;
	}
	socket_path = path;

	// Subscribe before the first query so no event between the two is lost.
	event_fd = connect_unix(socket_path, "Sway");
	if(event_fd == -1 ||
		!write_message(event_fd, Message::Subscribe, R"(["workspace","window","output","shutdown"])")) {
		Log::logger(Log::LogLevel::Error, R"_(Sway: cannot subscribe to events, path="{}")_", socket_path);
		stop();
		return false;
	}
	if(const auto reply{read_reply(event_fd)}; !reply || reply->find("true") == string::npos) {
		Log::logger(Log::LogLevel::Error, "Sway: subscription refused");
		stop();
		return false;
	}
	if(!set_nonblocking(event_fd, "Sway")) {
		stop();
		return false;
	}

	static_cast<void>(refresh());
	Log::logger(Log::LogLevel::Debug,
		"Sway: started, {} monitors, active workspace {}",
		monitors.size(),
		active_workspace);
	return true;
}

void stop() {
	Timer::cancel(refresh_timer);
	refresh_timer = {};
	if(event_fd != -1)
		close(event_fd);
	event_fd = -1;
	release(socket_path);
	release(event_buffer);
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
	const bool is_open{read_available(event_fd, event_buffer, "Sway")};
	Update     changed{};
	if(!handle_events(changed) || !is_open) {
		stop();
		changed = Update::Active | Update::Workspaces | Update::Focus;
	}
	notify(listener, changed);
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
