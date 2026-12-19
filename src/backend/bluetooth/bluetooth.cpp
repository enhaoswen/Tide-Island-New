#include "backend/bluetooth/bluetooth.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <format>
#include <optional>
#include <string_view>
#include <vector>

#include <fcntl.h>
#include <linux/rfkill.h>
#include <malloc.h>
#include <systemd/sd-bus.h>
#include <unistd.h>

#include "backend/timer.hpp"
#include "utils/log.hpp"

using namespace std;
using namespace std::chrono_literals;

namespace Bluetooth {

namespace {

constexpr const char* k_service{"org.bluez"};
constexpr char        k_adapter_iface[]{"org.bluez.Adapter1"};
constexpr char        k_device_iface[]{"org.bluez.Device1"};
constexpr char        k_battery_iface[]{"org.bluez.Battery1"};
constexpr const char* k_agent_path{"/org/tide/island/bluetooth/agent"};

constexpr uint64_t k_connect_timeout_us{30'000'000};
constexpr uint64_t k_pair_timeout_us{90'000'000}; // pairing may wait on a button press at the device
constexpr auto     k_scan_duration{12s};
constexpr auto     k_power_retry_delay{500ms};

using Path    = array<char, 64>; // "/org/bluez/hci0/dev_AA_BB_CC_DD_EE_FF" needs 38
using Address = array<char, 17>;

struct Entry {
	Address         address{};
	array<char, 63> name{};
	uint8_t         name_size{}; // 0 while the device only has its address for a name
	Kind            kind{};
	int8_t          battery{-1};
	bool            is_paired{};
	bool            is_connected{};
	bool            is_busy{};

	[[nodiscard]] string_view get_address() const { return {address.data(), address.size()}; }

	[[nodiscard]] string_view get_name() const {
		return name_size ? string_view{name.data(), name_size} : get_address();
	}
};

sd_bus*  bus{};
uint32_t generation{}; // bumped on every reload, so replies to an earlier load are dropped
Path     adapter{};    // empty while there is none
bool     has_owner{};
bool     is_powered{};
bool     is_blocked{};
bool     is_scanning{};
bool     has_power_retry{};
Error    error{};
Update   changes{};

array<char, 64> owner{}; // unique name of BlueZ, the only caller the agent answers

vector<Entry>  entries;
vector<Device> devices;

array<sd_bus_slot*, 6> match_slots{};
sd_bus_slot*           agent_slot{};
uint64_t               pairing{}; // packed address of the device being paired, 0 if none

Timer::EventHandle scan_timer{};
Timer::EventHandle power_timer{};

void (*listener)(Update){};

template<typename C>
void release(C& c) {
	C{}.swap(c);
}

void mark(Update u) {
	changes = changes | u;
}

template<typename T>
void assign(T& dst, T value, Update u) {
	if(dst == value)
		return;
	dst = value;
	mark(u);
}

void fail(Error e) {
	error = e;
	mark(Update::Error);
}

uint64_t pack(string_view address) {
	uint64_t value{};
	for(const char c : address) {
		const char lower{static_cast<char>(c | 0x20)};
		if(c >= '0' && c <= '9')
			value = value << 4 | static_cast<uint64_t>(c - '0');
		else if(lower >= 'a' && lower <= 'f')
			value = value << 4 | static_cast<uint64_t>(lower - 'a' + 10);
	}
	return value;
}

// Replies carry the low 16 bits of the generation above a 48-bit address.
void* tag(uint64_t address = 0) {
	static_assert(sizeof(uintptr_t) >= sizeof(uint64_t));
	return reinterpret_cast<void*>(static_cast<uintptr_t>(generation & 0xffff) << 48 | address);
}

bool is_current(const void* userdata) {
	return reinterpret_cast<uintptr_t>(userdata) >> 48 == (generation & 0xffff);
}

Entry* find_entry(uint64_t address) {
	const auto it{ranges::find_if(entries, [&](const Entry& e) { return pack(e.get_address()) == address; })};
	return it == entries.end() ? nullptr : &*it;
}

Entry* find_entry(const void* userdata) {
	return find_entry(reinterpret_cast<uintptr_t>(userdata) & 0xffff'ffff'ffff);
}

Entry* find_entry(string_view address) {
	const auto it{ranges::find(entries, address, &Entry::get_address)};
	return it == entries.end() ? nullptr : &*it;
}

Path device_path(const Entry& e) {
	Path  path{};
	auto* out{format_to_n(path.data(), path.size() - 1, "{}/dev_", adapter.data()).out};
	for(const char c : e.address)
		if(out < path.end() - 1)
			*out++ = c == ':' ? '_' : c;
	return path;
}

// Returns the address of a device object directly under the adapter.
optional<Address> address_of(string_view path) {
	const string_view parent{adapter.data()};
	if(parent.empty() || !path.starts_with(parent))
		return nullopt;
	path.remove_prefix(parent.size());
	if(!path.starts_with("/dev_") || path.size() != 5 + Address{}.size())
		return nullopt;
	path.remove_prefix(5);
	Address address{};
	for(size_t i{}; i < address.size(); ++i)
		address[i] = path[i] == '_' ? ':' : path[i];
	return address;
}

// BlueZ falls back to the address, dashed, when a device has no name.
bool is_address_like(string_view s) {
	if(s.size() != Address{}.size())
		return false;
	for(size_t i{}; i < s.size(); ++i)
		if(i % 3 == 2 ? !strchr(":-_", s[i]) : !isxdigit(static_cast<unsigned char>(s[i])))
			return false;
	return true;
}

void set_name(Entry& e, string_view name) {
	if(is_address_like(name))
		name = {};
	size_t size{min(name.size(), e.name.size())};
	// Cut on a UTF-8 boundary.
	while(size < name.size() && size > 0 && (static_cast<unsigned char>(name[size]) & 0xc0) == 0x80)
		--size;
	name = name.substr(0, size);
	if(e.get_name() == name || (name.empty() && e.name_size == 0))
		return;
	ranges::copy(name, e.name.begin());
	e.name_size = static_cast<uint8_t>(size);
	mark(Update::Devices);
}

Kind kind_of(string_view icon) {
	if(icon.starts_with("audio-head"))
		return Kind::Headphones;
	if(icon == "audio-card" || icon == "audio-speakers")
		return Kind::Speaker;
	if(icon == "input-keyboard")
		return Kind::Keyboard;
	if(icon == "input-mouse" || icon == "input-tablet")
		return Kind::Mouse;
	if(icon == "input-gaming")
		return Kind::Gamepad;
	if(icon == "phone")
		return Kind::Phone;
	if(icon == "computer")
		return Kind::Computer;
	return Kind::Other;
}

Error to_error(const sd_bus_error* e) {
	if(sd_bus_error_has_names(e,
		   SD_BUS_ERROR_ACCESS_DENIED,
		   "org.bluez.Error.NotAuthorized",
		   "org.bluez.Error.NotPermitted"))
		return Error::Denied;
	if(sd_bus_error_has_name(e, "org.bluez.Error.Blocked"))
		return Error::Blocked;
	if(sd_bus_error_has_names(e,
		   "org.bluez.Error.AuthenticationFailed",
		   "org.bluez.Error.AuthenticationCanceled",
		   "org.bluez.Error.AuthenticationRejected",
		   "org.bluez.Error.AuthenticationTimeout",
		   "org.bluez.Error.Rejected",
		   "org.bluez.Error.Canceled"))
		return Error::AuthFailed;
	if(sd_bus_error_has_names(e, SD_BUS_ERROR_UNKNOWN_OBJECT, "org.bluez.Error.DoesNotExist"))
		return Error::NotFound;
	const string_view message{e->message ? e->message : ""};
	if(message.contains("page-timeout") || message.contains("Page Timeout") || message.contains("Host is down"))
		return Error::NotFound;
	return Error::Failed;
}

// Returns true, after logging and recording the failure, if m is an error reply.
bool check_reply(sd_bus_message* m, string_view what) {
	const sd_bus_error* e{sd_bus_message_get_error(m)};
	if(!e)
		return false;
	Log::logger(Log::LogLevel::Warning, "Bluetooth: {} failed: {}", what, e->message ? e->message : e->name);
	fail(to_error(e));
	return true;
}

int on_action(sd_bus_message* m, void* userdata, sd_bus_error* /*error*/) {
	if(is_current(userdata))
		check_reply(m, "request");
	return 0;
}

bool send(sd_bus_message*    m,
	sd_bus_message_handler_t on_reply,
	void*                    userdata,
	string_view              what,
	uint64_t                 timeout_us = 0) {
	int r{m ? sd_bus_call_async(bus, nullptr, m, on_reply, userdata, timeout_us) : -ENOMEM};
	sd_bus_message_unref(m);
	if(r >= 0)
		r = sd_bus_flush(bus);
	if(r >= 0)
		return true;
	Log::logger(Log::LogLevel::Warning, "Bluetooth: sending {} failed: {}", what, strerror(-r));
	return false;
}

template<typename... Args>
bool call(const char*        path,
	const char*              iface,
	const char*              member,
	sd_bus_message_handler_t on_reply,
	void*                    userdata,
	uint64_t                 timeout_us,
	const char*              types,
	Args... args) {
	sd_bus_message* m{};
	if(sd_bus_message_new_method_call(bus, &m, k_service, path, iface, member) >= 0) {
		sd_bus_message_set_auto_start(m, 0);
		if(sd_bus_message_append(m, types, args...) < 0)
			m = sd_bus_message_unref(m);
	}
	return send(m, on_reply, userdata, member, timeout_us);
}

bool set_property(const char* path,
	const char*               iface,
	const char*               name,
	bool                      value,
	sd_bus_message_handler_t  on_reply,
	void*                     userdata) {
	return call(path,
		"org.freedesktop.DBus.Properties",
		"Set",
		on_reply,
		userdata,
		0,
		"ssv",
		iface,
		name,
		"b",
		value ? 1 : 0);
}

template<typename F>
int read_dict(sd_bus_message* m, F&& on_key) {
	int r{sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sv}")};
	if(r < 0)
		return r;
	while((r = sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sv")) > 0) {
		const char* key{};
		r = sd_bus_message_read(m, "s", &key);
		if(r < 0)
			return r;
		const optional<int> handled{on_key(string_view{key}, m)};
		r = handled ? *handled : sd_bus_message_skip(m, "v");
		if(r < 0)
			return r;
		r = sd_bus_message_exit_container(m);
		if(r < 0)
			return r;
	}
	if(r < 0)
		return r;
	return sd_bus_message_exit_container(m);
}

template<typename F>
int read_ifaces(sd_bus_message* m, F&& on_iface) {
	int r{sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sa{sv}}")};
	if(r < 0)
		return r;
	while((r = sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sa{sv}")) > 0) {
		const char* iface{};
		r = sd_bus_message_read(m, "s", &iface);
		if(r >= 0)
			r = on_iface(string_view{iface}, m);
		if(r >= 0)
			r = sd_bus_message_exit_container(m);
		if(r < 0)
			return r;
	}
	if(r < 0)
		return r;
	return sd_bus_message_exit_container(m);
}

int read_bool(sd_bus_message* m, bool& out) {
	int       value{};
	const int r{sd_bus_message_read(m, "v", "b", &value)};
	if(r >= 0)
		out = value != 0;
	return r;
}

int read_string(sd_bus_message* m, string_view& out) {
	const char* value{};
	const int   r{sd_bus_message_read(m, "v", "s", &value)};
	if(r >= 0)
		out = value ? value : "";
	return r;
}

void stop_scan(bool should_tell_bluez) {
	Timer::cancel(scan_timer);
	if(!is_scanning)
		return;
	is_scanning = false;
	mark(Update::State);
	if(should_tell_bluez)
		call(adapter.data(), k_adapter_iface, "StopDiscovery", on_action, tag(), 0, "");
}

int read_adapter(sd_bus_message* m) {
	return read_dict(m, [](string_view key, sd_bus_message* m) -> optional<int> {
		if(key == "Powered") {
			bool      value{};
			const int r{read_bool(m, value)};
			assign(is_powered, value, Update::State);
			if(!is_powered)
				stop_scan(false);
			return r;
		}
		if(key == "PowerState") {
			string_view value;
			const int   r{read_string(m, value)};
			assign(is_blocked, value == "off-blocked", Update::State);
			return r;
		}
		if(key == "Discovering") {
			bool      value{};
			const int r{read_bool(m, value)};
			if(!value)
				stop_scan(false);
			return r;
		}
		return nullopt;
	});
}

int read_device(Entry& e, sd_bus_message* m) {
	return read_dict(m, [&](string_view key, sd_bus_message* m) -> optional<int> {
		if(key == "Alias") {
			string_view value;
			const int   r{read_string(m, value)};
			set_name(e, value);
			return r;
		}
		if(key == "Icon") {
			string_view value;
			const int   r{read_string(m, value)};
			assign(e.kind, kind_of(value), Update::Devices);
			return r;
		}
		if(key == "Paired" || key == "Connected") {
			bool      value{};
			const int r{read_bool(m, value)};
			assign(key == "Paired" ? e.is_paired : e.is_connected, value, Update::Devices);
			return r;
		}
		return nullopt;
	});
}

int read_battery(Entry& e, sd_bus_message* m) {
	return read_dict(m, [&](string_view key, sd_bus_message* m) -> optional<int> {
		if(key != "Percentage")
			return nullopt;
		uint8_t   value{};
		const int r{sd_bus_message_read(m, "v", "y", &value)};
		assign(e.battery, static_cast<int8_t>(min<uint8_t>(value, 100)), Update::Devices);
		return r;
	});
}

Entry* get_or_add(string_view path) {
	const optional<Address> address{address_of(path)};
	if(!address)
		return nullptr;
	const string_view key{address->data(), address->size()};
	if(Entry * e{find_entry(key)})
		return e;
	entries.push_back({.address = *address});
	mark(Update::Devices);
	return &entries.back();
}

// Reads one interface of an object; adapters are only adopted when is_adapter_pass is set.
int read_iface(string_view path, string_view iface, sd_bus_message* m, bool is_adapter_pass) {
	if(iface == k_adapter_iface && is_adapter_pass) {
		if(adapter[0] == '\0' && path.size() < adapter.size()) {
			ranges::copy(path, adapter.begin());
			mark(Update::State);
		}
		if(path == adapter.data())
			return read_adapter(m);
	}
	if(!is_adapter_pass && (iface == k_device_iface || iface == k_battery_iface))
		if(Entry * e{get_or_add(path)})
			return iface == k_device_iface ? read_device(*e, m) : read_battery(*e, m);
	return sd_bus_message_skip(m, "a{sv}");
}

int read_objects(sd_bus_message* m, bool is_adapter_pass) {
	int r{sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{oa{sa{sv}}}")};
	if(r < 0)
		return r;
	while((r = sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "oa{sa{sv}}")) > 0) {
		const char* path{};
		r = sd_bus_message_read(m, "o", &path);
		if(r >= 0)
			r = read_ifaces(m,
				[&](string_view iface, sd_bus_message* m) { return read_iface(path, iface, m, is_adapter_pass); });
		if(r >= 0)
			r = sd_bus_message_exit_container(m);
		if(r < 0)
			return r;
	}
	if(r < 0)
		return r;
	return sd_bus_message_exit_container(m);
}

int on_objects(sd_bus_message* m, void* userdata, sd_bus_error* /*error*/) {
	if(!is_current(userdata))
		return 0;
	if(const sd_bus_error* e{sd_bus_message_get_error(m)}) {
		if(!sd_bus_error_has_names(e, SD_BUS_ERROR_SERVICE_UNKNOWN, SD_BUS_ERROR_NAME_HAS_NO_OWNER))
			Log::logger(Log::LogLevel::Warning,
				"Bluetooth: reading BlueZ failed: {}",
				e->message ? e->message : e->name);
		return 0;
	}
	// The objects come in no order, so the adapter is picked before its devices are read.
	int r{read_objects(m, true)};
	if(r >= 0)
		r = sd_bus_message_rewind(m, 1);
	if(r >= 0)
		r = read_objects(m, false);
	if(r < 0)
		Log::logger(Log::LogLevel::Warning, "Bluetooth: malformed object list: {}", strerror(-r));
	if(adapter[0] == '\0')
		Log::logger(Log::LogLevel::Debug, "Bluetooth: no adapter");
	return 0;
}

void drop_agent(bool should_unregister) {
	if(!agent_slot)
		return;
	agent_slot = sd_bus_slot_unref(agent_slot);
	pairing    = 0;
	if(should_unregister && bus && has_owner)
		call("/org/bluez", "org.bluez.AgentManager1", "UnregisterAgent", nullptr, nullptr, 0, "o", k_agent_path);
}

void clear_state() {
	++generation;
	stop_scan(false);
	Timer::cancel(power_timer);
	drop_agent(false);
	adapter         = {};
	is_powered      = false;
	is_blocked      = false;
	has_power_retry = false;
	entries.clear();
	mark(Update::State | Update::Devices);
}

void reload() {
	clear_state();
	if(has_owner)
		call("/", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects", on_objects, tag(), 0, "");
}

int on_added(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	const char* path{};
	if(sd_bus_message_read(m, "o", &path) < 0)
		return 0;
	// An adapter's own signal comes before those of its devices.
	read_ifaces(m,
		[&](string_view iface, sd_bus_message* m) { return read_iface(path, iface, m, iface == k_adapter_iface); });
	return 0;
}

int on_removed(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	const char* path{};
	if(sd_bus_message_read(m, "o", &path) < 0 || sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "s") < 0)
		return 0;
	const optional<Address> address{address_of(path)};
	const char*             name{};
	while(sd_bus_message_read(m, "s", &name) > 0) {
		const string_view iface{name};
		if(iface == k_adapter_iface && adapter.data() == string_view{path}) {
			reload();
			return 0;
		}
		Entry* const e{address ? find_entry(string_view{address->data(), address->size()}) : nullptr};
		if(!e)
			continue;
		if(iface == k_device_iface) {
			entries.erase(entries.begin() + (e - entries.data()));
			mark(Update::Devices);
		} else if(iface == k_battery_iface)
			assign(e->battery, int8_t{-1}, Update::Devices);
	}
	return 0;
}

int on_properties(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	const string_view path{sd_bus_message_get_path(m)};
	const char*       name{};
	if(sd_bus_message_read(m, "s", &name) < 0)
		return 0;
	if(const string_view iface{name}; iface == k_adapter_iface) {
		if(path == adapter.data())
			read_adapter(m);
	} else if(Entry * e{get_or_add(path)}) {
		iface == k_device_iface ? read_device(*e, m) : read_battery(*e, m);
	}
	return 0;
}

void set_owner(const char* name) {
	owner     = {};
	has_owner = name && *name && strlen(name) < owner.size();
	if(has_owner)
		strcpy(owner.data(), name);
}

int on_owner(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	const char* name{};
	const char* old_owner{};
	const char* new_owner{};
	if(sd_bus_message_read(m, "sss", &name, &old_owner, &new_owner) < 0)
		return 0;
	set_owner(new_owner);
	Log::logger(Log::LogLevel::Debug, "Bluetooth: BlueZ {}", has_owner ? "appeared" : "vanished");
	reload();
	return 0;
}

int on_probe(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	const char* name{};
	if(!sd_bus_message_is_method_error(m, nullptr) && sd_bus_message_read(m, "s", &name) >= 0)
		set_owner(name);
	if(has_owner)
		reload();
	else
		Log::logger(Log::LogLevel::Debug, "Bluetooth: BlueZ is not running");
	return 0;
}

bool add_match(const char* rule, sd_bus_message_handler_t handler) {
	const auto slot{ranges::find(match_slots, nullptr)};
	const int  r{
		slot == match_slots.end() ? -ENOSPC : sd_bus_add_match_async(bus, &*slot, rule, handler, nullptr, nullptr)};
	if(r < 0)
		Log::logger(Log::LogLevel::Warning, "Bluetooth: adding match failed: {}", strerror(-r));
	return r >= 0;
}

void drop_matches() {
	for(sd_bus_slot*& slot : match_slots)
		slot = sd_bus_slot_unref(slot);
}

// The matches follow the well-known name, so they outlive BlueZ restarts.
bool subscribe() {
	return add_match("type='signal',sender='org.freedesktop.DBus',path='/org/freedesktop/DBus',"
					 "interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='org.bluez'",
			   on_owner) &&
		add_match("type='signal',sender='org.bluez',path='/',"
				  "interface='org.freedesktop.DBus.ObjectManager',member='InterfacesAdded'",
			on_added) &&
		add_match("type='signal',sender='org.bluez',path='/',"
				  "interface='org.freedesktop.DBus.ObjectManager',member='InterfacesRemoved'",
			on_removed)
		// Media objects change often during playback, so only these interfaces are watched.
		&& add_match("type='signal',sender='org.bluez',interface='org.freedesktop.DBus.Properties',"
					 "member='PropertiesChanged',arg0='org.bluez.Adapter1'",
			   on_properties) &&
		add_match("type='signal',sender='org.bluez',interface='org.freedesktop.DBus.Properties',"
				  "member='PropertiesChanged',arg0='org.bluez.Device1'",
			on_properties) &&
		add_match("type='signal',sender='org.bluez',interface='org.freedesktop.DBus.Properties',"
				  "member='PropertiesChanged',arg0='org.bluez.Battery1'",
			on_properties);
}

void notify() {
	if(changes == Update::None)
		return;
	if(has_flag(changes, Update::Devices)) {
		devices.clear();
		for(const Entry& e : entries)
			if(e.name_size > 0 || e.is_paired)
				devices.push_back({
					.name         = e.get_name(),
					.address      = e.get_address(),
					.kind         = e.kind,
					.battery      = e.battery,
					.is_paired    = e.is_paired,
					.is_connected = e.is_connected,
					.is_busy      = e.is_busy,
				});
		ranges::sort(devices, [](const Device& a, const Device& b) {
			if(a.is_connected != b.is_connected)
				return a.is_connected;
			if(a.is_paired != b.is_paired)
				return a.is_paired;
			return a.name < b.name;
		});
	}
	const Update c{changes};
	changes = Update::None;
	if(listener)
		listener(c);
}

// Agent: registered only while a pairing started by connect() runs, and answering only BlueZ about that device.

bool is_pairing_target(sd_bus_message* m) {
	const char* sender{sd_bus_message_get_sender(m)};
	const char* path{};
	if(!sender || owner.data() != string_view{sender} || sd_bus_message_read(m, "o", &path) < 0)
		return false;
	const optional<Address> address{address_of(path)};
	return address && pairing != 0 && pack(string_view{address->data(), address->size()}) == pairing;
}

int reject(sd_bus_message* m) {
	return sd_bus_reply_method_errorf(m, "org.bluez.Error.Rejected", "not paired from here");
}

// Legacy devices without a display take one of the default PINs.
int on_request_pin(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	return is_pairing_target(m) ? sd_bus_reply_method_return(m, "s", "0000") : reject(m);
}

int on_request_accept(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	return is_pairing_target(m) ? sd_bus_reply_method_return(m, "") : reject(m);
}

int on_request_passkey(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	return reject(m);
}

int on_ignore(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	return sd_bus_reply_method_return(m, "");
}

constexpr sd_bus_vtable k_agent_vtable[]{
	SD_BUS_VTABLE_START(0),
	SD_BUS_METHOD("Release", "", "", on_ignore, 0),
	SD_BUS_METHOD("RequestPinCode", "o", "s", on_request_pin, 0),
	SD_BUS_METHOD("DisplayPinCode", "os", "", on_ignore, 0),
	SD_BUS_METHOD("RequestPasskey", "o", "u", on_request_passkey, 0),
	SD_BUS_METHOD("DisplayPasskey", "ouq", "", on_ignore, 0),
	SD_BUS_METHOD("RequestConfirmation", "ou", "", on_request_accept, 0),
	SD_BUS_METHOD("RequestAuthorization", "o", "", on_request_accept, 0),
	SD_BUS_METHOD("AuthorizeService", "os", "", on_request_accept, 0),
	SD_BUS_METHOD("Cancel", "", "", on_ignore, 0),
	SD_BUS_VTABLE_END,
};

bool register_agent(uint64_t address) {
	if(agent_slot)
		return false;
	if(sd_bus_add_object_vtable(bus, &agent_slot, k_agent_path, "org.bluez.Agent1", k_agent_vtable, nullptr) < 0)
		return false;
	pairing = address;
	// The capability makes BlueZ use "just works" pairing where it can, since there is no prompt to show a code.
	if(call("/org/bluez",
		   "org.bluez.AgentManager1",
		   "RegisterAgent",
		   on_action,
		   tag(),
		   0,
		   "os",
		   k_agent_path,
		   "NoInputNoOutput"))
		return true;
	drop_agent(false);
	return false;
}

void set_busy(Entry& e, bool is_busy) {
	assign(e.is_busy, is_busy, Update::Devices);
}

int on_connected(sd_bus_message* m, void* userdata, sd_bus_error* /*error*/) {
	if(!is_current(userdata))
		return 0;
	if(Entry * e{find_entry(userdata)})
		set_busy(*e, false);
	const sd_bus_error* e{sd_bus_message_get_error(m)};
	if(!e || sd_bus_error_has_names(e, "org.bluez.Error.AlreadyConnected", "org.bluez.Error.InProgress"))
		return 0;
	check_reply(m, "connecting");
	return 0;
}

bool send_connect(const Entry& e) {
	const Path path{device_path(e)};
	return call(path.data(),
		k_device_iface,
		"Connect",
		on_connected,
		tag(pack(e.get_address())),
		k_connect_timeout_us,
		"");
}

int on_paired(sd_bus_message* m, void* userdata, sd_bus_error* /*error*/) {
	if(!is_current(userdata))
		return 0;
	drop_agent(true);
	Entry* const        entry{find_entry(userdata)};
	const sd_bus_error* e{sd_bus_message_get_error(m)};
	if(e && !sd_bus_error_has_name(e, "org.bluez.Error.AlreadyExists")) {
		if(entry)
			set_busy(*entry, false);
		check_reply(m, "pairing");
		return 0;
	}
	if(!entry)
		return 0;
	// Trusted lets the device connect back on its own later.
	const Path path{device_path(*entry)};
	set_property(path.data(), k_device_iface, "Trusted", true, on_action, tag());
	if(!send_connect(*entry)) {
		set_busy(*entry, false);
		fail(Error::Failed);
	}
	return 0;
}

int on_disconnected(sd_bus_message* m, void* userdata, sd_bus_error* /*error*/) {
	if(!is_current(userdata))
		return 0;
	if(Entry * e{find_entry(userdata)})
		set_busy(*e, false);
	const sd_bus_error* e{sd_bus_message_get_error(m)};
	if(e && !sd_bus_error_has_name(e, "org.bluez.Error.NotConnected"))
		check_reply(m, "disconnecting");
	return 0;
}

int on_scan(sd_bus_message* m, void* userdata, sd_bus_error* /*error*/) {
	const sd_bus_error* e{sd_bus_message_get_error(m)};
	if(!is_current(userdata) || !e || sd_bus_error_has_name(e, "org.bluez.Error.InProgress"))
		return 0;
	stop_scan(false);
	check_reply(m, "scanning");
	return 0;
}

void on_scan_timeout() {
	if(!bus)
		return;
	stop_scan(true);
	notify();
}

int on_power(sd_bus_message* m, void* userdata, sd_bus_error* /*error*/);

bool send_power(bool is_enabled) {
	return set_property(adapter.data(), k_adapter_iface, "Powered", is_enabled, on_power, tag(is_enabled ? 1 : 0));
}

void on_power_retry() {
	if(!bus || adapter[0] == '\0' || send_power(true))
		return;
	fail(Error::Failed);
	notify();
}

int on_power(sd_bus_message* m, void* userdata, sd_bus_error* /*error*/) {
	const sd_bus_error* e{sd_bus_message_get_error(m)};
	if(!is_current(userdata) || !e)
		return 0;
	// BlueZ learns about a lifted rfkill block a moment after the kernel does.
	if(sd_bus_error_has_name(e, "org.bluez.Error.Blocked") && (reinterpret_cast<uintptr_t>(userdata) & 1) &&
		has_power_retry) {
		has_power_retry = false;
		Timer::cancel(power_timer);
		power_timer = Timer::push(k_power_retry_delay, on_power_retry, 0);
		return 0;
	}
	check_reply(m, "switching power");
	return 0;
}

// Lifts a soft block on every Bluetooth radio; returns false if a hardware switch holds one.
bool unblock_rfkill() {
	const int fd{open("/dev/rfkill", O_RDWR | O_CLOEXEC | O_NONBLOCK)};
	if(fd < 0) {
		Log::logger(Log::LogLevel::Warning, "Bluetooth: opening /dev/rfkill failed: {}", strerror(errno));
		return true;
	}
	bool         is_hard_blocked{};
	rfkill_event event{};
	while(read(fd, &event, sizeof(event)) >= static_cast<ssize_t>(RFKILL_EVENT_SIZE_V1))
		if(event.type == RFKILL_TYPE_BLUETOOTH && event.hard)
			is_hard_blocked = true;
	event = {.idx = 0, .type = RFKILL_TYPE_BLUETOOTH, .op = RFKILL_OP_CHANGE_ALL, .soft = 0, .hard = 0};
	if(!is_hard_blocked && write(fd, &event, RFKILL_EVENT_SIZE_V1) < 0)
		Log::logger(Log::LogLevel::Warning, "Bluetooth: lifting the rfkill block failed: {}", strerror(errno));
	close(fd);
	return !is_hard_blocked;
}

// Starts an action: returns the device, or nullptr after recording why there is none.
Entry* begin(string_view address) {
	if(!bus)
		return nullptr;
	error = Error::None;
	Entry* const e{find_entry(address)};
	if(!e) {
		fail(Error::NotFound);
		notify();
	}
	return e && !e->is_busy ? e : nullptr;
}

void finish() {
	if(bus)
		notify();
}

}

void start() {
	if(bus)
		return;
	int r{sd_bus_open_system(&bus)};
	if(r >= 0)
		sd_bus_set_description(bus, "tide-bluetooth");
	if(r >= 0 && !subscribe())
		r = -EIO;
	if(r >= 0)
		r = sd_bus_call_method_async(bus,
			nullptr,
			"org.freedesktop.DBus",
			"/org/freedesktop/DBus",
			"org.freedesktop.DBus",
			"GetNameOwner",
			on_probe,
			nullptr,
			"s",
			k_service);
	if(r >= 0)
		r = sd_bus_flush(bus);
	if(r < 0) {
		Log::logger(Log::LogLevel::Warning, "Bluetooth: connecting to the system bus failed: {}", strerror(-r));
		stop();
		return;
	}
	mark(Update::State);
}

void stop() {
	Timer::cancel(scan_timer);
	Timer::cancel(power_timer);
	drop_agent(false);
	drop_matches();
	bus = sd_bus_flush_close_unref(bus);
	clear_state();
	set_owner(nullptr);
	error   = Error::None;
	changes = Update::None;
	release(entries);
	release(devices);
#ifdef __GLIBC__
	malloc_trim(0);
#endif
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
	int r{};
	while((r = sd_bus_process(bus, nullptr)) > 0) {
	}
	if(r < 0) {
		Log::logger(Log::LogLevel::Warning, "Bluetooth: bus failed: {}", strerror(-r));
		stop();
		if(listener)
			listener(Update::State | Update::Devices);
		return;
	}
	notify();
}

void set_listener(void (*l)(Update)) {
	listener = l;
}

State get_state() {
	Status status{Status::Unavailable};
	if(bus && has_owner && adapter[0] != '\0')
		status = is_powered ? Status::On : Status::Off;
	return {.status = status, .is_scanning = is_scanning};
}

span<const Device> get_devices() {
	return devices;
}

Error get_error() {
	return error;
}

void set_enabled(bool is_enabled) {
	if(!bus || adapter[0] == '\0')
		return;
	error = Error::None;
	if(is_enabled && is_blocked && !unblock_rfkill())
		fail(Error::Blocked);
	else {
		has_power_retry = is_enabled;
		if(!send_power(is_enabled))
			fail(Error::Failed);
	}
	finish();
}

void refresh() {
	if(get_state().status != Status::On)
		return;
	error = Error::None;
	Timer::cancel(scan_timer);
	scan_timer = Timer::push(k_scan_duration, on_scan_timeout, 0);
	if(!is_scanning) {
		is_scanning = true;
		mark(Update::State);
		if(!call(adapter.data(), k_adapter_iface, "StartDiscovery", on_scan, tag(), 0, "")) {
			stop_scan(false);
			fail(Error::Failed);
		}
	}
	finish();
}

void connect(string_view address) {
	Entry* const e{begin(address)};
	if(!e)
		return;
	if(e->is_connected) {
		finish();
		return;
	}
	bool is_sent{};
	if(e->is_paired)
		is_sent = send_connect(*e);
	else if(const uint64_t key{pack(address)}; register_agent(key)) {
		// Discovery slows pairing down and is no longer needed.
		stop_scan(true);
		const Path path{device_path(*e)};
		is_sent = call(path.data(), k_device_iface, "Pair", on_paired, tag(key), k_pair_timeout_us, "");
		if(!is_sent)
			drop_agent(true);
	}
	if(is_sent)
		set_busy(*e, true);
	else
		fail(Error::Failed);
	finish();
}

void disconnect(string_view address) {
	Entry* const e{begin(address)};
	if(!e)
		return;
	const Path path{device_path(*e)};
	if(call(path.data(), k_device_iface, "Disconnect", on_disconnected, tag(pack(address)), 0, ""))
		set_busy(*e, true);
	else
		fail(Error::Failed);
	finish();
}

void forget(string_view address) {
	Entry* const e{begin(address)};
	if(!e)
		return;
	const Path path{device_path(*e)};
	if(!call(adapter.data(), k_adapter_iface, "RemoveDevice", on_action, tag(), 0, "o", path.data()))
		fail(Error::Failed);
	finish();
}

}
