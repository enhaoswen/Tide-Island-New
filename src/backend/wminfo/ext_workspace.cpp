#include "backend/wminfo/ext_workspace.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <memory_resource>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <wayland-client.h>

#include "backend/wminfo/detail.hpp"
#include "ext-workspace-v1-client-protocol.h"
#include "utils/log.hpp"
#include "utils/page_resource.hpp"
#include "xdg-output-unstable-v1-client-protocol.h"

using namespace std;

namespace {

using ExtWorkspace::Update;
using namespace WmInfo::Detail;

using GroupHandle     = ext_workspace_group_handle_v1;
using WorkspaceHandle = ext_workspace_handle_v1;

struct Output {
	wl_output*      proxy{};
	uint32_t        global{};
	zxdg_output_v1* xdg{};
	string          name;
	int32_t         x{};
	int32_t         y{};
	int32_t         logical_width{}; // 0 until xdg-output reports it
	int32_t         logical_height{};
	int32_t         mode_width{};
	int32_t         mode_height{};
	int32_t         scale{1};
	int32_t         transform{};
};

struct Group {
	GroupHandle* proxy{};
	wl_output*   output{}; // the first output it covers
};

struct Space {
	WorkspaceHandle*   proxy{};
	GroupHandle*       group{};
	array<uint32_t, 2> coordinates{};
	uint8_t            coordinate_count{};
	uint32_t           state{};
	uint32_t           serial{}; // announcement order, the fallback when there are no coordinates
	bool               was_active{};
};

constexpr uint32_t k_output_version{4};
constexpr uint32_t k_xdg_output_version{3};

PageResource arena;

wl_display*               display{};
wl_registry*              registry{};
ext_workspace_manager_v1* manager{};
zxdg_output_manager_v1*   xdg_manager{};

pmr::vector<Output> outputs{&arena};
pmr::vector<Group>  groups{&arena};
pmr::vector<Space>  spaces{&arena};
uint32_t            next_serial{};
GroupHandle*        focused_group{};
bool                is_dirty{};
bool                is_finished{};

Monitors   monitors{&arena};
Workspaces workspaces{absent_workspaces()};
int32_t    active_workspace{};

void (*listener)(Update){};

constexpr bool is_active_state(uint32_t state) {
	return (state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) != 0;
}

Output* find_output(wl_output* proxy) {
	const auto it{ranges::find(outputs, proxy, &Output::proxy)};
	return it == outputs.end() ? nullptr : &*it;
}

Output* find_output(zxdg_output_v1* xdg) {
	const auto it{ranges::find(outputs, xdg, &Output::xdg)};
	return it == outputs.end() ? nullptr : &*it;
}

Group* find_group(GroupHandle* proxy) {
	const auto it{ranges::find(groups, proxy, &Group::proxy)};
	return it == groups.end() ? nullptr : &*it;
}

Space* find_space(WorkspaceHandle* proxy) {
	const auto it{ranges::find(spaces, proxy, &Space::proxy)};
	return it == spaces.end() ? nullptr : &*it;
}

void destroy_output(Output& o) {
	if(o.xdg)
		zxdg_output_v1_destroy(o.xdg);
	if(wl_output_get_version(o.proxy) >= WL_OUTPUT_RELEASE_SINCE_VERSION)
		wl_output_release(o.proxy);
	else
		wl_output_destroy(o.proxy);
}

// Visible workspaces of a group in on-screen order: by coordinates, then by announcement.
pmr::vector<const Space*> ordered(GroupHandle* group) {
	pmr::vector<const Space*> out{&arena};
	for(const auto& s : spaces)
		if(s.group == group && (s.state & EXT_WORKSPACE_HANDLE_V1_STATE_HIDDEN) == 0)
			out.push_back(&s);
	ranges::sort(out, {}, [](const Space* s) {
		return tuple{s->coordinate_count == 0, s->coordinates[0], s->coordinates[1], s->serial};
	});
	return out;
}

int32_t active_position(GroupHandle* group) {
	const auto list{ordered(group)};
	const auto it{ranges::find_if(list, [](const Space* s) { return is_active_state(s->state); })};
	return it == list.end() ? 0 : static_cast<int32_t>(it - list.begin() + 1);
}

Update rebuild() {
	// No focus in the protocol: the group whose workspace was activated last holds it.
	for(auto& s : spaces) {
		const bool is_now_active{is_active_state(s.state)};
		if(is_now_active && !s.was_active)
			focused_group = s.group;
		s.was_active = is_now_active;
	}
	if(!find_group(focused_group)) {
		const auto any{ranges::find_if(spaces, [](const Space& s) { return is_active_state(s.state) && s.group; })};
		focused_group = any == spaces.end() ? nullptr : any->group;
	}
	const Group*     focused{find_group(focused_group)};
	const wl_output* focused_output{focused ? focused->output : nullptr};

	Monitors new_monitors{&arena};
	new_monitors.reserve(outputs.size());
	int8_t focused_monitor{-1};
	for(size_t i{}; i < outputs.size(); ++i) {
		const auto& o{outputs[i]};
		const auto  id{static_cast<int8_t>(min<size_t>(i, INT8_MAX))};
		const auto  group{ranges::find(groups, o.proxy, &Group::output)};
		if(o.proxy == focused_output)
			focused_monitor = id;

		int32_t width{o.logical_width};
		int32_t height{o.logical_height};
		if(width <= 0 || height <= 0) {
			const int32_t scale{max(o.scale, 1)};
			const bool    is_rotated{o.transform % 2 != 0};
			width  = (is_rotated ? o.mode_height : o.mode_width) / scale;
			height = (is_rotated ? o.mode_width : o.mode_height) / scale;
		}
		new_monitors.push_back({
			.id       = id,
			.x        = o.x,
			.y        = o.y,
			.width    = to_u16(width),
			.height   = to_u16(height),
			.scale    = o.logical_width > 0 && o.mode_width > 0 ? static_cast<float>(max(o.mode_width, o.mode_height)) /
					static_cast<float>(max(o.logical_width, o.logical_height))
															 : static_cast<float>(max(o.scale, 1)),
			.reserved = {},
			.active_workspace = group == groups.end() ? 0 : active_position(group->proxy),
			.is_focused       = o.proxy == focused_output,
			.name             = o.name,
		});
	}

	auto       new_workspaces{absent_workspaces()};
	int32_t    new_active{};
	const auto list{ordered(focused_group)};
	for(size_t i{}; i < list.size() && is_tracked(static_cast<int64_t>(i) + 1); ++i) {
		const auto number{static_cast<int32_t>(i + 1)};
		new_workspaces[i] = {.id = number, .monitor = focused_monitor, .window_count = 0, .is_present = true};
		if(is_active_state(list[i]->state))
			new_active = number;
	}
	return commit(monitors, workspaces, active_workspace, std::move(new_monitors), new_workspaces, new_active);
}

// ext_workspace_handle_v1

void on_space_id(void* /*data*/, WorkspaceHandle* /*workspace*/, const char* /*id*/) {
}

void on_space_name(void* /*data*/, WorkspaceHandle* /*workspace*/, const char* /*name*/) {
}

void on_space_coordinates(void* /*data*/, WorkspaceHandle* proxy, wl_array* coordinates) {
	if(Space * s{find_space(proxy)}) {
		const size_t count{min(coordinates->size / sizeof(uint32_t), s->coordinates.size())};
		memcpy(s->coordinates.data(), coordinates->data, count * sizeof(uint32_t));
		s->coordinate_count = static_cast<uint8_t>(count);
	}
}

void on_space_state(void* /*data*/, WorkspaceHandle* proxy, uint32_t state) {
	if(Space * s{find_space(proxy)})
		s->state = state;
}

void on_space_capabilities(void* /*data*/, WorkspaceHandle* /*workspace*/, uint32_t /*capabilities*/) {
}

void on_space_removed(void* /*data*/, WorkspaceHandle* proxy) {
	ext_workspace_handle_v1_destroy(proxy);
	erase_if(spaces, [proxy](const Space& s) { return s.proxy == proxy; });
}

constexpr ext_workspace_handle_v1_listener k_space_listener{
	.id           = on_space_id,
	.name         = on_space_name,
	.coordinates  = on_space_coordinates,
	.state        = on_space_state,
	.capabilities = on_space_capabilities,
	.removed      = on_space_removed,
};

// ext_workspace_group_handle_v1

void on_group_capabilities(void* /*data*/, GroupHandle* /*group*/, uint32_t /*capabilities*/) {
}

void on_group_output_enter(void* /*data*/, GroupHandle* proxy, wl_output* output) {
	if(Group* g{find_group(proxy)}; g && !g->output)
		g->output = output;
}

void on_group_output_leave(void* /*data*/, GroupHandle* proxy, wl_output* output) {
	if(Group* g{find_group(proxy)}; g && g->output == output)
		g->output = nullptr;
}

void on_group_workspace_enter(void* /*data*/, GroupHandle* proxy, WorkspaceHandle* workspace) {
	if(Space * s{find_space(workspace)})
		s->group = proxy;
}

void on_group_workspace_leave(void* /*data*/, GroupHandle* proxy, WorkspaceHandle* workspace) {
	if(Space* s{find_space(workspace)}; s && s->group == proxy)
		s->group = nullptr;
}

void on_group_removed(void* /*data*/, GroupHandle* proxy) {
	for(auto& s : spaces)
		if(s.group == proxy)
			s.group = nullptr;
	ext_workspace_group_handle_v1_destroy(proxy);
	erase_if(groups, [proxy](const Group& g) { return g.proxy == proxy; });
}

constexpr ext_workspace_group_handle_v1_listener k_group_listener{
	.capabilities    = on_group_capabilities,
	.output_enter    = on_group_output_enter,
	.output_leave    = on_group_output_leave,
	.workspace_enter = on_group_workspace_enter,
	.workspace_leave = on_group_workspace_leave,
	.removed         = on_group_removed,
};

// ext_workspace_manager_v1

void on_manager_group(void* /*data*/, ext_workspace_manager_v1* /*manager*/, GroupHandle* proxy) {
	ext_workspace_group_handle_v1_add_listener(proxy, &k_group_listener, nullptr);
	groups.push_back({.proxy = proxy, .output = nullptr});
}

void on_manager_workspace(void* /*data*/, ext_workspace_manager_v1* /*manager*/, WorkspaceHandle* proxy) {
	ext_workspace_handle_v1_add_listener(proxy, &k_space_listener, nullptr);
	Space& s{spaces.emplace_back()};
	s.proxy  = proxy;
	s.serial = next_serial++;
}

void on_manager_done(void* /*data*/, ext_workspace_manager_v1* /*manager*/) {
	is_dirty = true;
}

void on_manager_finished(void* /*data*/, ext_workspace_manager_v1* /*manager*/) {
	is_finished = true;
}

constexpr ext_workspace_manager_v1_listener k_manager_listener{
	.workspace_group = on_manager_group,
	.workspace       = on_manager_workspace,
	.done            = on_manager_done,
	.finished        = on_manager_finished,
};

// wl_output and zxdg_output_v1

void on_output_geometry(void* /*data*/,
	wl_output* proxy,
	int32_t    x,
	int32_t    y,
	int32_t /*physical_width*/,
	int32_t /*physical_height*/,
	int32_t /*subpixel*/,
	const char* /*make*/,
	const char* /*model*/,
	int32_t transform) {
	if(Output * o{find_output(proxy)}) {
		if(!o->xdg)
			o->x = x, o->y = y;
		o->transform = transform;
	}
}

void on_output_mode(void* /*data*/,
	wl_output* proxy,
	uint32_t   flags,
	int32_t    width,
	int32_t    height,
	int32_t /*refresh*/) {
	if(Output* o{find_output(proxy)}; o && (flags & WL_OUTPUT_MODE_CURRENT) != 0) {
		o->mode_width  = width;
		o->mode_height = height;
	}
}

void on_output_done(void* /*data*/, wl_output* /*output*/) {
	is_dirty = true;
}

void on_output_scale(void* /*data*/, wl_output* proxy, int32_t factor) {
	if(Output * o{find_output(proxy)})
		o->scale = factor;
}

void on_output_name(void* /*data*/, wl_output* proxy, const char* name) {
	if(Output * o{find_output(proxy)})
		o->name = name;
}

void on_output_description(void* /*data*/, wl_output* /*output*/, const char* /*description*/) {
}

constexpr wl_output_listener k_output_listener{
	.geometry    = on_output_geometry,
	.mode        = on_output_mode,
	.done        = on_output_done,
	.scale       = on_output_scale,
	.name        = on_output_name,
	.description = on_output_description,
};

void on_xdg_position(void* /*data*/, zxdg_output_v1* xdg, int32_t x, int32_t y) {
	if(Output * o{find_output(xdg)})
		o->x = x, o->y = y;
}

void on_xdg_size(void* /*data*/, zxdg_output_v1* xdg, int32_t width, int32_t height) {
	if(Output * o{find_output(xdg)}) {
		o->logical_width  = width;
		o->logical_height = height;
	}
}

void on_xdg_done(void* /*data*/, zxdg_output_v1* /*xdg*/) {
	is_dirty = true;
}

void on_xdg_name(void* /*data*/, zxdg_output_v1* /*xdg*/, const char* /*name*/) {
}

void on_xdg_description(void* /*data*/, zxdg_output_v1* /*xdg*/, const char* /*description*/) {
}

constexpr zxdg_output_v1_listener k_xdg_listener{
	.logical_position = on_xdg_position,
	.logical_size     = on_xdg_size,
	.done             = on_xdg_done,
	.name             = on_xdg_name,
	.description      = on_xdg_description,
};

void watch_logical(Output& o) {
	if(!xdg_manager || o.xdg)
		return;
	o.xdg = zxdg_output_manager_v1_get_xdg_output(xdg_manager, o.proxy);
	zxdg_output_v1_add_listener(o.xdg, &k_xdg_listener, nullptr);
}

// wl_registry

void on_global(void* /*data*/, wl_registry* reg, uint32_t name, const char* interface, uint32_t version) {
	const string_view iface{interface};
	if(iface == ext_workspace_manager_v1_interface.name && !manager) {
		manager =
			static_cast<ext_workspace_manager_v1*>(wl_registry_bind(reg, name, &ext_workspace_manager_v1_interface, 1));
		ext_workspace_manager_v1_add_listener(manager, &k_manager_listener, nullptr);
	} else if(iface == wl_output_interface.name) {
		auto* proxy{
			static_cast<wl_output*>(wl_registry_bind(reg, name, &wl_output_interface, min(version, k_output_version)))};
		wl_output_add_listener(proxy, &k_output_listener, nullptr);
		Output& o{outputs.emplace_back()};
		o.proxy  = proxy;
		o.global = name;
		watch_logical(o);
	} else if(iface == zxdg_output_manager_v1_interface.name && !xdg_manager) {
		xdg_manager = static_cast<zxdg_output_manager_v1*>(
			wl_registry_bind(reg, name, &zxdg_output_manager_v1_interface, min(version, k_xdg_output_version)));
		for(auto& o : outputs)
			watch_logical(o);
	}
}

void on_global_remove(void* /*data*/, wl_registry* /*registry*/, uint32_t name) {
	const auto it{ranges::find(outputs, name, &Output::global)};
	if(it == outputs.end())
		return;
	for(auto& g : groups)
		if(g.output == it->proxy)
			g.output = nullptr;
	destroy_output(*it);
	outputs.erase(it);
	is_dirty = true;
}

constexpr wl_registry_listener k_registry_listener{
	.global        = on_global,
	.global_remove = on_global_remove,
};

bool fail(string_view what) {
	Log::logger(Log::LogLevel::Warning, "ExtWorkspace: {}: {}", what, strerror(errno));
	return false;
}

// Reads what the socket has and runs the callbacks; returns false once the connection is unusable.
bool dispatch() {
	while(wl_display_prepare_read(display) != 0)
		if(wl_display_dispatch_pending(display) < 0)
			return fail("dispatch failed");
	if(wl_display_read_events(display) < 0)
		return fail("read failed");
	if(wl_display_dispatch_pending(display) < 0)
		return fail("dispatch failed");
	if(wl_display_flush(display) < 0 && errno != EAGAIN)
		return fail("flush failed");
	return !is_finished;
}

}

namespace ExtWorkspace {

bool start() {
	if(display)
		return true;

	display = wl_display_connect(nullptr);
	if(!display) {
		Log::logger(Log::LogLevel::Warning, "ExtWorkspace: cannot connect to the Wayland display");
		return false;
	}
	registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &k_registry_listener, nullptr);

	// The first roundtrip binds the globals; the second brings their initial state, ending with done.
	if(wl_display_roundtrip(display) < 0) {
		fail("roundtrip failed");
		stop();
		return false;
	}
	if(!manager) {
		Log::logger(Log::LogLevel::Warning, "ExtWorkspace: the compositor does not offer ext-workspace-v1");
		stop();
		return false;
	}
	if(wl_display_roundtrip(display) < 0) {
		fail("roundtrip failed");
		stop();
		return false;
	}

	is_dirty = false;
	static_cast<void>(rebuild());
	Log::logger(Log::LogLevel::Debug,
		"ExtWorkspace: started, {} groups, {} workspaces, active workspace {}",
		groups.size(),
		spaces.size(),
		active_workspace);
	return true;
}

void stop() {
	for(const auto& s : spaces)
		ext_workspace_handle_v1_destroy(s.proxy);
	for(const auto& g : groups)
		ext_workspace_group_handle_v1_destroy(g.proxy);
	for(auto& o : outputs)
		destroy_output(o);
	if(manager)
		ext_workspace_manager_v1_destroy(manager);
	if(xdg_manager)
		zxdg_output_manager_v1_destroy(xdg_manager);
	if(registry)
		wl_registry_destroy(registry);
	if(display)
		wl_display_disconnect(display);
	display     = nullptr;
	registry    = nullptr;
	manager     = nullptr;
	xdg_manager = nullptr;

	release(outputs);
	release(groups);
	release(spaces);
	release(monitors);
	arena.release();
	next_serial      = 0;
	focused_group    = nullptr;
	is_dirty         = false;
	is_finished      = false;
	workspaces       = absent_workspaces();
	active_workspace = 0;
	trim_heap();
}

bool is_active() {
	return display != nullptr;
}

int get_fd() {
	return display ? wl_display_get_fd(display) : -1;
}

void process() {
	if(!display)
		return;
	if(!dispatch()) {
		stop();
		notify(listener, Update::Active | Update::Workspaces);
		return;
	}
	if(is_dirty) {
		is_dirty = false;
		notify(listener, rebuild());
	}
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
