#include "backend/wifi/wifi.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <systemd/sd-bus.h>

#include "backend/wifi/backends.hpp"
#include "backend/wifi/detail.hpp"
#include "utils/log.hpp"
#include "utils/memory.hpp"

using namespace std;
using namespace std::chrono_literals;

namespace Wifi {

namespace {

using namespace Detail;

constexpr uint64_t k_call_timeout_us{5'000'000};
constexpr auto     k_scan_duration{12s};

// In order of preference: NetworkManager may itself run on top of iwd, and then it is the one in charge.
constexpr array k_backends{
	&Nm::k_backend,
#ifdef TIDE_HAS_IWD
	&Iwd::k_backend,
#endif
};

// Unique bus name of each daemon, empty while it is not running.
using Owner = array<char, 64>;

array<Owner, k_backends.size()> owners{};
size_t                          pending_probes{};

vector<Network>     networks;
vector<string_view> saved_names;

void (*listener)(Update){};

using Utils::release;

void set_owner(size_t index, const char* name) {
	owners[index] = {};
	if(name && strlen(name) < owners[index].size())
		strcpy(owners[index].data(), name);
}

void reset_shared() {
	++generation;
	active       = 0;
	Timer::cancel(scan_timer);
	is_scanning  = false;
	is_requested = false;
	aps.clear();
	saved.clear();
	mark(Update::State | Update::Networks);
}

void select_backend() {
	if(pending_probes > 0)
		return;
	const Backend* wanted{};
	for(size_t i{}; i < k_backends.size() && !wanted; ++i)
		if(owners[i][0] != '\0')
			wanted = k_backends[i];
	if(wanted == backend)
		return;

	if(backend) {
		drop_matches();
		backend->reset();
	}
	reset_shared();
	backend = wanted;
	if(!backend) {
		Log::logger(Log::LogLevel::Debug, "Wifi: no Wi-Fi daemon is running");
		return;
	}
	Log::logger(Log::LogLevel::Debug, "Wifi: using {}", backend->name);
	if(!backend->subscribe()) {
		drop_matches();
		backend = nullptr;
		return;
	}
	backend->load();
}

int on_owner(sd_bus_message* m, void* userdata, sd_bus_error* /*error*/) {
	const char* name{};
	const char* old_owner{};
	const char* new_owner{};
	if(sd_bus_message_read(m, "sss", &name, &old_owner, &new_owner) < 0)
		return 0;
	const size_t index{value_of(userdata)};
	set_owner(index, new_owner);
	Log::logger(Log::LogLevel::Debug,
		"Wifi: {} {}",
		k_backends[index]->name,
		new_owner && *new_owner ? "appeared" : "vanished");
	// A restart keeps the matches, which follow the well-known name.
	if(backend == k_backends[index] && owners[index][0] != '\0')
		reload();
	else
		select_backend();
	return 0;
}

int on_probe(sd_bus_message* m, void* userdata, sd_bus_error* /*error*/) {
	const char* owner{};
	if(!sd_bus_message_is_method_error(m, nullptr) && sd_bus_message_read(m, "s", &owner) >= 0)
		set_owner(value_of(userdata), owner);
	--pending_probes;
	select_backend();
	return 0;
}

// Watches every daemon's name, then asks who owns it; the backend is picked once all have answered.
bool probe() {
	for(size_t i{}; i < k_backends.size(); ++i) {
		void* const  index{reinterpret_cast<void*>(static_cast<uintptr_t>(i))};
		const string rule{DBus::owner_rule(k_backends[i]->service)};
		int          r{sd_bus_add_match_async(bus, nullptr, rule.c_str(), on_owner, nullptr, index)};
		if(r >= 0)
			r = DBus::get_owner_async(bus, k_backends[i]->service, on_probe, index);
		if(r < 0) {
			Log::logger(Log::LogLevel::Warning, "Wifi: watching {} failed: {}", k_backends[i]->name, strerror(-r));
			return false;
		}
		++pending_probes;
	}
	return sd_bus_flush(bus) >= 0;
}

void rebuild() {
	networks.clear();
	const Ap* const current{find_ap(active)};
	for(const Ap& ap : aps) {
		const string_view ssid{ap.ssid.get()};
		if(ssid.empty())
			continue;
		const auto it{ranges::find(networks, ssid, &Network::ssid)};
		if(it == networks.end()) {
			networks.push_back({
				.ssid      = ssid,
				.strength  = ap.strength,
				.security  = ap.security,
				.is_saved  = ranges::contains(saved, ap.ssid, &Saved::ssid),
				.is_active = current && current->ssid == ap.ssid,
			});
		} else if(ap.strength > it->strength) {
			it->strength = ap.strength;
			it->security = ap.security;
		}
	}
	ranges::sort(networks, [](const Network& a, const Network& b) {
		if(a.is_active != b.is_active)
			return a.is_active;
		if(a.strength != b.strength)
			return a.strength > b.strength;
		return a.ssid < b.ssid;
	});

	saved_names.clear();
	for(const Saved& s : saved)
		saved_names.push_back(s.ssid.get());
	ranges::sort(saved_names);
	const auto [first, last]{ranges::unique(saved_names)};
	saved_names.erase(first, last);
}

bool begin() {
	error = Error::None;
	if(backend)
		return true;
	error = Error::Failed;
	return false;
}

bool finish(bool is_sent) {
	if(!is_sent && error == Error::None)
		error = Error::Failed;
	return is_sent;
}

}

namespace Detail {

string_view get_owner() {
	for(size_t i{}; i < k_backends.size(); ++i)
		if(k_backends[i] == backend)
			return owners[i].data();
	return {};
}

void reload() {
	if(!backend)
		return;
	backend->reset();
	reset_shared();
	backend->load();
}

}

void notify() {
	if(has_flag(changes, Update::Networks))
		rebuild();
	if(const Update u{exchange(changes, Update::None)}; u != Update::None && listener)
		listener(u);
}

void on_scan_timeout() {
	if(!bus)
		return;
	stop_scan();
	notify();
}

void start() {
	if(bus)
		return;
	if(const int r{sd_bus_open_system(&bus)}; r < 0) {
		bus = nullptr;
		Log::logger(Log::LogLevel::Warning, "Wifi: cannot connect to the system bus: {}", strerror(-r));
		return;
	}
	sd_bus_set_method_call_timeout(bus, k_call_timeout_us);
	if(!probe())
		stop();
}

void stop() {
	Timer::cancel(scan_timer);
	// Matches and the agent hold references to the bus, so they go first.
	if(backend) {
		drop_matches();
		backend->reset();
		backend = nullptr;
	}
	bus = sd_bus_flush_close_unref(bus);
	reset_shared();
	owners         = {};
	pending_probes = 0;
	release(aps);
	release(saved);
	release(networks);
	release(saved_names);
	error   = Error::None;
	changes = Update::None;
Utils::trim_heap();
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
		Log::logger(Log::LogLevel::Warning, "Wifi: lost the system bus: {}", strerror(-r));
		stop();
		mark(Update::State | Update::Networks);
	} else if(backend && backend->flush) {
		backend->flush();
	}
	notify();
}

void set_listener(void (*l)(Update)) {
	listener = l;
}

State get_state() {
	State s{
		.status      = backend ? backend->get_status() : Status::Unavailable,
		.is_scanning = is_scanning,
		.ssid        = {},
		.strength    = 0,
	};
	if(s.status == Status::Connecting || s.status == Status::Connected)
		if(const Ap* const ap{find_ap(active)}) {
			s.ssid     = ap->ssid.get();
			s.strength = ap->strength;
		}
	return s;
}

span<const Network> get_networks() {
	return networks;
}

span<const string_view> get_saved() {
	return saved_names;
}

Error get_error() {
	return error;
}

bool set_enabled(bool is_enabled) {
	return begin() && finish(backend->set_enabled(is_enabled));
}

bool scan() {
	if(!begin())
		return false;
	if(get_state().status < Status::Disconnected)
		return finish(false);
	if(is_scanning) {
		Timer::cancel(scan_timer);
		scan_timer = Timer::push(k_scan_duration, on_scan_timeout, 0);
		return true;
	}
	if(!backend->scan())
		return finish(false);
	Timer::cancel(scan_timer);
	scan_timer = Timer::push(k_scan_duration, on_scan_timeout, 0);
	assign(is_scanning, true, Update::State);
	return true;
}

bool connect(string_view ssid, string_view password) {
	if(!begin())
		return false;

	const Ap* const ap{find_strongest(ssid)};
	if(password.empty())
		if(const auto it{ranges::find(saved, ssid, [](const Saved& s) { return s.ssid.get(); })}; it != saved.end()) {
			is_requested = finish(backend->connect(ap, &*it, {}));
			return is_requested;
		}

	if(!ap) {
		error = Error::NotFound;
		return false;
	}
	if(ap->security == Security::Wep || ap->security == Security::Enterprise) {
		error = Error::Unsupported;
		return false;
	}
	if(ap->security == Security::Personal && password.empty()) {
		error = Error::WrongPassword;
		return false;
	}
	is_requested = finish(backend->connect(ap, nullptr, password));
	return is_requested;
}

bool disconnect() {
	if(!begin())
		return false;
	is_requested = false;
	return finish(backend->disconnect());
}

bool forget(string_view ssid) {
	if(!begin())
		return false;
	bool is_sent{};
	for(const Saved& s : saved)
		if(s.ssid.get() == ssid)
			is_sent |= backend->forget(s);
	return is_sent;
}

}
