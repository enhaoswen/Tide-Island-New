#include "backend/wminfo/kwin.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

#include <fcntl.h>
#include <systemd/sd-bus.h>
#include <unistd.h>

#include "backend/wminfo/detail.hpp"
#include "utils/log.hpp"

using namespace std;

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

// Runs inside KWin 6. Reports "<desktop id> <window count>" lines whenever a window opens, closes or changes
// desktops. Windows on all desktops and those hidden from the taskbar (panels, docks) belong to no workspace.
constexpr string_view k_script{R"js(
(function () {
	const service = "{SERVICE}";
	function report(removed) {
		const counts = {};
		for (const w of workspace.windowList()) {
			if (w === removed || !w.normalWindow || w.skipTaskbar || w.onAllDesktops)
				continue;
			for (const d of w.desktops)
				counts[d.id] = (counts[d.id] || 0) + 1;
		}
		let text = "";
		for (const id in counts)
			text += id + " " + counts[id] + "\n";
		callDBus(service, "{PATH}", "{IFACE}", "Counts", text);
	}
	function watch(w) {
		w.desktopsChanged.connect(function () { report(); });
	}
	workspace.windowList().forEach(watch);
	workspace.windowAdded.connect(function (w) { watch(w); report(); });
	workspace.windowRemoved.connect(function (w) { report(w); });
	report();
})();
)js"};

// Desktop ids are UUIDs; fixed buffers keep this backend off the heap.
using Id = array<char, 48>;

struct DesktopCount {
	Id       id{};
	uint16_t count{};
};

constexpr size_t k_max_desktops{32};

sd_bus*      bus{};
sd_bus_slot* desktops_slot{};
sd_bus_slot* owner_slot{};
sd_bus_slot* object_slot{};
Id           kwin_owner{}; // unique bus name of KWin, the only caller allowed to report

array<Id, WmInfo::k_workspace_count> desktop_ids{}; // by position; empty when absent
array<DesktopCount, k_max_desktops>  reported{};
size_t                               reported_size{};
bool                                 has_counts{};
bool                                 is_script_loaded{};
Workspaces                           workspaces{absent_workspaces()};
int32_t                              active_workspace{};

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

// Reads the desktops property, a(uss) of position, id and name, and the current desktop's id.
int read_desktops(int32_t& active) {
	char* current{};
	int r{sd_bus_get_property_string(bus, k_service, k_desktops_path, k_desktops_iface, "current", nullptr, &current)};
	if(r < 0)
		return log_error("reading the current desktop", r);
	Id current_id{};
	assign(current_id, current);
	free(current);

	sd_bus_message* reply{};
	r = sd_bus_get_property(bus, k_service, k_desktops_path, k_desktops_iface, "desktops", nullptr, &reply, "a(uss)");
	if(r < 0)
		return log_error("reading the desktops", r);

	desktop_ids = {};
	active      = 0;
	r           = sd_bus_message_enter_container(reply, SD_BUS_TYPE_ARRAY, "(uss)");
	while(r >= 0) {
		uint32_t    position{};
		const char* id{};
		const char* name{};
		r = sd_bus_message_read(reply, "(uss)", &position, &id, &name);
		if(r <= 0)
			break;
		const int64_t number{int64_t{position} + 1};
		if(view(current_id) == id)
			active = static_cast<int32_t>(number);
		if(is_tracked(number))
			assign(desktop_ids[position], id);
	}
	sd_bus_message_unref(reply);
	return r < 0 ? log_error("parsing the desktops", r) : 0;
}

Workspaces build() {
	auto                           out{absent_workspaces()};
	const span<const DesktopCount> counts{reported.data(), reported_size};
	for(size_t i{}; i < desktop_ids.size(); ++i) {
		const string_view id{view(desktop_ids[i])};
		if(id.empty())
			continue;
		const auto it{ranges::find_if(counts, [id](const DesktopCount& c) { return view(c.id) == id; })};
		out[i] = {
			.id           = static_cast<int32_t>(i + 1),
			.monitor      = -1,
			.window_count = it == counts.end() ? uint16_t{} : it->count,
			.is_present   = true,
		};
	}
	return out;
}

Update publish(int32_t new_active) {
	Monitors none{};
	return commit(none, workspaces, active_workspace, Monitors{}, build(), new_active);
}

Update refresh() {
	// While KWin restarts the desktops are unknown, not stale.
	int32_t new_active{};
	if(read_desktops(new_active) < 0) {
		desktop_ids = {};
		new_active  = 0;
	}
	return publish(new_active);
}

bool write_script(const string& path) {
	const char* unique{};
	if(const int r{sd_bus_get_unique_name(bus, &unique)}; r < 0) {
		log_error("reading the bus name", r);
		return false;
	}
	string text{k_script};
	for(const auto& [key, value] : {pair<string_view, string_view>{"{SERVICE}", unique},
			pair<string_view, string_view>{"{PATH}", k_report_path},
			pair<string_view, string_view>{"{IFACE}", k_report_iface}})
		if(const size_t at{text.find(key)}; at != string::npos)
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

void unload_script() {
	if(is_script_loaded)
		static_cast<void>(call(k_scripting_path, k_scripting_iface, "unloadScript", nullptr, "s", k_script_name));
	is_script_loaded = false;
	unlink(get_script_path().c_str());
}

// Loads the reporting script; without it the desktops still work, only the counts stay unknown.
void load_script() {
	has_counts    = false;
	reported_size = 0;
	read_owner();
	const string path{get_script_path()};
	if(!write_script(path))
		return;

	// A previous run that crashed may have left its script loaded; failure here is expected.
	sd_bus_call_method(bus,
		k_service,
		k_scripting_path,
		k_scripting_iface,
		"unloadScript",
		nullptr,
		nullptr,
		"s",
		k_script_name);

	sd_bus_message* reply{};
	if(call(k_scripting_path, k_scripting_iface, "loadScript", &reply, "ss", path.c_str(), k_script_name) < 0)
		return;
	int32_t   id{-1};
	const int r{sd_bus_message_read(reply, "i", &id)};
	sd_bus_message_unref(reply);
	if(r < 0 || id < 0) {
		Log::logger(Log::LogLevel::Warning, "KWin: the script was refused");
		return;
	}
	is_script_loaded = true;

	// KWin 6 names script objects /Scripting/Script<id>, KWin 5 /<id>.
	for(const auto& object : {format("{}/Script{}", k_scripting_path, id), format("/{}", id)})
		if(sd_bus_call_method(bus, k_service, object.c_str(), k_script_iface, "run", nullptr, nullptr, "") >= 0)
			return;
	Log::logger(Log::LogLevel::Warning, "KWin: cannot run the script");
	unload_script();
}

// Parses "<id> <count>" lines from the script.
void parse_counts(string_view text) {
	reported_size = 0;
	while(!text.empty() && reported_size < reported.size()) {
		const size_t      end{text.find('\n')};
		const string_view line{text.substr(0, end)};
		text.remove_prefix(end == string_view::npos ? text.size() : end + 1);

		const size_t space{line.rfind(' ')};
		if(space == string_view::npos)
			continue;
		uint32_t          count{};
		const string_view digits{line.substr(space + 1)};
		if(from_chars(digits.data(), digits.data() + digits.size(), count).ec != errc{})
			continue;
		auto& entry{reported[reported_size++]};
		assign(entry.id, line.substr(0, space));
		entry.count = to_u16(count);
	}
}

int on_counts(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	const char* sender{sd_bus_message_get_sender(m)};
	const char* text{};
	if(!sender || view(kwin_owner) != sender || sd_bus_message_read(m, "s", &text) < 0)
		return sd_bus_reply_method_errorf(m, SD_BUS_ERROR_ACCESS_DENIED, "only KWin may report");
	parse_counts(text);
	const bool was_known{has_counts};
	has_counts = true;
	Update changed{publish(active_workspace)};
	if(!was_known)
		changed = changed | Update::Workspaces;
	notify(listener, changed);
	return sd_bus_reply_method_return(m, "");
}

constexpr sd_bus_vtable k_vtable[]{
	SD_BUS_VTABLE_START(0),
	SD_BUS_METHOD("Counts", "s", "", on_counts, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_VTABLE_END,
};

// Any desktop signal (current, created, removed, renamed, moved) is answered with a full reread.
int on_desktops(sd_bus_message* /*m*/, void* /*userdata*/, sd_bus_error* /*error*/) {
	notify(listener, refresh());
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
	reported_size    = 0;
	if(new_owner && *new_owner)
		load_script();
	notify(listener, refresh() | Update::Workspaces);
	return 0;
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
			"type='signal',sender='org.freedesktop.DBus',member='NameOwnerChanged',arg0='org.kde.KWin'",
			on_owner,
			nullptr);
	if(r >= 0)
		r = sd_bus_add_object_vtable(bus, &object_slot, k_report_path, k_report_iface, k_vtable, nullptr);
	if(r < 0) {
		log_error("setting up the bus", r);
		stop();
		return false;
	}

	int32_t active{};
	if(read_desktops(active) < 0) {
		Log::logger(Log::LogLevel::Warning, "KWin: no virtual desktop manager on the session bus");
		stop();
		return false;
	}
	workspaces       = build();
	active_workspace = active;
	load_script();
	if(!dispatch()) {
		stop();
		return false;
	}

	Log::logger(Log::LogLevel::Debug,
		"KWin: started, active desktop {}, window counts {}",
		active_workspace,
		is_script_loaded ? "pending" : "unavailable");
	return true;
}

void stop() {
	if(bus)
		unload_script();
	desktops_slot    = sd_bus_slot_unref(desktops_slot);
	owner_slot       = sd_bus_slot_unref(owner_slot);
	object_slot      = sd_bus_slot_unref(object_slot);
	bus              = sd_bus_flush_close_unref(bus);
	kwin_owner       = {};
	desktop_ids      = {};
	reported_size    = 0;
	has_counts       = false;
	workspaces       = absent_workspaces();
	active_workspace = 0;
	trim_heap();
}

bool is_active() {
	return bus != nullptr;
}

int get_fd() {
	return bus ? sd_bus_get_fd(bus) : -1;
}

void process() {
	if(!bus)
		return;
	if(!dispatch()) {
		stop();
		notify(listener, Update::Active | Update::Workspaces);
	}
}

void set_listener(void (*l)(Update)) {
	listener = l;
}

span<const Monitor> get_monitors() {
	return {};
}

const array<Workspace, k_workspace_count>& get_workspaces() {
	return workspaces;
}

int32_t get_active_workspace() {
	return active_workspace;
}

bool has_window_counts() {
	return has_counts;
}

}
