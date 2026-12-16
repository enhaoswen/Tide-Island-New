#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string_view>
#include <system_error>
#include <utility>

#include <systemd/sd-bus.h>

#include "backend/wifi/backends.hpp"
#include "backend/wifi/detail.hpp"
#include "utils/log.hpp"

using namespace std;

namespace Wifi::Iwd {

namespace {

using namespace Detail;

constexpr const char* k_service{"net.connman.iwd"};
constexpr const char* k_root_path{"/"};
constexpr const char* k_manager_path{"/net/connman/iwd"};
constexpr const char* k_agent_manager_iface{"net.connman.iwd.AgentManager"};
constexpr const char* k_adapter_iface{"net.connman.iwd.Adapter"};
constexpr const char* k_device_iface{"net.connman.iwd.Device"};
constexpr const char* k_station_iface{"net.connman.iwd.Station"};
constexpr const char* k_network_iface{"net.connman.iwd.Network"};
constexpr const char* k_known_iface{"net.connman.iwd.KnownNetwork"};
constexpr const char* k_agent_iface{"net.connman.iwd.Agent"};
constexpr const char* k_props_iface{"org.freedesktop.DBus.Properties"};
constexpr const char* k_object_manager_iface{"org.freedesktop.DBus.ObjectManager"};
constexpr const char* k_agent_path{"/org/tide/island/wifi/agent"};

// iwd answers Connect only once the link is up, DHCP included, which may take 30 s per access point.
constexpr uint64_t k_connect_timeout_us{120'000'000};

// The longest WPA passphrase; iwd rejects anything longer.
constexpr size_t k_passphrase_max{63};

constexpr array<pair<string_view, Security>, 4> k_types{{
	{"open", Security::Open},
	{"psk", Security::Personal},
	{"8021x", Security::Enterprise},
	{"wep", Security::Wep},
}};

// Station.State
enum class Link : uint8_t {
	Disconnected,
	Connecting,
	Connected,
};

// A device is /net/connman/iwd/<phy>/<index>; its networks append /<SSID in hex>_<type>, so at most 64 + 6 more.
using Path = array<char, 128>;

Path     device{}; // empty while there is no device
bool     is_powered{};
bool     has_station{}; // the device is in station mode
Link     link{};
uint32_t next_id{1};
bool     is_order_wanted{}; // signal strengths need a GetOrderedNetworks
bool     is_order_pending{};

sd_bus_slot*                      agent_slot{};
bool                              is_agent_registered{};
array<char, k_passphrase_max + 1> passphrase{};
Path                              target{}; // network the passphrase is for
Security                          target_security{};
uint32_t                          connect_serial{};

string_view view(const Path& p) {
	return p.data();
}

string_view parent_of(string_view path) {
	const size_t slash{path.rfind('/')};
	return slash == string_view::npos ? string_view{} : path.substr(0, slash);
}

optional<Security> security_of(string_view type) {
	const auto it{ranges::find(k_types, type, &pair<string_view, Security>::first)};
	return it == k_types.end() ? nullopt : optional{it->second};
}

string_view type_of(Security security) {
	const auto it{ranges::find(k_types, security, &pair<string_view, Security>::second)};
	return it == k_types.end() ? string_view{} : it->first;
}

// Splits <parent>/<SSID in hex>_<type>, the path of a network or a known network.
optional<pair<Ssid, Security>> parse_network(string_view path, string_view parent) {
	if(parent.empty() || parent_of(path) != parent)
		return nullopt;
	path.remove_prefix(parent.size() + 1);
	const size_t sep{path.rfind('_')};
	if(sep == string_view::npos)
		return nullopt;
	const string_view hex{path.substr(0, sep)};
	const optional    security{security_of(path.substr(sep + 1))};
	array<char, 32>   bytes{};
	if(!security || hex.empty() || hex.size() % 2 != 0 || hex.size() / 2 > bytes.size())
		return nullopt;
	for(size_t i{}; i < hex.size() / 2; ++i) {
		uint8_t byte{};
		const auto [end, ec]{from_chars(hex.data() + 2 * i, hex.data() + 2 * i + 2, byte, 16)};
		if(ec != errc{} || end != hex.data() + 2 * i + 2)
			return nullopt;
		bytes[i] = static_cast<char>(byte);
	}
	Ssid ssid{};
	ssid.set({bytes.data(), hex.size() / 2});
	return pair{ssid, *security};
}

Path make_network_path(string_view parent, const Ssid& ssid, Security security) {
	constexpr string_view k_digits{"0123456789abcdef"};
	const string_view     type{type_of(security)};
	Path                  out{};
	if(parent.size() + 1 + size_t{ssid.size} * 2 + 1 + type.size() >= out.size())
		return out;
	char* it{ranges::copy(parent, out.data()).out};
	*it++ = '/';
	for(const char c : ssid.get()) {
		*it++ = k_digits[static_cast<uint8_t>(c) >> 4];
		*it++ = k_digits[static_cast<uint8_t>(c) & 0xf];
	}
	*it++ = '_';
	ranges::copy(type, it);
	return out;
}

Path network_path(const Ap& ap) {
	return make_network_path(view(device), ap.ssid, ap.security);
}

// Makes path the device if there is none yet; returns true if path is the device.
bool is_device(string_view path) {
	if(path.empty())
		return false;
	if(device[0] == '\0' && path.size() < device.size()) {
		ranges::copy(path, device.data());
		mark(Update::State);
	}
	return path == view(device);
}

Ap& add_network(const Ssid& ssid, Security security) {
	const auto it{ranges::find_if(aps, [&](const Ap& ap) { return ap.ssid == ssid && ap.security == security; })};
	if(it != aps.end())
		return *it;
	is_order_wanted = true;
	mark(Update::Networks);
	return aps.emplace_back(Ap{.id = next_id++, .ssid = ssid, .strength = 0, .security = security, .raw_security = 0});
}

Link link_of(string_view state) {
	if(state == "connected" || state == "roaming")
		return Link::Connected;
	if(state == "connecting")
		return Link::Connecting;
	return Link::Disconnected;
}

// Signal strength in 1/100 dBm to percent, as NetworkManager computes it.
uint8_t quality_of(int16_t level) {
	const int dbm{clamp(level / 100, -100, -40)};
	return static_cast<uint8_t>(100 - abs(dbm + 40) * 100 / 60);
}

Error to_error(const sd_bus_error* e) {
	if(sd_bus_error_has_name(e, "net.connman.iwd.PermissionDenied"))
		return Error::Denied;
	if(sd_bus_error_has_names(e, "net.connman.iwd.InvalidFormat", "net.connman.iwd.NotConfigured"))
		return Error::WrongPassword;
	if(sd_bus_error_has_name(e, "net.connman.iwd.NotSupported"))
		return Error::Unsupported;
	if(sd_bus_error_has_name(e, "net.connman.iwd.NotFound"))
		return Error::NotFound;
	return to_common_error(e);
}

void drop_agent(bool should_unregister) {
	if(should_unregister && is_agent_registered)
		static_cast<void>(
			call(k_manager_path, k_agent_manager_iface, "UnregisterAgent", nullptr, nullptr, "o", k_agent_path));
	agent_slot          = sd_bus_slot_unref(agent_slot);
	is_agent_registered = false;
	explicit_bzero(passphrase.data(), passphrase.size());
	target = {};
}

int on_request_passphrase(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	const char* sender{sd_bus_message_get_sender(m)};
	const char* network{};
	if(!sender || get_owner() != sender || sd_bus_message_read(m, "o", &network) < 0)
		return sd_bus_reply_method_errorf(m, SD_BUS_ERROR_ACCESS_DENIED, "only iwd may ask");
	if(passphrase[0] == '\0' || view(target) != network)
		return sd_bus_reply_method_errorf(m, "net.connman.iwd.Agent.Error.Canceled", "no passphrase for this network");
	return sd_bus_reply_method_return(m, "s", passphrase.data());
}

int on_agent_cancel(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	return sd_bus_reply_method_return(m, "");
}

int on_agent_release(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	is_agent_registered = false;
	return sd_bus_reply_method_return(m, "");
}

constexpr sd_bus_vtable k_agent_vtable[]{
	SD_BUS_VTABLE_START(0),
	SD_BUS_METHOD("Release", "", "", on_agent_release, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD("RequestPassphrase", "o", "s", on_request_passphrase, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD("Cancel", "s", "", on_agent_cancel, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_VTABLE_END,
};

int on_agent_registered(sd_bus_message* m, void* userdata, sd_bus_error* /*error*/) {
	const sd_bus_error* e{sd_bus_message_get_error(m)};
	if(is_current(userdata) && e && !sd_bus_error_has_name(e, "net.connman.iwd.AlreadyExists")) {
		is_agent_registered = false;
		Log::logger(Log::LogLevel::Warning,
			"Wifi: registering the iwd agent failed: {}",
			e->message ? e->message : e->name);
	}
	return 0;
}

// The agent lives only while a connect() with a password is in flight, so it never answers for other clients.
bool register_agent(const Path& network, string_view password) {
	if(!agent_slot) {
		if(const int r{
			   sd_bus_add_object_vtable(bus, &agent_slot, k_agent_path, k_agent_iface, k_agent_vtable, nullptr)};
			r < 0) {
			Log::logger(Log::LogLevel::Warning, "Wifi: exporting the iwd agent failed: {}", strerror(-r));
			return false;
		}
	}
	if(!is_agent_registered) {
		is_agent_registered =
			call(k_manager_path, k_agent_manager_iface, "RegisterAgent", on_agent_registered, tag(), "o", k_agent_path);
		if(!is_agent_registered)
			return false;
	}
	explicit_bzero(passphrase.data(), passphrase.size());
	ranges::copy(password, passphrase.data());
	target = network;
	return true;
}

int read_props(sd_bus_message* m, string_view path, string_view iface) {
	if(iface == k_device_iface) {
		if(!is_device(path))
			return sd_bus_message_skip(m, "a{sv}");
		return read_dict(m, [](string_view key, sd_bus_message* msg) -> optional<int> {
			if(key != "Powered")
				return nullopt;
			bool      value{};
			const int r{read_bool(msg, value)};
			assign(is_powered, value, Update::State);
			if(!value)
				assign(is_scanning, false, Update::State);
			return r;
		});
	}

	if(iface == k_station_iface) {
		if(!is_device(path))
			return sd_bus_message_skip(m, "a{sv}");
		assign(has_station, true, Update::State);
		return read_dict(m, [](string_view key, sd_bus_message* msg) -> optional<int> {
			string_view value{};
			int         r{};
			if(key == "State") {
				r = read_string(msg, 's', value);
				assign(link, link_of(value), Update::State);
			} else if(key == "ConnectedNetwork") {
				r = read_string(msg, 'o', value);
				const auto     network{parse_network(value, view(device))};
				const uint32_t id{network ? add_network(network->first, network->second).id : 0};
				assign(active, id, Update::State | Update::Networks);
			} else if(key == "Scanning") {
				bool is_on{};
				r = read_bool(msg, is_on);
				if(is_scanning && !is_on)
					is_order_wanted = true;
				assign(is_scanning, is_on, Update::State);
			} else {
				return nullopt;
			}
			return r;
		});
	}

	if(iface == k_network_iface) {
		if(is_device(parent_of(path)))
			if(const auto network{parse_network(path, view(device))})
				static_cast<void>(add_network(network->first, network->second));
	} else if(iface == k_known_iface) {
		if(const auto network{parse_network(path, k_manager_path)}; network &&
			!ranges::any_of(saved,
				[&](const Saved& s) { return s.ssid == network->first && s.security == network->second; })) {
			saved.push_back({.id = 0, .ssid = network->first, .security = network->second});
			mark(Update::Networks);
		}
	}
	return sd_bus_message_skip(m, "a{sv}");
}

int read_object(sd_bus_message* m, string_view path) {
	return read_ifaces(m, [path](string_view iface, sd_bus_message* msg) { return read_props(msg, path, iface); });
}

int on_objects(sd_bus_message* m, void* userdata, sd_bus_error* /*error*/) {
	if(!is_current(userdata) || check_objects_reply(m))
		return 0;
	if(const int r{read_objects(m, read_object)}; r < 0)
		Log::logger(Log::LogLevel::Warning, "Wifi: malformed iwd objects: {}", strerror(-r));
	if(device[0] == '\0')
		Log::logger(Log::LogLevel::Debug, "Wifi: iwd has no Wi-Fi device");
	is_order_wanted = true;
	return 0;
}

int on_added(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	const char* path{};
	if(sd_bus_message_read(m, "o", &path) >= 0)
		static_cast<void>(read_object(m, path));
	return 0;
}

void forget_station() {
	assign(has_station, false, Update::State);
	assign(link, Link::Disconnected, Update::State);
	assign(active, uint32_t{}, Update::State);
	assign(is_scanning, false, Update::State);
	if(!aps.empty()) {
		aps.clear();
		mark(Update::Networks);
	}
}

int on_removed(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	const char* raw_path{};
	if(sd_bus_message_read(m, "o", &raw_path) < 0 || sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "s") < 0)
		return 0;
	const string_view path{raw_path};
	const char*       iface{};
	while(sd_bus_message_read(m, "s", &iface) > 0) {
		const string_view i{iface};
		if(i == k_network_iface) {
			const auto network{parse_network(path, view(device))};
			if(!network)
				continue;
			const auto it{ranges::find_if(aps,
				[&](const Ap& ap) { return ap.ssid == network->first && ap.security == network->second; })};
			if(it == aps.end())
				continue;
			if(it->id == active)
				assign(active, uint32_t{}, Update::State);
			aps.erase(it);
			mark(Update::Networks);
		} else if(i == k_known_iface) {
			const auto network{parse_network(path, k_manager_path)};
			if(network && erase_if(saved, [&](const Saved& s) {
				   return s.ssid == network->first && s.security == network->second;
			   }) > 0)
				mark(Update::Networks);
		} else if(i == k_station_iface && path == view(device)) {
			forget_station();
		} else if(i == k_device_iface && path == view(device)) {
			Log::logger(Log::LogLevel::Debug, "Wifi: Wi-Fi device removed");
			reload();
			return 0;
		}
	}
	return 0;
}

int on_properties(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	const char* raw_path{sd_bus_message_get_path(m)};
	const char* iface{};
	if(!raw_path || sd_bus_message_read(m, "s", &iface) < 0 || read_props(m, raw_path, iface) < 0)
		return 0;
	// A property that disappears is listed as invalidated instead.
	if(string_view{iface} != k_station_iface || raw_path != view(device) ||
		sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "s") < 0)
		return 0;
	const char* name{};
	while(sd_bus_message_read(m, "s", &name) > 0)
		if(string_view{name} == "ConnectedNetwork")
			assign(active, uint32_t{}, Update::State | Update::Networks);
	return 0;
}

int on_ordered(sd_bus_message* m, void* userdata, sd_bus_error* /*error*/) {
	if(!is_current(userdata))
		return 0;
	is_order_pending = false;
	if(sd_bus_message_is_method_error(m, nullptr) || sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "(on)") < 0)
		return 0;
	const char* path{};
	int16_t     level{};
	while(sd_bus_message_read(m, "(on)", &path, &level) > 0) {
		const auto network{parse_network(path, view(device))};
		if(!network)
			continue;
		const auto it{ranges::find_if(aps,
			[&](const Ap& ap) { return ap.ssid == network->first && ap.security == network->second; })};
		if(it != aps.end())
			assign(it->strength,
				quality_of(level),
				it->id == active ? Update::State | Update::Networks : Update::Networks);
	}
	return 0;
}

int on_scan(sd_bus_message* m, void* userdata, sd_bus_error* /*error*/) {
	// iwd refuses a scan while it is busy with another; that is not worth reporting.
	if(is_current(userdata) && sd_bus_message_is_method_error(m, nullptr))
		assign(is_scanning, false, Update::State);
	return 0;
}

int on_connected(sd_bus_message* m, void* userdata, sd_bus_error* /*error*/) {
	if(!is_current(userdata) || value_of(userdata) != connect_serial)
		return 0;
	drop_agent(true);
	is_requested = false;
	const sd_bus_error* e{sd_bus_message_get_error(m)};
	// Aborted means another connect() or a disconnect() took over.
	if(!e || sd_bus_error_has_name(e, "net.connman.iwd.Aborted"))
		return 0;
	Log::logger(Log::LogLevel::Warning, "Wifi: connecting failed: {}", e->message ? e->message : e->name);
	// iwd reports a rejected passphrase, like any other failed attempt, as Failed.
	if(sd_bus_error_has_name(e, "net.connman.iwd.Failed"))
		fail(target_security == Security::Personal ? Error::WrongPassword : Error::Failed);
	else
		fail(to_error(e));
	return 0;
}

bool subscribe() {
	return add_match("type='signal',sender='net.connman.iwd',path='/',"
					 "interface='org.freedesktop.DBus.ObjectManager',member='InterfacesAdded'",
			   on_added) &&
		add_match("type='signal',sender='net.connman.iwd',path='/',"
				  "interface='org.freedesktop.DBus.ObjectManager',member='InterfacesRemoved'",
			on_removed) &&
		add_match("type='signal',sender='net.connman.iwd',interface='org.freedesktop.DBus.Properties',"
				  "member='PropertiesChanged',arg0='net.connman.iwd.Device'",
			on_properties) &&
		add_match("type='signal',sender='net.connman.iwd',interface='org.freedesktop.DBus.Properties',"
				  "member='PropertiesChanged',arg0='net.connman.iwd.Station'",
			on_properties);
}

void load() {
	static_cast<void>(call(k_root_path, k_object_manager_iface, "GetManagedObjects", on_objects, tag(), ""));
}

void reset() {
	drop_agent(false);
	device           = {};
	is_powered       = false;
	has_station      = false;
	link             = Link::Disconnected;
	next_id          = 1;
	is_order_wanted  = false;
	is_order_pending = false;
}

void flush() {
	if(!is_order_wanted || is_order_pending || !has_station)
		return;
	is_order_wanted  = false;
	is_order_pending = call(device.data(), k_station_iface, "GetOrderedNetworks", on_ordered, tag(), "");
}

Status get_status() {
	if(device[0] == '\0')
		return Status::Unavailable;
	if(!is_powered)
		return Status::Off;
	if(!has_station)
		return Status::Unavailable;
	switch(link) {
		case Link::Connecting:
			return Status::Connecting;
		case Link::Connected:
			return Status::Connected;
		case Link::Disconnected:
			break;
	}
	return Status::Disconnected;
}

bool set_power(const char* path, const char* iface, bool is_on) {
	return call(path, k_props_iface, "Set", on_action, tag(), "ssv", iface, "Powered", "b", static_cast<int>(is_on));
}

bool set_enabled(bool is_enabled) {
	if(device[0] == '\0')
		return false;
	// A soft-blocked adapter powers its devices down; powering it up again lifts the block.
	if(is_enabled) {
		const Path adapter{[] {
			Path out{};
			ranges::copy(parent_of(view(device)), out.data());
			return out;
		}()};
		if(!set_power(adapter.data(), k_adapter_iface, true))
			return false;
	}
	return set_power(device.data(), k_device_iface, is_enabled);
}

bool scan() {
	return has_station && call(device.data(), k_station_iface, "Scan", on_scan, tag(), "");
}

bool forget(const Saved& s) {
	const Path path{make_network_path(k_manager_path, s.ssid, s.security)};
	return path[0] != '\0' && call(path.data(), k_known_iface, "Forget", on_action, tag(), "");
}

bool connect(const Ap* ap, const Saved* s, string_view password) {
	if(!has_station)
		return false;
	if(!ap) {
		error = Error::NotFound;
		return false;
	}
	if(password.size() > k_passphrase_max) {
		error = Error::WrongPassword;
		return false;
	}
	const Path path{network_path(*ap)};
	if(path[0] == '\0')
		return false;
	if(!s) {
		// A known network is joined with its stored passphrase; forgetting it makes iwd ask for the new one.
		for(const Saved& old : saved)
			if(old.ssid == ap->ssid)
				static_cast<void>(forget(old));
		if(!password.empty() && !register_agent(path, password))
			return false;
	}
	target_security = ap->security;
	return send(new_call(path.data(), k_network_iface, "Connect"),
		on_connected,
		tag(++connect_serial),
		"Connect",
		k_connect_timeout_us);
}

bool disconnect() {
	return has_station && call(device.data(), k_station_iface, "Disconnect", on_action, tag(), "");
}

}

const Detail::Backend k_backend{
	.name        = "iwd",
	.service     = k_service,
	.subscribe   = subscribe,
	.load        = load,
	.reset       = reset,
	.flush       = flush,
	.get_status  = get_status,
	.to_error    = to_error,
	.set_enabled = set_enabled,
	.scan        = scan,
	.connect     = connect,
	.disconnect  = disconnect,
	.forget      = forget,
};

}
