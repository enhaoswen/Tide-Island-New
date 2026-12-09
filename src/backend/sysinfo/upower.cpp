#include <cmath>
#include <cstdint>
#include <optional>
#include <string_view>

#include <sys/epoll.h>
#include <systemd/sd-bus.h>

#include "backend/sysinfo/source.hpp"

using namespace std;

namespace {

constexpr const char* k_service{"org.freedesktop.UPower"};
constexpr const char* k_root_path{"/org/freedesktop/UPower"};
constexpr const char* k_root_iface{"org.freedesktop.UPower"};
constexpr const char* k_display_path{"/org/freedesktop/UPower/devices/DisplayDevice"};
constexpr const char* k_device_iface{"org.freedesktop.UPower.Device"};
constexpr const char* k_props_iface{"org.freedesktop.DBus.Properties"};

constexpr uint64_t k_call_timeout_us{2'000'000};

// org.freedesktop.UPower.Device "State" values.
enum class State : uint8_t {
	Unknown,
	Charging,
	Discharging,
	Empty,
	FullyCharged,
	PendingCharge,
	PendingDischarge,
};

struct Raw {
	bool     is_on_battery_{};
	bool     is_present_{};
	double   percentage_{};
	uint32_t state_{};
};

sd_bus*      bus{};
sd_bus_slot* root_slot{};
sd_bus_slot* display_slot{};
int          watched_fd{-1};
Raw          raw{};

SysInfo::Charge to_charge(uint32_t state) {
	using enum SysInfo::Charge;
	if(state > static_cast<uint32_t>(State::PendingDischarge))
		return Unknown;
	switch(static_cast<State>(state)) {
		case State::Charging:
			return Charging;
		case State::Discharging:
		case State::Empty:
			return Discharging;
		case State::FullyCharged:
			return Full;
		case State::PendingCharge:
		case State::PendingDischarge:
			return NotCharging;
		case State::Unknown:
			break;
	}
	return Unknown;
}

int read_bool(sd_bus_message* m, bool& out) {
	int       value{};
	const int r{sd_bus_message_read(m, "v", "b", &value)};
	if(r >= 0)
		out = value != 0;
	return r;
}

// Reads an a{sv} dict, as sent by both GetAll and PropertiesChanged.
int read_props(sd_bus_message* m) {
	int r{sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sv}")};
	if(r < 0)
		return r;
	while((r = sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sv")) > 0) {
		const char* key{};
		r = sd_bus_message_read(m, "s", &key);
		if(r < 0)
			return r;

		const string_view k{key};
		if(k == "Percentage")
			r = sd_bus_message_read(m, "v", "d", &raw.percentage_);
		else if(k == "State")
			r = sd_bus_message_read(m, "v", "u", &raw.state_);
		else if(k == "IsPresent")
			r = read_bool(m, raw.is_present_);
		else if(k == "OnBattery")
			r = read_bool(m, raw.is_on_battery_);
		else
			r = sd_bus_message_skip(m, "v");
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

int load(const char* path, const char* iface) {
	sd_bus_message* reply{};
	int             r{sd_bus_call_method(bus, k_service, path, k_props_iface, "GetAll", nullptr, &reply, "s", iface)};
	if(r >= 0)
		r = read_props(reply);
	sd_bus_message_unref(reply);
	return r;
}

int on_changed(sd_bus_message* m, void* /*userdata*/, sd_bus_error* /*error*/) {
	const char* iface{};
	if(sd_bus_message_read(m, "s", &iface) >= 0)
		static_cast<void>(read_props(m));
	return 0;
}

int subscribe(sd_bus_slot** slot, const char* path) {
	return sd_bus_match_signal(bus, slot, k_service, path, k_props_iface, "PropertiesChanged", on_changed, nullptr);
}

}

namespace SysInfo::Upower {

bool init() {
	if(sd_bus_open_system(&bus) < 0) {
		bus = nullptr;
		return false;
	}
	sd_bus_set_method_call_timeout(bus, k_call_timeout_us);

	// Subscribe before the first read so no change slips in between.
	const int fd{sd_bus_get_fd(bus)};
	if(subscribe(&root_slot, k_root_path) < 0 || subscribe(&display_slot, k_display_path) < 0 ||
		load(k_root_path, k_root_iface) < 0 || load(k_display_path, k_device_iface) < 0 || fd < 0 ||
		!Detail::watch(fd, Detail::Tag::Power, EPOLLIN)) {
		shutdown();
		return false;
	}
	watched_fd = fd;
	return true;
}

void shutdown() {
	if(watched_fd != -1)
		Detail::unwatch(watched_fd);
	watched_fd   = -1;
	root_slot    = sd_bus_slot_unref(root_slot);
	display_slot = sd_bus_slot_unref(display_slot);
	bus          = sd_bus_flush_close_unref(bus);
	raw          = {};
}

bool is_active() {
	return bus != nullptr;
}

bool dispatch() {
	const auto before{get_power()};
	int        r{};
	while((r = sd_bus_process(bus, nullptr)) > 0) {
	}
	if(r < 0) {
		shutdown();
		return true;
	}
	return get_power() != before;
}

optional<Power> get_power() {
	if(!bus)
		return nullopt;
	Power p{.is_plugged_ = !raw.is_on_battery_, .battery_ = nullopt, .status_ = to_charge(raw.state_)};
	if(raw.is_present_)
		p.battery_ = static_cast<int>(lround(raw.percentage_));
	return p;
}

}
