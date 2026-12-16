#include "backend/wifi/detail.hpp"

#include <array>
#include <cerrno>
#include <cstring>

#include "utils/log.hpp"

using namespace std;

namespace Wifi::Detail {

namespace {

// Matches of the selected backend; NetworkManager needs all 8.
array<sd_bus_slot*, 8> match_slots{};

}

void fail(Error e) {
	error = e;
	mark(Update::Error);
}

void* tag(uint32_t value) {
	static_assert(sizeof(uintptr_t) >= sizeof(uint64_t));
	return reinterpret_cast<void*>(static_cast<uintptr_t>(generation) << 32 | value);
}

bool is_current(void* userdata) {
	return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(userdata) >> 32) == generation;
}

uint32_t value_of(void* userdata) {
	return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(userdata));
}

Ap* find_ap(uint32_t id) {
	if(id == 0)
		return nullptr;
	const auto it{ranges::find(aps, id, &Ap::id)};
	return it == aps.end() ? nullptr : &*it;
}

const Ap* find_strongest(string_view ssid) {
	const Ap* best{};
	for(const Ap& ap : aps)
		if(ap.ssid.get() == ssid && (!best || ap.strength > best->strength))
			best = &ap;
	return best;
}

Error to_common_error(const sd_bus_error* e) {
	return sd_bus_error_has_name(e, SD_BUS_ERROR_ACCESS_DENIED) ? Error::Denied : Error::Failed;
}

bool check_reply(sd_bus_message* m, string_view what) {
	const sd_bus_error* e{sd_bus_message_get_error(m)};
	if(!e)
		return false;
	Log::logger(Log::LogLevel::Warning, "Wifi: {} failed: {}", what, e->message ? e->message : e->name);
	fail(backend ? backend->to_error(e) : to_common_error(e));
	return true;
}

int on_action(sd_bus_message* m, void* userdata, sd_bus_error* /*error*/) {
	if(is_current(userdata) && check_reply(m, "request"))
		is_requested = false;
	return 0;
}

sd_bus_message* new_call(const char* path, const char* iface, const char* member) {
	sd_bus_message* m{};
	if(!backend || sd_bus_message_new_method_call(bus, &m, backend->service, path, iface, member) < 0)
		return nullptr;
	sd_bus_message_set_auto_start(m, 0);
	return m;
}

bool send(sd_bus_message* m, sd_bus_message_handler_t on_reply, void* userdata, string_view what, uint64_t timeout_us) {
	int r{m ? sd_bus_call_async(bus, nullptr, m, on_reply, userdata, timeout_us) : -ENOMEM};
	sd_bus_message_unref(m);
	if(r >= 0)
		r = sd_bus_flush(bus);
	if(r >= 0)
		return true;
	Log::logger(Log::LogLevel::Warning, "Wifi: sending {} failed: {}", what, strerror(-r));
	return false;
}

bool add_match(const char* rule, sd_bus_message_handler_t handler) {
	const auto free_slot{ranges::find(match_slots, nullptr)};
	if(free_slot == match_slots.end()) {
		Log::logger(Log::LogLevel::Error, "Wifi: out of match slots");
		return false;
	}
	// Async, so nothing waits on the bus; the daemon installs it before answering the first read.
	const int r{sd_bus_add_match_async(bus, &*free_slot, rule, handler, nullptr, nullptr)};
	if(r < 0)
		Log::logger(Log::LogLevel::Warning, "Wifi: adding match failed: {}", strerror(-r));
	return r >= 0;
}

void drop_matches() {
	for(sd_bus_slot*& slot : match_slots)
		slot = sd_bus_slot_unref(slot);
}

int read_bool(sd_bus_message* m, bool& out) {
	int       value{};
	const int r{sd_bus_message_read(m, "v", "b", &value)};
	if(r >= 0)
		out = value != 0;
	return r;
}

int read_string(sd_bus_message* m, char type, string_view& out) {
	const array<char, 2> signature{type, '\0'};
	const char*          value{};
	const int            r{sd_bus_message_read(m, "v", signature.data(), &value)};
	if(r >= 0)
		out = value ? value : "";
	return r;
}

bool check_objects_reply(sd_bus_message* m) {
	const sd_bus_error* e{sd_bus_message_get_error(m)};
	if(!e)
		return false;
	if(!sd_bus_error_has_names(e, SD_BUS_ERROR_SERVICE_UNKNOWN, SD_BUS_ERROR_NAME_HAS_NO_OWNER))
		Log::logger(Log::LogLevel::Warning,
			"Wifi: reading {} failed: {}",
			backend ? backend->name : "the daemon",
			e->message ? e->message : e->name);
	return true;
}

}
