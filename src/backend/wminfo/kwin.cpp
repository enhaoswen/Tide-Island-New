#include "backend/wminfo/kwin.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <glaze/json/read.hpp>
#include <systemd/sd-bus.h>
#include <unistd.h>

#include "backend/dbus.hpp"
#include "backend/wayland.hpp"
#include "backend/wminfo/detail.hpp"
#include "backend/wminfo/kwin_capture.hpp"
#include "utils/log.hpp"
#include "utils/page_resource.hpp"

using namespace std;
using namespace std::chrono;

namespace {

using KWin::Update;
using namespace WmInfo::Detail;

constexpr const char* k_service{"org.kde.KWin"};
constexpr const char* k_desktops_path{"/VirtualDesktopManager"};
constexpr const char* k_desktops_iface{"org.kde.KWin.VirtualDesktopManager"};
constexpr const char* k_scripting_path{"/Scripting"};
constexpr const char* k_scripting_iface{"org.kde.kwin.Scripting"};
constexpr const char* k_script_iface{"org.kde.kwin.Script"};
constexpr const char* k_script_name{"tide-island-workspaces"};
constexpr const char* k_report_path{"/org/tide/Island/KWin"};
constexpr const char* k_report_iface{"org.tide.Island.KWin"};
constexpr uint64_t    k_call_timeout_us{1'000'000};
constexpr uint64_t    k_report_timeout_us{300'000};
constexpr const char* k_action_name{"tide-island-action"};

// The scripts run inside KWin 6; each starts with this. Skips panels, docks and windows of other activities.
constexpr string_view k_report_script{R"js(
function isListed(w) {
	const activity = workspace.currentActivity;
	return !w.deleted && w.normalWindow && !w.skipTaskbar && w.output
		&& (!activity || w.activities.length === 0 || w.activities.includes(activity));
}
// Undefined, and so left out, while a panel has the focus.
function focused() {
	const w = workspace.activeWindow;
	if (!w || w.desktopWindow)
		return {id: "", title: "", app_id: ""};
	return isListed(w) ? {
		id: String(w.internalId), title: w.caption, app_id: String(w.desktopFileName || w.resourceClass)
	} : undefined;
}
function report() {
	const screens = workspace.screens;
	// Since 6.7 every screen may show a desktop of its own.
	const shown = screen => String((workspace.currentDesktopForScreen
		? workspace.currentDesktopForScreen(screen) : workspace.currentDesktop).id);
	const listed = workspace.stackingOrder.filter(isListed);
	const desktopsOf = w => w.onAllDesktops ? [] : w.desktops.map(d => String(d.id));
	callDBus("{SERVICE}", "{PATH}", "{IFACE}", "Report", JSON.stringify({
		run: {RUN},
		desktops: workspace.desktops.map(d => ({
			id: String(d.id), window_count: listed.filter(w => desktopsOf(w).includes(String(d.id))).length
		})),
		current: String(workspace.currentDesktop.id),
		focused: focused(),
		screens: screens.map(s => {
			const g = s.geometry;
			const a = workspace.clientArea(KWin.MaximizeArea, s, workspace.currentDesktop);
			return {
				name: s.name, x: g.x, y: g.y, width: g.width, height: g.height, scale: s.devicePixelRatio,
				reserved: [a.x - g.x, a.y - g.y, g.x + g.width - a.x - a.width, g.y + g.height - a.y - a.height]
					.map(Math.round),
				desktop: shown(s), is_active: s === workspace.activeScreen
			};
		}),
		windows: !{WINDOWS} ? [] : listed.filter(w => !w.minimized).map(w => {
			const g = w.frameGeometry;
			const desktops = desktopsOf(w);
			const current = shown(w.output);
			return {
				id: String(w.internalId), screen: screens.indexOf(w.output),
				desktop: desktops.length === 0 || desktops.includes(current) ? current : desktops[0],
				x: Math.round(g.x), y: Math.round(g.y), width: Math.round(g.width), height: Math.round(g.height)
			};
		})
	}));
}
)js"};

// Stays loaded and reports every change, at most once per interval; a switch of desktops at once.
constexpr string_view k_watch_script{R"js(
const timer = new QTimer();
timer.singleShot = true;
timer.interval = 50;
timer.timeout.connect(report);
function schedule() {
	if (!timer.active)
		timer.start();
}
function watch(w) {
	const names = ["desktopsChanged", "skipTaskbarChanged", "activitiesChanged", "outputChanged"];
	for (const name of names.concat({WINDOWS} ? ["frameGeometryChanged", "minimizedChanged"] : []))
		w[name].connect(schedule);
	w.captionChanged.connect(() => { if (w.active) schedule(); });
}
workspace.windowList().forEach(watch);
workspace.windowAdded.connect(w => { watch(w); schedule(); });
for (const name of ["windowRemoved", "windowActivated", "desktopsChanged", "screensChanged",
	"virtualScreenGeometryChanged", "currentActivityChanged"])
	workspace[name].connect(schedule);
workspace.currentDesktopChanged.connect(report);
report();
)js"};

// Ids are UUIDs, with or without braces.
using Id = array<char, 48>;

sd_bus*      bus{};
sd_bus_slot* desktops_slot{};
sd_bus_slot* owner_slot{};
sd_bus_slot* object_slot{};
Id           kwin_owner{}; // unique bus name of KWin, the only caller allowed to report

PageResource arena;

array<Id, WmInfo::k_workspace_count> desktop_ids{}; // by position; empty when absent
bool                                 has_counts{};
uint32_t                             script_run{};   // number of the last script started
bool                                 has_reported{}; // that script did
bool                                 is_script_loaded{};
Monitors                             monitors{&arena};
Workspaces                           workspaces{absent_workspaces()};
int32_t                              active_workspace{};
Focus                                focus{&arena};
Id                                   focused_id{}; // the last window with the focus, apart from panels

bool                      is_windows_active{};
KWin::Windows::Options    windows_options{};
pmr::vector<KWin::Window> windows{&arena};
pmr::vector<Id>           window_ids{&arena}; // by index in windows

void (*listener)(Update){};

string_view view(const Id& id) {
	return {id.data(), strnlen(id.data(), id.size())};
}

void assign(Id& id, string_view s) {
	id = {};
	ranges::copy(s.substr(0, id.size() - 1), id.begin());
}

int log_error(string_view what, int r) {
	Log::logger(Log::LogLevel::Warning, "KWin: {} failed: {}", what, strerror(-r));
	return r;
}

// Calls a KWin method; logs and returns the negative errno on failure.
template<typename... Args>
int call(const char* path,
	const char*      iface,
	const char*      method,
	sd_bus_message** reply,
	const char*      types,
	Args... args) {
	sd_bus_error error{}; // SD_BUS_ERROR_NULL is a C compound literal
	const int    r{sd_bus_call_method(bus, k_service, path, iface, method, &error, reply, types, args...)};
	if(r < 0)
		Log::logger(Log::LogLevel::Warning,
			"KWin: {} failed: {}",
			method,
			error.message ? error.message : strerror(-r));
	sd_bus_error_free(&error);
	return r;
}

string get_script_path() {
	const char* runtime{getenv("XDG_RUNTIME_DIR")};
	return format("{}/tide-island-kwin.js", runtime && *runtime ? runtime : "/tmp");
}

// The state without the script: the desktops property, a(uss) of position, id and name in order, and the current
// desktop's id.
int read_desktops(KWin::Raw::Report& out) {
	out = {};
	out.focused.emplace();
	char* current{};
	int r{sd_bus_get_property_string(bus, k_service, k_desktops_path, k_desktops_iface, "current", nullptr, &current)};
	if(r < 0)
		return log_error("reading the current desktop", r);
	out.current = current;
	free(current);

	sd_bus_message* reply{};
	r = sd_bus_get_property(bus, k_service, k_desktops_path, k_desktops_iface, "desktops", nullptr, &reply, "a(uss)");
	if(r < 0)
		return log_error("reading the desktops", r);

	r = sd_bus_message_enter_container(reply, SD_BUS_TYPE_ARRAY, "(uss)");
	while(r >= 0) {
		uint32_t    position{};
		const char* id{};
		const char* name{};
		r = sd_bus_message_read(reply, "(uss)", &position, &id, &name);
		if(r <= 0)
			break;
		out.desktops.push_back({.id = id});
	}
	sd_bus_message_unref(reply);
	return r < 0 ? log_error("parsing the desktops", r) : 0;
}

// Returns the 1-based position, or 0 when absent.
int32_t number_of(const KWin::Raw::Report& report, string_view desktop) {
	const auto it{ranges::find(report.desktops, desktop, &KWin::Raw::Desktop::id)};
	return it == report.desktops.end() ? 0 : static_cast<int32_t>(it - report.desktops.begin()) + 1;
}

Workspaces build_workspaces(const KWin::Raw::Report& report) {
	auto out{absent_workspaces()};
	for(size_t i{}; i < min(out.size(), report.desktops.size()); ++i)
		out[i] = {
			.id           = static_cast<int32_t>(i + 1),
			.monitor      = -1,
			.window_count = to_u16(report.desktops[i].window_count),
			.is_present   = true,
		};
	return out;
}

Monitors build_monitors(const KWin::Raw::Report& report) {
	Monitors out{&arena};
	out.reserve(report.screens.size());
	for(const auto& s : report.screens) {
		array<uint16_t, 4> reserved{};
		ranges::transform(s.reserved, reserved.begin(), to_u16);
		out.push_back({
			.id               = static_cast<int8_t>(min<size_t>(out.size(), INT8_MAX)),
			.x                = s.x,
			.y                = s.y,
			.width            = to_u16(s.width),
			.height           = to_u16(s.height),
			.scale            = static_cast<float>(s.scale),
			.reserved         = reserved,
			.active_workspace = number_of(report, s.desktop),
			.is_focused       = s.is_active,
			.name             = s.name,
		});
	}
	return out;
}

uint64_t address_of(string_view id) {
	return hash<string_view>{}(id);
}

// KWin has no tiled layer, so every window counts as floating and only the stacking order tells which is on top.
Update set_windows(const KWin::Raw::Report& report) {
	pmr::vector<KWin::Window> new_windows{&arena};
	window_ids.clear();
	for(size_t i{}; i < report.windows.size(); ++i) {
		const auto& w{report.windows[i]};
		const auto  workspace{number_of(report, w.desktop)};
		if(workspace == 0)
			continue;
		new_windows.push_back({
			.address     = address_of(w.id),
			.workspace   = workspace,
			.monitor     = static_cast<int8_t>(clamp<int32_t>(w.screen, -1, INT8_MAX)),
			.x           = w.x,
			.y           = w.y,
			.width       = to_u16(w.width),
			.height      = to_u16(w.height),
			.focus_order = to_u16(static_cast<int64_t>(report.windows.size() - i - 1)),
			.is_floating = true,
		});
		assign(window_ids.emplace_back(), w.id);
	}
	if(new_windows == windows)
		return Update::None;
	windows = std::move(new_windows);
	return Update::Windows;
}

const char* find_id(uint64_t address) {
	const auto it{ranges::find(windows, address, &KWin::Window::address)};
	return it == windows.end() ? nullptr : window_ids[static_cast<size_t>(it - windows.begin())].data();
}

Update publish(const KWin::Raw::Report& report) {
	desktop_ids = {};
	for(size_t i{}; i < min(desktop_ids.size(), report.desktops.size()); ++i)
		assign(desktop_ids[i], report.desktops[i].id);
	Update changed{commit(monitors,
		workspaces,
		active_workspace,
		build_monitors(report),
		build_workspaces(report),
		number_of(report, report.current))};
	if(report.focused) {
		assign(focused_id, report.focused->id);
		changed = changed | focus.set(report.focused->title, report.focused->app_id);
	}
	return is_windows_active ? changed | set_windows(report) : changed;
}

bool write_script(const string& path, string_view body) {
	const char* unique{};
	if(const int r{sd_bus_get_unique_name(bus, &unique)}; r < 0) {
		log_error("reading the bus name", r);
		return false;
	}
	const string run{to_string(script_run)};
	string       text{k_report_script};
	text += body;
	for(const auto& [key, value] : {pair<string_view, string_view>{"{SERVICE}", unique},
			pair<string_view, string_view>{"{PATH}", k_report_path},
			pair<string_view, string_view>{"{IFACE}", k_report_iface},
			pair<string_view, string_view>{"{RUN}", run},
			pair<string_view, string_view>{"{WINDOWS}", is_windows_active ? "true" : "false"}})
		for(size_t at{}; (at = text.find(key, at)) != string::npos; at += value.size())
			text.replace(at, key.size(), value);

	const int fd{open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600)};
	if(fd == -1) {
		Log::logger(Log::LogLevel::Warning, R"_(KWin: cannot write the script: {}, path="{}")_", strerror(errno), path);
		return false;
	}
	const bool is_written{write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size())};
	close(fd);
	return is_written;
}

void read_owner() {
	kwin_owner = {};
	sd_bus_message* reply{};
	if(sd_bus_call_method(bus,
		   "org.freedesktop.DBus",
		   "/org/freedesktop/DBus",
		   "org.freedesktop.DBus",
		   "GetNameOwner",
		   nullptr,
		   &reply,
		   "s",
		   k_service) >= 0) {
		const char* owner{};
		if(sd_bus_message_read(reply, "s", &owner) >= 0)
			assign(kwin_owner, owner);
	}
	sd_bus_message_unref(reply);
}

// Replies to synchronous calls may have queued messages that no longer make the descriptor readable.
bool dispatch() {
	int r{};
	while((r = sd_bus_process(bus, nullptr)) > 0) {
	}
	if(r < 0) {
		log_error("processing the bus", r);
		return false;
	}
	return true;
}

// Failure is expected when the script is not loaded.
void unload_script(const char* name) {
	sd_bus_call_method(bus, k_service, k_scripting_path, k_scripting_iface, "unloadScript", nullptr, nullptr, "s", name);
}

bool await_report() {
	for(uint64_t left_us{k_report_timeout_us}; dispatch() && !has_reported;) {
		const auto start{steady_clock::now()};
		if(sd_bus_wait(bus, left_us) <= 0)
			return false;
		const auto spent{duration_cast<microseconds>(steady_clock::now() - start).count()};
		left_us -= min(left_us, static_cast<uint64_t>(spent));
	}
	return has_reported;
}

// Runs the report script followed by body, which has to report. Returns once the report is in; inside a bus
// callback it cannot be read yet, so there is no waiting for it.
bool run_script(const char* name, string_view body, bool is_in_callback = false) {
	++script_run;
	has_reported = false;
	const string path{get_script_path()};
	if(!write_script(path, body))
		return false;

	// A previous run that crashed may have left its script loaded.
	unload_script(name);
	bool            is_done{};
	sd_bus_message* reply{};
	int32_t         id{-1};
	if(call(k_scripting_path, k_scripting_iface, "loadScript", &reply, "ss", path.c_str(), name) >= 0 &&
		sd_bus_message_read(reply, "i", &id) >= 0 && id >= 0) {
		// KWin 6 names script objects /Scripting/Script<id>, KWin 5 /<id>. The call returns once the script has run.
		for(const auto& object : {format("{}/Script{}", k_scripting_path, id), format("/{}", id)})
			if(sd_bus_call_method(bus, k_service, object.c_str(), k_script_iface, "run", nullptr, nullptr, "") >= 0) {
				is_done = true;
				break;
			}
		if(!is_in_callback) {
			is_done = dispatch() && has_reported;
			// KWin reuses ids, so the object may have been another script's. This runs every script not run yet.
			if(!is_done && call(k_scripting_path, k_scripting_iface, "start", nullptr, "") >= 0)
				is_done = await_report();
		}
		if(!is_done) {
			Log::logger(Log::LogLevel::Warning, "KWin: cannot run the script {}", name);
			unload_script(name);
		}
	}
	sd_bus_message_unref(reply);
	unlink(path.c_str());
	return is_done;
}

// Runs code once inside KWin and reads the state it left behind.
bool run_action(string_view code) {
	if(!run_script(k_action_name, format("{}\nreport();\n", code)))
		return false;
	unload_script(k_action_name);
	return dispatch();
}

bool run_window_action(uint64_t address, string_view code) {
	const char* const id{is_windows_active ? find_id(address) : nullptr};
	return id && run_action(format(R"js(
const w = workspace.windowList().find(w => String(w.internalId) === "{}");
if (w) {{
	{}
}})js",
		id,
		code));
}

// KWin leaves the focus on the island when it collapses, so typing would go nowhere until a click. Gives it back to
// the window that had it, or else to the topmost one on this desktop.
void return_focus() {
	run_action(format(R"js(
if (workspace.activeWindow && workspace.activeWindow.pid === {}) {{
	const here = workspace.stackingOrder.filter(w => isListed(w) && !w.minimized
		&& (w.onAllDesktops || w.desktops.includes(workspace.currentDesktop))).reverse();
	const next = here.find(w => String(w.internalId) === "{}") || here[0];
	if (next)
		workspace.activeWindow = next;
}})js",
		getpid(),
		view(focused_id)));
}

// Loads the reporting script; without it the desktops still work, only the counts stay unknown.
void load_script(bool is_in_callback = false) {
	read_owner();
	is_script_loaded = run_script(k_script_name, k_watch_script, is_in_callback);
	has_counts       = has_counts && is_script_loaded;
}

int on_report(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	const char* sender{sd_bus_message_get_sender(m)};
	const char* text{};
	if(!sender || view(kwin_owner) != sender || sd_bus_message_read(m, "s", &text) < 0)
		return sd_bus_reply_method_errorf(m, SD_BUS_ERROR_ACCESS_DENIED, "only KWin may report");
	KWin::Raw::Report report{};
	if(const auto error{glz::read<glz::opts{.error_on_unknown_keys = false}>(report, string_view{text})}) {
		Log::logger(Log::LogLevel::Warning, "KWin: bad report: {}", glz::format_error(error, string_view{text}));
		return sd_bus_reply_method_return(m, "");
	}
	has_reported = has_reported || report.run == script_run;
	const bool was_known{has_counts};
	has_counts = true;
	Update changed{publish(report)};
	if(!was_known)
		changed = changed | Update::Workspaces;
	notify(listener, changed);
	return sd_bus_reply_method_return(m, "");
}

constexpr sd_bus_vtable k_vtable[]{
	SD_BUS_VTABLE_START(0),
	SD_BUS_METHOD("Report", "s", "", on_report, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_VTABLE_END,
};

// Any desktop signal (current, created, removed, renamed, moved) is answered with a full reread. A script that
// reports does so itself, together with the windows it moved.
int on_desktops(sd_bus_message* /*m*/, void* /*userdata*/, sd_bus_error* /*error*/) {
	if(has_counts)
		return 0;
	KWin::Raw::Report report{};
	if(read_desktops(report) >= 0)
		notify(listener, publish(report));
	return 0;
}

// KWin restarted or quit; its script went with it.
int on_owner(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	const char* name{};
	const char* old_owner{};
	const char* new_owner{};
	if(sd_bus_message_read(m, "sss", &name, &old_owner, &new_owner) < 0)
		return 0;
	is_script_loaded = false;
	has_counts       = false;
	KWin::Raw::Report report{}; // while KWin restarts the desktops are unknown, not stale
	if(new_owner && *new_owner) {
		load_script(true);
		read_desktops(report);
	}
	notify(listener, publish(report) | Update::Workspaces);
	return 0;
}

}

namespace KWin {

bool start() {
	if(bus)
		return true;

	if(const int r{sd_bus_open_user(&bus)}; r < 0) {
		bus = nullptr;
		log_error("opening the session bus", r);
		return false;
	}
	sd_bus_set_method_call_timeout(bus, k_call_timeout_us);

	// Subscribe before the first read so no change slips in between.
	int r{sd_bus_match_signal(bus,
		&desktops_slot,
		k_service,
		k_desktops_path,
		k_desktops_iface,
		nullptr,
		on_desktops,
		nullptr)};
	if(r >= 0)
		r = sd_bus_add_match(bus,
			&owner_slot,
			DBus::owner_rule("org.kde.KWin").c_str(),
			on_owner,
			nullptr);
	if(r >= 0)
		r = sd_bus_add_object_vtable(bus, &object_slot, k_report_path, k_report_iface, k_vtable, nullptr);
	if(r < 0) {
		log_error("setting up the bus", r);
		stop();
		return false;
	}

	Raw::Report report{};
	if(read_desktops(report) < 0) {
		Log::logger(Log::LogLevel::Warning, "KWin: no virtual desktop manager on the session bus");
		stop();
		return false;
	}
	static_cast<void>(publish(report));
	load_script();
	if(!dispatch()) {
		stop();
		return false;
	}

	Log::logger(Log::LogLevel::Debug,
		"KWin: started, active desktop {}, window counts {}",
		active_workspace,
		has_counts ? "known" : "unknown");
	return true;
}

void stop() {
	// Before Windows::stop(), which would replace a loaded script.
	if(bus && exchange(is_script_loaded, false))
		unload_script(k_script_name);
	Windows::stop();
	desktops_slot    = sd_bus_slot_unref(desktops_slot);
	owner_slot       = sd_bus_slot_unref(owner_slot);
	object_slot      = sd_bus_slot_unref(object_slot);
	bus              = sd_bus_flush_close_unref(bus);
	kwin_owner       = {};
	desktop_ids      = {};
	has_counts       = false;
	release(monitors);
	focus.release();
	focused_id = {};
	arena.release();
	workspaces       = absent_workspaces();
	active_workspace = 0;
	trim_heap();
}

bool is_active() {
	return bus != nullptr;
}

int get_fd() {
	if(const int fd{Capture::get_fd()}; fd != -1)
		return fd;
	return bus ? sd_bus_get_fd(bus) : -1;
}

void process() {
	if(!bus)
		return;
	Capture::process();
	if(!dispatch()) {
		stop();
		notify(listener, Update::Active | Update::Workspaces | Update::Windows | Update::Images);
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

int32_t get_workspace_limit() {
	return static_cast<int32_t>(max<ptrdiff_t>(ranges::count(workspaces, true, &Workspace::is_present), 1));
}

bool has_window_counts() {
	return has_counts;
}

bool has_focused_window() {
	return has_counts;
}

WmInfo::FocusedWindow get_focused_window() {
	return ::focus.get();
}

}

namespace KWin::Windows {

namespace {

// The buffer is as large as the window times the scale of its monitor.
double target_factor(uint64_t address, uint32_t buffer_width) {
	const auto it{ranges::find(windows, address, &Window::address)};
	if(it == windows.end())
		return 1.0;
	const float surface_scale{windows_options.surface ? windows_options.surface->get_scale() : 1.f};
	const auto  width{static_cast<double>(it->width) * windows_options.image_scale};
	return min(1.0, width * surface_scale / buffer_width);
}

}

bool start(const Options& options) {
	if(!bus) {
		Log::logger(Log::LogLevel::Error, "KWin: window manager is not started; call WmInfo::start() first");
		return false;
	}
	if(Wayland::get_display() == nullptr) {
		Log::logger(Log::LogLevel::Error, "KWin: Wayland is not initialized; call Wayland::init() first");
		return false;
	}
	windows_options             = options;
	windows_options.image_scale = clamp(windows_options.image_scale, 0.01f, 1.f);
	Capture::start(Wayland::get_display(),
		sd_bus_get_fd(bus),
		{.frame_interval = windows_options.frame_interval,
		 .target_factor  = target_factor,
		 .notify_images  = [] { notify(listener, Update::Images); }});
	if(!is_windows_active) {
		is_windows_active = true;
		load_script(); // replaces the one that leaves the windows out
		Log::logger(Log::LogLevel::Debug, "KWin: tracking {} windows", windows.size());
	}
	return true;
}

void stop() {
	if(!is_windows_active)
		return;
	if(has_counts)
		return_focus();
	is_windows_active = false;
	Capture::stop();
	release(windows);
	release(window_ids);
	if(is_script_loaded)
		load_script(); // back to the one that leaves the windows out
	trim_heap();
}

bool is_active() {
	return is_windows_active;
}

span<const Window> get_windows() {
	return windows;
}

bool watch(uint64_t address) {
	const char* const id{find_id(address)};
	return id && Capture::watch(address, id);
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
	return run_window_action(address, "workspace.activeWindow = w;");
}

bool focus_workspace(int32_t id) {
	if(!is_windows_active || !is_tracked(id))
		return false;
	const string_view desktop{view(desktop_ids[static_cast<size_t>(id - 1)])};
	if(desktop.empty())
		return false;
	const int r{sd_bus_set_property(bus,
		k_service,
		k_desktops_path,
		k_desktops_iface,
		"current",
		nullptr,
		"s",
		desktop_ids[static_cast<size_t>(id - 1)].data())};
	return r >= 0 ? dispatch() : log_error("switching the desktop", r) >= 0;
}

bool close(uint64_t address) {
	return run_window_action(address, "w.closeWindow();");
}

bool move_to_workspace(uint64_t address, int32_t id) {
	const string_view desktop{is_tracked(id) ? view(desktop_ids[static_cast<size_t>(id - 1)]) : string_view{}};
	return !desktop.empty() &&
		run_window_action(address, format(R"js(w.desktops = workspace.desktops.filter(d => d.id === "{}");)js", desktop));
}

// A maximized, fullscreen or tiled window stays where it is.
bool move_to(uint64_t address, int32_t x, int32_t y) {
	return run_window_action(address, format(R"js(const g = w.frameGeometry;
	if (w.moveable && !w.maximizeMode && !w.tile)
		w.frameGeometry = {{x: {}, y: {}, width: g.width, height: g.height}};)js",
		x,
		y));
}

}
