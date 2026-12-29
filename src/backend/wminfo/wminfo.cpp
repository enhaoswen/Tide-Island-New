#include "backend/wminfo/wminfo.hpp"

#include <algorithm>
#include <array>
#include <span>
#include <string_view>
#include <utility>

#include "backend/wayland.hpp"
#include "backend/wminfo/detail.hpp"
#include "backend/wminfo/detect.hpp"
#include "backend/wminfo/ext_workspace.hpp"
#include "backend/wminfo/hyprland.hpp"
#ifdef TIDE_HAS_KWIN
#include "backend/wminfo/kwin.hpp"
#endif
#include "backend/wminfo/niri.hpp"
#include "backend/wminfo/sway.hpp"
#include "utils/log.hpp"

using namespace std;

namespace WmInfo {

namespace {

// The Windows layer; only backends that can list and capture windows have one.
struct WindowsBackend {
	bool (*start)(const Windows::Options&);
	void (*stop)();
	bool (*is_active)();
	span<const Window> (*get_windows)();
	bool (*watch)(uint64_t);
	void (*unwatch)(uint64_t);
	void (*unwatch_all)();
	const Image* (*get_image)(uint64_t);
	bool (*focus)(uint64_t);
	bool (*focus_workspace)(int32_t);
	bool (*close)(uint64_t);
	bool (*move_to_workspace)(uint64_t, int32_t);
	bool (*move_to)(uint64_t, int32_t, int32_t);
};

struct Backend {
	string_view name;
	bool (*start)();
	void (*stop)();
	bool (*is_active)();
	int (*get_fd)();
	void (*process)();
	void (*set_listener)(void (*)(Update));
	span<const Monitor> (*get_monitors)();
	const array<Workspace, k_workspace_count>& (*get_workspaces)();
	int32_t (*get_active_workspace)();
	int32_t (*get_workspace_limit)(){}; // absent where the compositor creates workspaces as needed
	bool (*has_window_counts)();
	bool (*has_focused_window)();
	FocusedWindow (*get_focused_window)();
	const WindowsBackend* windows;
};

constexpr WindowsBackend k_hyprland_windows{
	.start             = Hyprland::Windows::start,
	.stop              = Hyprland::Windows::stop,
	.is_active         = Hyprland::Windows::is_active,
	.get_windows       = Hyprland::Windows::get_windows,
	.watch             = Hyprland::Windows::watch,
	.unwatch           = Hyprland::Windows::unwatch,
	.unwatch_all       = Hyprland::Windows::unwatch_all,
	.get_image         = Hyprland::Windows::get_image,
	.focus             = Hyprland::Windows::focus,
	.focus_workspace   = Hyprland::Windows::focus_workspace,
	.close             = Hyprland::Windows::close,
	.move_to_workspace = Hyprland::Windows::move_to_workspace,
	.move_to           = Hyprland::Windows::move_to,
};

constexpr Backend k_hyprland{
	.name                 = "Hyprland",
	.start                = Hyprland::start,
	.stop                 = Hyprland::stop,
	.is_active            = Hyprland::is_active,
	.get_fd               = Hyprland::get_fd,
	.process              = Hyprland::process,
	.set_listener         = Hyprland::set_listener,
	.get_monitors         = Hyprland::get_monitors,
	.get_workspaces       = Hyprland::get_workspaces,
	.get_active_workspace = Hyprland::get_active_workspace,
	.has_window_counts    = [] { return true; },
	.has_focused_window   = [] { return true; },
	.get_focused_window   = Hyprland::get_focused_window,
	.windows              = &k_hyprland_windows,
};

constexpr Backend k_niri{
	.name                 = "niri",
	.start                = Niri::start,
	.stop                 = Niri::stop,
	.is_active            = Niri::is_active,
	.get_fd               = Niri::get_fd,
	.process              = Niri::process,
	.set_listener         = Niri::set_listener,
	.get_monitors         = Niri::get_monitors,
	.get_workspaces       = Niri::get_workspaces,
	.get_active_workspace = Niri::get_active_workspace,
	.has_window_counts    = [] { return true; },
	.has_focused_window   = [] { return true; },
	.get_focused_window   = Niri::get_focused_window,
	.windows              = nullptr,
};

constexpr WindowsBackend k_sway_windows{
	.start             = Sway::Windows::start,
	.stop              = Sway::Windows::stop,
	.is_active         = Sway::Windows::is_active,
	.get_windows       = Sway::Windows::get_windows,
	.watch             = Sway::Windows::watch,
	.unwatch           = Sway::Windows::unwatch,
	.unwatch_all       = Sway::Windows::unwatch_all,
	.get_image         = Sway::Windows::get_image,
	.focus             = Sway::Windows::focus,
	.focus_workspace   = Sway::Windows::focus_workspace,
	.close             = Sway::Windows::close,
	.move_to_workspace = Sway::Windows::move_to_workspace,
	.move_to           = Sway::Windows::move_to,
};

constexpr Backend k_sway{
	.name                 = "Sway",
	.start                = Sway::start,
	.stop                 = Sway::stop,
	.is_active            = Sway::is_active,
	.get_fd               = Sway::get_fd,
	.process              = Sway::process,
	.set_listener         = Sway::set_listener,
	.get_monitors         = Sway::get_monitors,
	.get_workspaces       = Sway::get_workspaces,
	.get_active_workspace = Sway::get_active_workspace,
	.has_window_counts    = [] { return true; },
	.has_focused_window   = [] { return true; },
	.get_focused_window   = Sway::get_focused_window,
	.windows              = &k_sway_windows,
};

#ifdef TIDE_HAS_KWIN
constexpr WindowsBackend k_kwin_windows{
	.start             = KWin::Windows::start,
	.stop              = KWin::Windows::stop,
	.is_active         = KWin::Windows::is_active,
	.get_windows       = KWin::Windows::get_windows,
	.watch             = KWin::Windows::watch,
	.unwatch           = KWin::Windows::unwatch,
	.unwatch_all       = KWin::Windows::unwatch_all,
	.get_image         = KWin::Windows::get_image,
	.focus             = KWin::Windows::focus,
	.focus_workspace   = KWin::Windows::focus_workspace,
	.close             = KWin::Windows::close,
	.move_to_workspace = KWin::Windows::move_to_workspace,
	.move_to           = KWin::Windows::move_to,
};

constexpr Backend k_kwin{
	.name                 = "KWin",
	.start                = KWin::start,
	.stop                 = KWin::stop,
	.is_active            = KWin::is_active,
	.get_fd               = KWin::get_fd,
	.process              = KWin::process,
	.set_listener         = KWin::set_listener,
	.get_monitors         = KWin::get_monitors,
	.get_workspaces       = KWin::get_workspaces,
	.get_active_workspace = KWin::get_active_workspace,
	.get_workspace_limit  = KWin::get_workspace_limit,
	.has_window_counts    = KWin::has_window_counts,
	.has_focused_window   = KWin::has_focused_window,
	.get_focused_window   = KWin::get_focused_window,
	.windows              = &k_kwin_windows,
};
#endif

constexpr Backend k_ext_workspace{
	.name                 = "ext-workspace-v1",
	.start                = ExtWorkspace::start,
	.stop                 = ExtWorkspace::stop,
	.is_active            = ExtWorkspace::is_active,
	.get_fd               = ExtWorkspace::get_fd,
	.process              = ExtWorkspace::process,
	.set_listener         = ExtWorkspace::set_listener,
	.get_monitors         = ExtWorkspace::get_monitors,
	.get_workspaces       = ExtWorkspace::get_workspaces,
	.get_active_workspace = ExtWorkspace::get_active_workspace,
	.has_window_counts    = [] { return false; },
	.has_focused_window   = [] { return false; },
	.get_focused_window   = [] { return FocusedWindow{}; },
	.windows              = nullptr,
};

constexpr auto k_absent_workspaces{Detail::absent_workspaces()};

struct ClientState {
	bool is_started{};
	void (*listener)(Update){};
};

const Backend*        backend{};
array<ClientState, 2> clients{}; // index is the Client

ClientState& state_of(Client client) {
	return clients[to_underlying(client)];
}

void notify_clients(Update changed) {
	for(const ClientState& c : clients)
		Detail::notify(c.listener, changed);
}

void stop_backend() {
	if(backend)
		backend->stop();
	backend = nullptr;
}

// Backends to try in order. The compositor's own IPC comes first since it knows window counts; the generic
// protocol is the fallback for everything else.
span<const Backend* const> get_candidates(Compositor compositor) {
	static constexpr array k_hyprland_first{&k_hyprland, &k_ext_workspace};
	static constexpr array k_niri_first{&k_niri, &k_ext_workspace};
	static constexpr array k_sway_first{&k_sway, &k_ext_workspace};
	static constexpr array k_generic{&k_ext_workspace};
#ifdef TIDE_HAS_KWIN
	static constexpr array k_kwin_first{&k_kwin, &k_ext_workspace};
	static constexpr array k_any{&k_hyprland, &k_niri, &k_sway, &k_kwin, &k_ext_workspace};
#else
	static constexpr array k_kwin_first{&k_ext_workspace};
	static constexpr array k_any{&k_hyprland, &k_niri, &k_sway, &k_ext_workspace};
#endif
	switch(compositor) {
		case Compositor::Hyprland:
			return k_hyprland_first;
		case Compositor::Niri:
			return k_niri_first;
		case Compositor::Sway:
			return k_sway_first;
		case Compositor::KWin:
			return k_kwin_first;
		case Compositor::Unknown:
			return k_any;
		default:
			return k_generic;
	}
}

// The compositor cannot change under a running island, so it is detected once.
const Detection& get_detection() {
	static const Detection detection{[] {
		const Detection d{detect_compositor()};
		Log::logger(Log::LogLevel::Debug,
			"WmInfo: detected compositor {} by {}",
			get_name(d.compositor),
			get_name(d.source));
		return d;
	}(),};
	return detection;
}

}

void start(Client client) {
	if(backend) {
		if(backend->start())
			state_of(client).is_started = true;
		return;
	}

	const Compositor compositor{get_detection().compositor};
	for(const Backend* b : get_candidates(compositor)) {
		if(b->start()) {
			backend = b;
			backend->set_listener(notify_clients);
			state_of(client).is_started = true;
			Log::logger(Log::LogLevel::Debug, "WmInfo: using the {} backend", b->name);
			return;
		}
	}
	Log::logger(Log::LogLevel::Error, "WmInfo: no supported interface found for compositor {}", get_name(compositor));
}

void stop(Client client) {
	state_of(client).is_started = false;
	if(ranges::none_of(clients, &ClientState::is_started))
		stop_backend();
}

void shutdown() {
	clients = {};
	stop_backend();
}

bool is_active() {
	return backend && backend->is_active();
}

int get_fd() {
	return backend ? backend->get_fd() : -1;
}

void process() {
	if(backend)
		backend->process();
}

void set_listener(Client client, void (*listener)(Update)) {
	state_of(client).listener = listener;
}

span<const Monitor> get_monitors() {
	return backend ? backend->get_monitors() : span<const Monitor>{};
}

uint32_t get_focused_output() {
	const auto monitors{get_monitors()};
	const auto focused{ranges::find_if(monitors, &Monitor::is_focused)};
	if(focused == monitors.end() || focused->name.empty())
		return 0;
	const auto outputs{Wayland::get_outputs()};
	const auto output{ranges::find(outputs, focused->name, &Wayland::Output::name)};
	return output != outputs.end() ? output->id : 0;
}

const array<Workspace, k_workspace_count>& get_workspaces() {
	return backend ? backend->get_workspaces() : k_absent_workspaces;
}

int32_t get_active_workspace() {
	return backend ? backend->get_active_workspace() : 0;
}

int32_t get_workspace_limit() {
	return backend && backend->get_workspace_limit ? backend->get_workspace_limit() : k_workspace_count;
}

bool has_window_counts() {
	return backend && backend->has_window_counts();
}

bool has_focused_window() {
	return backend && backend->has_focused_window();
}

FocusedWindow get_focused_window() {
	return backend ? backend->get_focused_window() : FocusedWindow{};
}

namespace Windows {

namespace {

const WindowsBackend* get_windows_backend() {
	return backend ? backend->windows : nullptr;
}

}

void start(const Options& options) {
	if(const auto* w{get_windows_backend()}) {
		w->start(options);
		return;
	}
	if(backend)
		Log::logger(Log::LogLevel::Error, "WmInfo: window tracking is not supported by the {} backend", backend->name);
	else
		Log::logger(Log::LogLevel::Error, "WmInfo: no window manager is active; call WmInfo::start() first");
}

void stop() {
	if(const auto* w{get_windows_backend()})
		w->stop();
}

bool is_active() {
	const auto* w{get_windows_backend()};
	return w && w->is_active();
}

span<const Window> get_windows() {
	const auto* w{get_windows_backend()};
	return w ? w->get_windows() : span<const Window>{};
}

bool watch(uint64_t address) {
	const auto* w{get_windows_backend()};
	return w && w->watch(address);
}

void unwatch(uint64_t address) {
	if(const auto* w{get_windows_backend()})
		w->unwatch(address);
}

void unwatch_all() {
	if(const auto* w{get_windows_backend()})
		w->unwatch_all();
}

const Image* get_image(uint64_t address) {
	const auto* w{get_windows_backend()};
	return w ? w->get_image(address) : nullptr;
}

bool focus(uint64_t address) {
	const auto* w{get_windows_backend()};
	return w && w->focus(address);
}

bool focus_workspace(int32_t id) {
	const auto* w{get_windows_backend()};
	return w && w->focus_workspace(id);
}

bool close(uint64_t address) {
	const auto* w{get_windows_backend()};
	return w && w->close(address);
}

bool move_to_workspace(uint64_t address, int32_t id) {
	const auto* w{get_windows_backend()};
	return w && w->move_to_workspace(address, id);
}

bool move_to(uint64_t address, int32_t x, int32_t y) {
	const auto* w{get_windows_backend()};
	return w && w->move_to(address, x, y);
}

}

}
