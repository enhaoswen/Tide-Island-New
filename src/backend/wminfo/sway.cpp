#include "backend/ipc.hpp"
#include "backend/wminfo/sway.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <concepts>
#include <cstdlib>
#include <cstring>
#include <format>
#include <functional>
#include <memory_resource>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <glaze/json/read.hpp>
#include <unistd.h>

#include "backend/timer.hpp"
#include "backend/wayland.hpp"
#include "backend/wminfo/capture.hpp"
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
	static constexpr auto value = glz::object("id",
		&T::id,
		"type",
		&T::type,
		"layout",
		&T::layout,
		"rect",
		&T::rect,
		"window_rect",
		&T::window_rect,
		"deco_rect",
		&T::deco_rect,
		"focus",
		&T::focus,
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
		"foreign_toplevel_identifier",
		&T::foreign_toplevel_identifier,
		"nodes",
		&T::nodes,
		"floating_nodes",
		&T::floating_nodes);
};

namespace {

using Sway::Update;
using namespace WmInfo::Detail;

using Ipc::I3::k_header_size;

enum class Message : uint32_t {
	RunCommand    = 0,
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

// Each layer keeps its containers in its own arena, so stopping a layer returns all of its memory.
PageResource arena;
PageResource windows_arena;

pmr::string socket_path{&arena};
int         event_fd{-1};
pmr::string event_buffer{&arena};
Monitors    monitors{&arena};
Workspaces  workspaces{absent_workspaces()};
int32_t     active_workspace{};
Focus       focus{&arena};

Timer::EventHandle refresh_timer{};

bool                      is_windows_active{};
Sway::Windows::Options    windows_options{};
pmr::vector<Sway::Window> windows{&windows_arena};
Timer::EventHandle        poll_timer{};

void (*listener)(Update){};

void cancel_timer(Timer::EventHandle& timer) {
	Timer::cancel(timer);
	timer = {};
}

template<typename T>
[[nodiscard]] bool query(int fd, Message type, T& out) {
	const auto reply{Ipc::I3::request(fd, to_underlying(type), {}, "Sway")};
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

bool run_command(string_view command) {
	const int fd{connect_unix(socket_path, "Sway")};
	if(fd == -1)
		return false;
	vector<Sway::Raw::CommandResult> results;
	const auto                       reply{Ipc::I3::request(fd, to_underlying(Message::RunCommand), command, "Sway")};
	close(fd);
	if(!reply)
		return false;
	if(!glz::read<k_read_opts>(results, *reply) && ranges::all_of(results, &Sway::Raw::CommandResult::success))
		return true;
	Log::logger(Log::LogLevel::Warning, R"_(Sway: "{}" failed: {})_", command, *reply);
	return false;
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

template<predicate<const Sway::Raw::Node&> Predicate>
const Sway::Raw::Node* find_node(const Sway::Raw::Node& node, const Predicate& matches) {
	if(invoke(matches, node))
		return &node;
	for(const auto* children : {&node.nodes, &node.floating_nodes})
		for(const auto& child : *children)
			if(const auto* found{find_node(child, matches)})
				return found;
	return nullptr;
}

// What a window inherits from the nodes above it.
struct Place {
	int32_t workspace{};
	int8_t  monitor{-1};
	bool    is_floating{};
	bool    is_hidden{};
};

Sway::Raw::Rect get_content_rect(const Sway::Raw::Node& node) {
	const auto& [x, y, width, height]{node.window_rect};
	return {.x = node.rect.x + x, .y = node.rect.y + y, .width = width, .height = height};
}

// Children are visited last focused first, so a window's index is its focus order.
void add_windows(const Sway::Raw::Node& node, Place place, pmr::vector<Sway::Window>& out) {
	if(node.type == "output") {
		if(const auto it{ranges::find(monitors, node.name.value_or(""), &Sway::Monitor::name)}; it != monitors.end())
			place.monitor = it->id;
	} else if(node.type == "workspace") {
		if(!node.num || !is_tracked(*node.num))
			return;
		place.workspace = *node.num;
	} else if(node.type == "floating_con") {
		place.is_floating = true;
	}

	if(is_window(node)) {
		const auto [x, y, width, height]{get_content_rect(node)};
		out.push_back({
			.address     = static_cast<uint64_t>(node.id),
			.stable_id   = parse_hex(node.foreign_toplevel_identifier.value_or("")),
			.workspace   = place.workspace,
			.monitor     = place.monitor,
			.x           = x,
			.y           = y,
			.width       = to_u16(width),
			.height      = to_u16(height),
			.focus_order = to_u16(static_cast<int64_t>(out.size())),
			.is_floating = place.is_floating,
			.is_hidden   = place.is_hidden,
		});
		return;
	}

	vector<const Sway::Raw::Node*> children;
	children.reserve(node.nodes.size() + node.floating_nodes.size());
	for(const auto* list : {&node.nodes, &node.floating_nodes})
		for(const auto& child : *list)
			children.push_back(&child);
	ranges::stable_sort(children, {}, [&node](const auto* c) {
		return ranges::find(node.focus, c->id) - node.focus.begin();
	});

	const bool is_tabbed{node.layout == "tabbed" || node.layout == "stacked"};
	const auto shown_tab{ranges::find(children, "con", &Sway::Raw::Node::type)};
	for(auto it{children.begin()}; it != children.end(); ++it) {
		Place child{place};
		child.is_hidden = place.is_hidden || (is_tabbed && it != shown_tab && (*it)->type == "con");
		add_windows(**it, child, out);
	}
}

Update set_windows(const Sway::Raw::Node& tree) {
	pmr::vector<Sway::Window> new_windows{&windows_arena};
	add_windows(tree, {}, new_windows);
	if(new_windows == windows)
		return Update::None;
	windows = std::move(new_windows);
	Capture::retain();
	return Update::Windows;
}

bool read_tree(Sway::Raw::Node& out) {
	const int fd{connect_unix(socket_path, "Sway")};
	if(fd == -1)
		return false;
	const bool is_read{query(fd, Message::GetTree, out)};
	close(fd);
	return is_read;
}

Update refresh_windows() {
	Sway::Raw::Node tree;
	return read_tree(tree) ? set_windows(tree) : Update::None;
}

// Sway renders a captured window at its logical size, whatever the scale of its monitor.
double target_factor(uint64_t) {
	const float surface_scale{windows_options.surface ? windows_options.surface->get_scale() : 1.f};
	return min(1.0, static_cast<double>(windows_options.image_scale) * surface_scale);
}

bool is_window_alive(uint64_t address) {
	return ranges::contains(windows, address, &Sway::Window::address);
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
	const Update changed{
		commit(monitors, workspaces, active_workspace, std::move(new_monitors), new_workspaces, new_active) |
		set_focus(find_node(tree, &Sway::Raw::Node::focused))};
	return is_windows_active ? changed | set_windows(tree) : changed;
}

void on_refresh_timer() {
	refresh_timer = {};
	notify(listener, refresh());
}

void schedule_refresh() {
	if(!Timer::is_pending(refresh_timer))
		refresh_timer = Timer::push(k_refresh_delay, on_refresh_timer, 0.f);
}

// No event tells of a resize or a layout change.
void on_poll_timer() {
	poll_timer = Timer::push(windows_options.poll_interval, on_poll_timer, 0.f);
	const Update changed{refresh_windows()};
	Capture::sync_scale();
	notify(listener, changed);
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
		const auto header{Ipc::I3::parse_header(string_view{event_buffer}.substr(start, k_header_size), "Sway")};
		if(!header)
			return false;
		const auto [length, type]{*header};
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
	const auto reply{event_fd == -1 ? nullopt
									: Ipc::I3::request(event_fd,
										  to_underlying(Message::Subscribe),
										  R"(["workspace","window","output","shutdown"])",
										  "Sway")};
	if(!reply) {
		Log::logger(Log::LogLevel::Error, R"_(Sway: cannot subscribe to events, path="{}")_", socket_path);
		stop();
		return false;
	}
	if(reply->find("true") == string::npos) {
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
	Windows::stop();
	cancel_timer(refresh_timer);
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
		changed = Update::Active | Update::Workspaces | Update::Windows | Update::Images | Update::Focus;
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

namespace Sway::Windows {

bool start(const Options& options) {
	if(event_fd == -1) {
		Log::logger(Log::LogLevel::Error, "Sway: window manager is not started; call WmInfo::start() first");
		return false;
	}
	if(Wayland::get_display() == nullptr) {
		Log::logger(Log::LogLevel::Error, "Sway: Wayland is not initialized; call Wayland::init() first");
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
		 .notify_images   = [] { notify(listener, Update::Images); }});
	Capture::sync_scale();
	cancel_timer(poll_timer);
	poll_timer = Timer::push(windows_options.poll_interval, on_poll_timer, 0.f);
	if(!is_windows_active) {
		is_windows_active = true;
		static_cast<void>(refresh_windows());
		Log::logger(Log::LogLevel::Debug, "Sway: tracking {} windows", windows.size());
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
	const auto it{ranges::find(windows, address, &Window::address)};
	return it != windows.end() && it->stable_id != 0 && Capture::watch(address, it->stable_id);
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

bool focus(uint64_t address) {
	return is_windows_active && run_command(format("[con_id={}] focus", address));
}

// workspace_auto_back_and_forth would turn a switch to the active workspace into one to the previous.
bool focus_workspace(int32_t id) {
	return is_windows_active && run_command(format("workspace --no-auto-back-and-forth number {}", id));
}

bool close(uint64_t address) {
	return is_windows_active && run_command(format("[con_id={}] kill", address));
}

bool move_to_workspace(uint64_t address, int32_t id) {
	if(!is_windows_active ||
		!run_command(format("[con_id={}] move --no-auto-back-and-forth container to workspace number {}", address, id)))
		return false;
	notify(listener, refresh_windows());
	return true;
}

bool move_to(uint64_t address, int32_t x, int32_t y) {
	const auto window{ranges::find(windows, address, &Window::address)};
	Raw::Node  tree;
	if(window == windows.end() || !read_tree(tree))
		return false;

	// Only the outermost floating container can be moved; the window may be nested in it.
	const auto  is_target{[address](const Raw::Node& n) { return static_cast<uint64_t>(n.id) == address; }};
	const auto* node{find_node(tree, is_target)};
	const auto* container{
		find_node(tree, [&](const Raw::Node& n) { return n.type == "floating_con" && find_node(n, is_target); })};
	if(!node || !container)
		return false;

	const auto content{get_content_rect(*node)};
	string     command{format("[con_id={}] move absolute position {} px {} px",
		container->id,
		container->rect.x + x - content.x,
		container->rect.y - container->deco_rect.height + y - content.y)};
	// Sway takes a window it positions to the visible workspace; one command list hides the detour.
	if(!ranges::contains(monitors, window->workspace, &Monitor::active_workspace))
		command += format(", move --no-auto-back-and-forth container to workspace number {}", window->workspace);
	if(!run_command(command))
		return false;
	notify(listener, refresh_windows());
	return true;
}

}
