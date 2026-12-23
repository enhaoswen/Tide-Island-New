#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include <systemd/sd-bus.h>

#include "backend/wifi/backends.hpp"
#include "backend/wifi/detail.hpp"
#include "utils/log.hpp"

using namespace std;
using namespace std::chrono;

namespace Wifi::Nm {

namespace {

using namespace Detail;

constexpr const char* k_service{"org.freedesktop.NetworkManager"};
constexpr const char* k_root_path{"/org/freedesktop"};
constexpr const char* k_manager_path{"/org/freedesktop/NetworkManager"};
constexpr const char* k_manager_iface{"org.freedesktop.NetworkManager"};
constexpr const char* k_device_iface{"org.freedesktop.NetworkManager.Device"};
constexpr const char* k_wireless_iface{"org.freedesktop.NetworkManager.Device.Wireless"};
constexpr const char* k_ap_iface{"org.freedesktop.NetworkManager.AccessPoint"};
constexpr const char* k_connection_iface{"org.freedesktop.NetworkManager.Settings.Connection"};
using DBus::k_props_iface;
constexpr const char* k_object_manager_iface{"org.freedesktop.DBus.ObjectManager"};

// NetworkManager numbers its objects; only the number is kept, and the path is rebuilt when needed.
constexpr string_view k_device_prefix{"/org/freedesktop/NetworkManager/Devices/"};
constexpr string_view k_ap_prefix{"/org/freedesktop/NetworkManager/AccessPoint/"};
constexpr string_view k_connection_prefix{"/org/freedesktop/NetworkManager/Settings/"};

// NMDeviceState
constexpr uint32_t k_state_unmanaged{10};
constexpr uint32_t k_state_unavailable{20};
constexpr uint32_t k_state_prepare{40};
constexpr uint32_t k_state_activated{100};
constexpr uint32_t k_state_failed{120};

// NMDeviceStateReason
constexpr uint32_t k_reason_no_secrets{7};
constexpr uint32_t k_reason_supplicant_disconnect{8};
constexpr uint32_t k_reason_ssid_not_found{53};

// NM80211ApFlags and NM80211ApSecurityFlags
constexpr uint32_t k_ap_privacy{0x1};
constexpr uint32_t k_key_mgmt_psk{0x100};
constexpr uint32_t k_key_mgmt_8021x{0x200};
constexpr uint32_t k_key_mgmt_sae{0x400};
constexpr uint32_t k_key_mgmt_owe{0x800};
constexpr uint32_t k_key_mgmt_owe_tm{0x1000};
constexpr uint32_t k_key_mgmt_eap_suite_b{0x2000};

// Ap::raw_security: bit 0 privacy, bits 1-6 WPA and bits 7-12 RSN key management, both as the six key
// management bits of NM80211ApSecurityFlags.
constexpr uint16_t k_raw_privacy{0x1};
constexpr int      k_raw_wpa_shift{1};
constexpr int      k_raw_rsn_shift{7};
constexpr uint16_t k_raw_key_mgmt_mask{0x3f};

constexpr auto k_early_update{2s};
constexpr auto k_early_limit{4s};

constexpr array<const char*, 4> k_property_ifaces{k_manager_iface, k_device_iface, k_wireless_iface, k_ap_iface};

using Path = array<char, 64>;

bool     is_radio_enabled{};
bool     is_hardware_enabled{};
uint32_t device{}; // 0 while there is no Wi-Fi device
uint32_t device_state{};
int64_t  last_scan{};
uint32_t created{}; // profile added by the connect() in flight, deleted again if it fails

steady_clock::time_point scan_started{};

uint32_t parse_id(string_view path, string_view prefix) {
	if(!path.starts_with(prefix))
		return 0;
	path.remove_prefix(prefix.size());
	uint32_t id{};
	const auto [end, ec]{from_chars(path.data(), path.data() + path.size(), id)};
	return ec == errc{} && end == path.data() + path.size() ? id : 0;
}

Path make_path(string_view prefix, uint32_t id) {
	Path out{};
	if(id == 0)
		out[0] = '/';
	else
		format_to_n(out.data(), out.size() - 1, "{}{}", prefix, id);
	return out;
}

uint16_t with_key_mgmt(uint16_t raw, int shift, uint32_t flags) {
	const auto bits{static_cast<uint16_t>(flags >> 8 & k_raw_key_mgmt_mask)};
	return static_cast<uint16_t>((raw & ~(k_raw_key_mgmt_mask << shift)) | bits << shift);
}

uint32_t key_mgmt_flags(uint16_t raw) {
	return static_cast<uint32_t>((raw >> k_raw_wpa_shift | raw >> k_raw_rsn_shift) & k_raw_key_mgmt_mask) << 8;
}

Security security_of(uint16_t raw) {
	const uint32_t key_mgmt{key_mgmt_flags(raw)};
	if(key_mgmt & (k_key_mgmt_8021x | k_key_mgmt_eap_suite_b))
		return Security::Enterprise;
	if(key_mgmt & (k_key_mgmt_psk | k_key_mgmt_sae))
		return Security::Personal;
	if((raw & k_raw_privacy) && key_mgmt == 0)
		return Security::Wep;
	return Security::Open;
}

const char* key_mgmt_of(uint16_t raw) {
	const uint32_t key_mgmt{key_mgmt_flags(raw)};
	if((key_mgmt & k_key_mgmt_sae) && !(key_mgmt & k_key_mgmt_psk))
		return "sae";
	if(key_mgmt & k_key_mgmt_psk)
		return "wpa-psk";
	if(key_mgmt & (k_key_mgmt_owe | k_key_mgmt_owe_tm))
		return "owe";
	return nullptr;
}

Error to_error(const sd_bus_error* e) {
	if(sd_bus_error_has_names(e,
		   "org.freedesktop.NetworkManager.PermissionDenied",
		   "org.freedesktop.NetworkManager.Settings.PermissionDenied"))
		return Error::Denied;
	if(sd_bus_error_has_name(e, "org.freedesktop.NetworkManager.Settings.Connection.InvalidProperty") && e->message &&
		strstr(e->message, "psk"))
		return Error::WrongPassword;
	return to_common_error(e);
}

int read_path_id(sd_bus_message* m, string_view prefix, uint32_t& out) {
	string_view path{};
	const int   r{read_string(m, 'o', path)};
	if(r >= 0)
		out = parse_id(path, prefix);
	return r;
}

int read_ssid(sd_bus_message* m, Ssid& out) {
	int r{sd_bus_message_enter_container(m, SD_BUS_TYPE_VARIANT, "ay")};
	if(r < 0)
		return r;
	const void* data{};
	size_t      size{};
	r = sd_bus_message_read_array(m, 'y', &data, &size);
	if(r < 0)
		return r;
	out.set({static_cast<const char*>(data), size});
	return sd_bus_message_exit_container(m);
}

int on_settings(sd_bus_message* m, void* userdata, sd_bus_error* /*error*/) {
	if(!is_current(userdata) || sd_bus_message_is_method_error(m, nullptr))
		return 0;

	Ssid      ssid{};
	bool      is_wifi{};
	const int r{read_ifaces(m, [&](string_view section, sd_bus_message* msg) {
		if(section == "connection")
			return read_dict(msg, [&](string_view key, sd_bus_message* value) -> optional<int> {
				if(key != "type")
					return nullopt;
				string_view type{};
				const int   rr{read_string(value, 's', type)};
				is_wifi = type == "802-11-wireless";
				return rr;
			});
		if(section == "802-11-wireless")
			return read_dict(msg, [&](string_view key, sd_bus_message* value) -> optional<int> {
				if(key != "ssid")
					return nullopt;
				return read_ssid(value, ssid);
			});
		return sd_bus_message_skip(msg, "a{sv}");
	})};
	if(r < 0)
		return 0;

	const uint32_t id{value_of(userdata)};
	const auto     it{ranges::find(saved, id, &Saved::id)};
	if(!is_wifi || ssid.size == 0) {
		if(it != saved.end()) {
			saved.erase(it);
			mark(Update::Networks);
		}
		return 0;
	}
	if(it == saved.end())
		saved.push_back({.id = id, .ssid = ssid, .security = {}});
	else if(it->ssid != ssid)
		it->ssid = ssid;
	else
		return 0;
	mark(Update::Networks);
	return 0;
}

void load_settings(uint32_t id) {
	static_cast<void>(
		call(make_path(k_connection_prefix, id).data(), k_connection_iface, "GetSettings", on_settings, tag(id), ""));
}

// Reads one interface's a{sv}, from GetManagedObjects, InterfacesAdded or PropertiesChanged.
int read_props(sd_bus_message* m, string_view path, string_view iface) {
	if(iface == k_manager_iface && path == k_manager_path) {
		return read_dict(m, [](string_view key, sd_bus_message* msg) -> optional<int> {
			bool value{};
			int  r{};
			if(key == "WirelessEnabled") {
				r = read_bool(msg, value);
				assign(is_radio_enabled, value, Update::State);
				if(!value)
					stop_scan();
			} else if(key == "WirelessHardwareEnabled") {
				r = read_bool(msg, value);
				assign(is_hardware_enabled, value, Update::State);
			} else {
				return nullopt;
			}
			return r;
		});
	}

	if(iface == k_device_iface) {
		if(const uint32_t id{parse_id(path, k_device_prefix)}; id == 0 || id != device)
			return sd_bus_message_skip(m, "a{sv}");
		return read_dict(m, [](string_view key, sd_bus_message* msg) -> optional<int> {
			if(key != "State")
				return nullopt;
			uint32_t  state{};
			const int r{sd_bus_message_read(msg, "v", "u", &state)};
			assign(device_state, state, Update::State);
			return r;
		});
	}

	if(iface == k_wireless_iface) {
		const uint32_t id{parse_id(path, k_device_prefix)};
		if(id != 0 && device == 0) {
			device = id;
			mark(Update::State);
		}
		if(id == 0 || id != device)
			return sd_bus_message_skip(m, "a{sv}");
		return read_dict(m, [](string_view key, sd_bus_message* msg) -> optional<int> {
			int r{};
			if(key == "ActiveAccessPoint") {
				uint32_t ap{};
				r = read_path_id(msg, k_ap_prefix, ap);
				assign(active, ap, Update::State | Update::Networks);
			} else if(key == "LastScan") {
				int64_t at{};
				r = sd_bus_message_read(msg, "v", "x", &at);
				if(r >= 0 && at != last_scan) {
					last_scan = at;
					// On top of iwd, NetworkManager updates LastScan once the scan is accepted and never when it
					// ends, so an early update may be the only one: it shortens the wait instead of ending it.
					if(steady_clock::now() - scan_started >= k_early_update)
						stop_scan();
					else if(is_scanning)
						limit_scan(k_early_limit);
				}
			} else {
				return nullopt;
			}
			return r;
		});
	}

	if(iface == k_ap_iface) {
		const uint32_t id{parse_id(path, k_ap_prefix)};
		if(id == 0)
			return sd_bus_message_skip(m, "a{sv}");
		Ap* ap{find_ap(id)};
		if(!ap)
			ap = &aps.emplace_back(Ap{.id = id, .ssid = {}, .strength = 0, .security = {}, .raw_security = 0});
		const Update u{id == active ? Update::State | Update::Networks : Update::Networks};
		const int    r{read_dict(m, [&](string_view key, sd_bus_message* msg) -> optional<int> {
			int      rr{};
			uint32_t flags{};
			if(key == "Ssid") {
				Ssid ssid{};
				rr = read_ssid(msg, ssid);
				assign(ap->ssid, ssid, u);
			} else if(key == "Strength") {
				uint8_t strength{};
				rr = sd_bus_message_read(msg, "v", "y", &strength);
				assign(ap->strength, strength, u);
			} else if(key == "Flags") {
				rr = sd_bus_message_read(msg, "v", "u", &flags);
				const uint16_t privacy{(flags & k_ap_privacy) ? k_raw_privacy : uint16_t{}};
				assign(ap->raw_security, static_cast<uint16_t>((ap->raw_security & ~k_raw_privacy) | privacy), u);
			} else if(key == "WpaFlags") {
				rr = sd_bus_message_read(msg, "v", "u", &flags);
				assign(ap->raw_security, with_key_mgmt(ap->raw_security, k_raw_wpa_shift, flags), u);
			} else if(key == "RsnFlags") {
				rr = sd_bus_message_read(msg, "v", "u", &flags);
				assign(ap->raw_security, with_key_mgmt(ap->raw_security, k_raw_rsn_shift, flags), u);
			} else {
				return nullopt;
			}
			return rr;
		})};
		ap->security = security_of(ap->raw_security);
		return r;
	}

	if(iface == k_connection_iface) {
		if(const uint32_t id{parse_id(path, k_connection_prefix)}; id != 0)
			load_settings(id);
	}
	return sd_bus_message_skip(m, "a{sv}");
}

// Reads an object's a{sa{sv}}. A device's State may come before the Wireless interface that marks it as the
// Wi-Fi device, so it is applied once the whole object has been read.
int read_object(sd_bus_message* m, string_view path) {
	const uint32_t     device_id{parse_id(path, k_device_prefix)};
	optional<uint32_t> state{};
	const int          r{read_ifaces(m, [&](string_view iface, sd_bus_message* msg) {
		if(device_id != 0 && iface == k_device_iface)
			return read_dict(msg, [&](string_view key, sd_bus_message* value) -> optional<int> {
				if(key != "State")
					return nullopt;
				uint32_t  s{};
				const int rr{sd_bus_message_read(value, "v", "u", &s)};
				state = s;
				return rr;
			});
		return read_props(msg, path, iface);
	})};
	if(r >= 0 && device_id != 0 && device_id == device && state)
		assign(device_state, *state, Update::State);
	return r;
}

int on_objects(sd_bus_message* m, void* userdata, sd_bus_error* /*error*/) {
	if(!is_current(userdata) || check_objects_reply(m))
		return 0;
	if(const int r{read_objects(m, read_object)}; r < 0)
		Log::logger(Log::LogLevel::Warning, "Wifi: malformed NetworkManager objects: {}", strerror(-r));
	if(device == 0)
		Log::logger(Log::LogLevel::Debug, "Wifi: NetworkManager has no Wi-Fi device");
	return 0;
}

int on_added(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	const char* path{};
	if(sd_bus_message_read(m, "o", &path) >= 0)
		static_cast<void>(read_object(m, path));
	return 0;
}

int on_removed(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	const char* raw_path{};
	if(sd_bus_message_read(m, "o", &raw_path) < 0 || sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "s") < 0)
		return 0;
	const string_view path{raw_path};
	const char*       iface{};
	while(sd_bus_message_read(m, "s", &iface) > 0) {
		const string_view i{iface};
		if(i == k_ap_iface) {
			const uint32_t id{parse_id(path, k_ap_prefix)};
			if(erase_if(aps, [id](const Ap& ap) { return ap.id == id; }) > 0)
				mark(Update::Networks);
			if(active == id)
				assign(active, uint32_t{}, Update::State);
		} else if(i == k_connection_iface) {
			const uint32_t id{parse_id(path, k_connection_prefix)};
			if(erase_if(saved, [id](const Saved& s) { return s.id == id; }) > 0)
				mark(Update::Networks);
			if(created == id)
				created = 0;
		} else if(i == k_wireless_iface && device != 0 && parse_id(path, k_device_prefix) == device) {
			Log::logger(Log::LogLevel::Debug, "Wifi: Wi-Fi device removed");
			reload();
			return 0;
		}
	}
	return 0;
}

int on_properties(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	const char* iface{};
	if(const char* path{sd_bus_message_get_path(m)}; path && sd_bus_message_read(m, "s", &iface) >= 0)
		static_cast<void>(read_props(m, path, iface));
	return 0;
}

Error error_of(uint32_t reason) {
	switch(reason) {
		case k_reason_no_secrets:
		case k_reason_supplicant_disconnect:
			return Error::WrongPassword;
		case k_reason_ssid_not_found:
			return Error::NotFound;
		default:
			return Error::Failed;
	}
}

int on_device_state(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	const char* path{sd_bus_message_get_path(m)};
	uint32_t    state{};
	uint32_t    old_state{};
	uint32_t    reason{};
	if(device == 0 || !path || parse_id(path, k_device_prefix) != device ||
		sd_bus_message_read(m, "uuu", &state, &old_state, &reason) < 0)
		return 0;

	if(state == k_state_activated) {
		is_requested = false;
		created      = 0;
	} else if(state == k_state_failed) {
		if(is_requested) {
			Log::logger(Log::LogLevel::Warning, "Wifi: connection failed, reason {}", reason);
			fail(error_of(reason));
		}
		if(created != 0)
			static_cast<void>(call(make_path(k_connection_prefix, created).data(),
				k_connection_iface,
				"Delete",
				nullptr,
				nullptr,
				""));
		is_requested = false;
		created      = 0;
	}
	return 0;
}

int on_connection_updated(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	if(const char* path{sd_bus_message_get_path(m)})
		if(const uint32_t id{parse_id(path, k_connection_prefix)}; id != 0)
			load_settings(id);
	return 0;
}

int on_scan(sd_bus_message* m, void* userdata, sd_bus_error* /*error*/) {
	// NetworkManager refuses scans it considers too frequent; that is not worth reporting.
	if(is_current(userdata) && sd_bus_message_is_method_error(m, nullptr))
		stop_scan();
	return 0;
}

int on_added_connection(sd_bus_message* m, void* userdata, sd_bus_error* /*error*/) {
	if(!is_current(userdata))
		return 0;
	if(check_reply(m, "AddAndActivateConnection")) {
		is_requested = false;
		return 0;
	}
	const char* path{};
	const char* active_connection{};
	if(sd_bus_message_read(m, "oo", &path, &active_connection) >= 0)
		created = parse_id(path, k_connection_prefix);
	return 0;
}

bool subscribe() {
	if(!add_match("type='signal',sender='org.freedesktop.NetworkManager',path='/org/freedesktop',"
				  "interface='org.freedesktop.DBus.ObjectManager',member='InterfacesAdded'",
		   on_added) ||
		!add_match("type='signal',sender='org.freedesktop.NetworkManager',path='/org/freedesktop',"
				   "interface='org.freedesktop.DBus.ObjectManager',member='InterfacesRemoved'",
			on_removed) ||
		!add_match("type='signal',sender='org.freedesktop.NetworkManager',"
				   "interface='org.freedesktop.NetworkManager.Device',member='StateChanged'",
			on_device_state) ||
		!add_match("type='signal',sender='org.freedesktop.NetworkManager',"
				   "interface='org.freedesktop.NetworkManager.Settings.Connection',member='Updated'",
			on_connection_updated))
		return false;

	// One rule per interface, so property changes of IP configs, statistics and the like never wake the island.
	for(const char* iface : k_property_ifaces) {
		const string rule{format("type='signal',sender='org.freedesktop.NetworkManager',"
								 "interface='org.freedesktop.DBus.Properties',member='PropertiesChanged',arg0='{}'",
			iface)};
		if(!add_match(rule.c_str(), on_properties))
			return false;
	}
	return true;
}

void load() {
	static_cast<void>(call(k_root_path, k_object_manager_iface, "GetManagedObjects", on_objects, tag(), ""));
}

void reset() {
	is_radio_enabled    = false;
	is_hardware_enabled = false;
	device              = 0;
	device_state        = 0;
	last_scan           = 0;
	scan_started        = {};
	created             = 0;
}

Status get_status() {
	if(device == 0 || device_state <= k_state_unmanaged)
		return Status::Unavailable;
	if(!is_radio_enabled || !is_hardware_enabled || device_state == k_state_unavailable)
		return Status::Off;
	if(device_state >= k_state_prepare && device_state < k_state_activated)
		return Status::Connecting;
	if(device_state == k_state_activated)
		return Status::Connected;
	return Status::Disconnected;
}

bool set_enabled(bool is_enabled) {
	return call(k_manager_path,
		k_props_iface,
		"Set",
		on_action,
		tag(),
		"ssv",
		k_manager_iface,
		"WirelessEnabled",
		"b",
		static_cast<int>(is_enabled));
}

bool scan() {
	if(device == 0)
		return false;
	scan_started = steady_clock::now();
	return call(make_path(k_device_prefix, device).data(), k_wireless_iface, "RequestScan", on_scan, tag(), "a{sv}", 0);
}

bool forget(const Saved& s) {
	return call(make_path(k_connection_prefix, s.id).data(), k_connection_iface, "Delete", on_action, tag(), "");
}

bool add_and_activate(const Ap& ap, string_view password) {
	const char* const key_mgmt{key_mgmt_of(ap.raw_security)};
	const string      psk{password};
	sd_bus_message*   m{new_call(k_manager_path, k_manager_iface, "AddAndActivateConnection")};

	int r{m ? sd_bus_message_open_container(m, SD_BUS_TYPE_ARRAY, "{sa{sv}}") : -ENOMEM};
	if(r >= 0)
		r = sd_bus_message_open_container(m, SD_BUS_TYPE_DICT_ENTRY, "sa{sv}");
	if(r >= 0)
		r = sd_bus_message_append(m, "s", "802-11-wireless");
	if(r >= 0)
		r = sd_bus_message_open_container(m, SD_BUS_TYPE_ARRAY, "{sv}");
	if(r >= 0)
		r = sd_bus_message_open_container(m, SD_BUS_TYPE_DICT_ENTRY, "sv");
	if(r >= 0)
		r = sd_bus_message_append(m, "s", "ssid");
	if(r >= 0)
		r = sd_bus_message_open_container(m, SD_BUS_TYPE_VARIANT, "ay");
	if(r >= 0)
		r = sd_bus_message_append_array(m, 'y', ap.ssid.bytes.data(), ap.ssid.size);
	for(int i{}; i < 4 && r >= 0; ++i)
		r = sd_bus_message_close_container(m);
	if(key_mgmt && r >= 0) {
		r = sd_bus_message_open_container(m, SD_BUS_TYPE_DICT_ENTRY, "sa{sv}");
		if(r >= 0)
			r = sd_bus_message_append(m, "s", "802-11-wireless-security");
		if(r >= 0)
			r = sd_bus_message_open_container(m, SD_BUS_TYPE_ARRAY, "{sv}");
		if(r >= 0)
			r = sd_bus_message_append(m, "{sv}", "key-mgmt", "s", key_mgmt);
		if(r >= 0 && !psk.empty())
			r = sd_bus_message_append(m, "{sv}", "psk", "s", psk.c_str());
		for(int i{}; i < 2 && r >= 0; ++i)
			r = sd_bus_message_close_container(m);
	}
	if(r >= 0)
		r = sd_bus_message_close_container(m);
	if(r >= 0)
		r = sd_bus_message_append(m,
			"oo",
			make_path(k_device_prefix, device).data(),
			make_path(k_ap_prefix, ap.id).data());
	if(r < 0)
		m = sd_bus_message_unref(m);
	return send(m, on_added_connection, tag(), "AddAndActivateConnection");
}

bool connect(const Ap* ap, const Saved* s, string_view password) {
	if(device == 0)
		return false;
	if(s)
		return call(k_manager_path,
			k_manager_iface,
			"ActivateConnection",
			on_action,
			tag(),
			"ooo",
			make_path(k_connection_prefix, s->id).data(),
			make_path(k_device_prefix, device).data(),
			"/");

	for(const Saved& old : saved)
		if(old.ssid == ap->ssid)
			static_cast<void>(forget(old));
	return add_and_activate(*ap, password);
}

bool disconnect() {
	return device != 0 &&
		call(make_path(k_device_prefix, device).data(), k_device_iface, "Disconnect", on_action, tag(), "");
}

}

const Detail::Backend k_backend{
	.name        = "NetworkManager",
	.service     = k_service,
	.subscribe   = subscribe,
	.load        = load,
	.reset       = reset,
	.flush       = nullptr,
	.get_status  = get_status,
	.to_error    = to_error,
	.set_enabled = set_enabled,
	.scan        = scan,
	.connect     = connect,
	.disconnect  = disconnect,
	.forget      = forget,
};

}
