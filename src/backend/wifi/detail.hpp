#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include <systemd/sd-bus.h>

#include "backend/wifi/wifi.hpp"

// Shared by the NetworkManager and iwd backends; private to the wifi layer.

namespace Wifi::Detail {

/// @brief An SSID stored inline: 802.11 caps it at 32 bytes, so entries never allocate.
struct Ssid {
	std::array<char, 32> bytes{};
	uint8_t              size{};

	/// @brief Returns a view of the bytes.
	[[nodiscard]] std::string_view get() const { return {bytes.data(), size}; }

	/// @brief Stores s, cut to 32 bytes.
	void set(std::string_view s) {
		size = static_cast<uint8_t>(std::min(s.size(), bytes.size()));
		std::ranges::copy_n(s.data(), size, bytes.data());
	}

	/// @brief Compares the bytes.
	bool operator==(const Ssid& other) const { return get() == other.get(); }
};

/// @brief A visible network as the backend reports it: one per access point for NetworkManager, one per SSID and
/// security type for iwd.
struct Ap {
	uint32_t id{}; // backend handle, never 0
	Ssid     ssid;
	uint8_t  strength{};
	Security security{};
	uint16_t raw_security{}; // backend-private bits that security was derived from
};

/// @brief A saved profile.
struct Saved {
	uint32_t id{}; // backend handle; 0 if the backend needs none
	Ssid     ssid;
	Security security{};
};

/// @brief Operations of one daemon. Only the selected backend has state; its matches are dropped when it is
/// deselected.
struct Backend {
	const char* name;
	const char* service;
	bool (*subscribe)(); // adds the signal matches with add_match
	void (*load)();      // reads everything, after the shared state was reset
	void (*reset)();     // forgets the backend's own state
	void (*flush)();     // runs at the end of process(); may be null
	Status (*get_status)();
	Error (*to_error)(const sd_bus_error* e);
	bool (*set_enabled)(bool is_enabled);
	bool (*scan)();
	// saved is set when an existing profile should be used; ap may be null then.
	bool (*connect)(const Ap* ap, const Saved* saved, std::string_view password);
	bool (*disconnect)();
	bool (*forget)(const Saved& saved);
};

inline sd_bus*        bus{};
inline const Backend* backend{};
inline uint32_t       generation{}; // bumped on every reset, so replies to an earlier load are dropped
inline uint32_t       active{};     // Ap::id being joined or joined, 0 if none
inline bool           is_scanning{};
inline bool           is_requested{}; // a connect() is in flight; only its failure is reported
inline Error          error{};
inline Update         changes{};

inline std::vector<Ap>    aps;
inline std::vector<Saved> saved;

/// @brief Adds u to the changes reported after process().
inline void mark(Update u) {
	changes = changes | u;
}

/// @brief Sets dst and marks u if the value differs.
template<typename T>
void assign(T& dst, T value, Update u) {
	if(dst == value)
		return;
	dst = value;
	mark(u);
}

/// @brief Records a failure for get_error() and reports it as Update::Error.
void fail(Error e);

/// @brief Packs the generation and a 32-bit value into a reply's userdata.
void* tag(uint32_t value = 0);

/// @brief Returns true if a reply's userdata belongs to the current generation.
[[nodiscard]] bool is_current(void* userdata);

/// @brief Returns the 32-bit value packed by tag().
[[nodiscard]] uint32_t value_of(void* userdata);

/// @brief Returns the entry with this id, or nullptr.
[[nodiscard]] Ap* find_ap(uint32_t id);

/// @brief Returns the strongest entry with this SSID, or nullptr.
[[nodiscard]] const Ap* find_strongest(std::string_view ssid);

/// @brief Returns the unique bus name of the selected daemon; empty if unknown.
[[nodiscard]] std::string_view get_owner();

/// @brief Forgets all state of the selected backend and loads it again.
void reload();

/// @brief Maps errors every daemon may send: AccessDenied to Denied, anything else to Failed.
[[nodiscard]] Error to_common_error(const sd_bus_error* e);

/// @brief Returns true, after logging and recording the failure, if m is an error reply.
bool check_reply(sd_bus_message* m, std::string_view what);

/// @brief Reply handler that only reports failures.
int on_action(sd_bus_message* m, void* userdata, sd_bus_error* error);

/// @brief Builds a call to the selected daemon that never starts it through bus activation; nullptr on failure.
[[nodiscard]] sd_bus_message* new_call(const char* path, const char* iface, const char* member);

/// @brief Sends m and takes it; on_reply may be null. timeout_us 0 uses the bus default. Logs failures.
bool send(sd_bus_message*    m,
	sd_bus_message_handler_t on_reply,
	void*                    userdata,
	std::string_view         what,
	uint64_t                 timeout_us = 0);

/// @brief Builds, fills and sends a call to the selected daemon.
template<typename... Args>
bool call(const char*        path,
	const char*              iface,
	const char*              member,
	sd_bus_message_handler_t on_reply,
	void*                    userdata,
	const char*              types,
	Args... args) {
	sd_bus_message* m{new_call(path, iface, member)};
	if(m && sd_bus_message_append(m, types, args...) < 0)
		m = sd_bus_message_unref(m);
	return send(m, on_reply, userdata, member);
}

/// @brief Installs a signal match owned by the wifi layer until drop_matches(); returns false on failure.
bool add_match(const char* rule, sd_bus_message_handler_t handler);

/// @brief Removes every match added with add_match().
void drop_matches();

/// @brief Reads an a{sv}; on_key(key, m) reads the value and returns the result, or nullopt to skip it.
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
		const std::optional<int> handled{on_key(std::string_view{key}, m)};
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

/// @brief Reads an a{sa{sv}}, calling on_iface(iface, m) to read or skip each interface's a{sv}.
template<typename F>
int read_ifaces(sd_bus_message* m, F&& on_iface) {
	int r{sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sa{sv}}")};
	if(r < 0)
		return r;
	while((r = sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sa{sv}")) > 0) {
		const char* iface{};
		r = sd_bus_message_read(m, "s", &iface);
		if(r >= 0)
			r = on_iface(std::string_view{iface}, m);
		if(r >= 0)
			r = sd_bus_message_exit_container(m);
		if(r < 0)
			return r;
	}
	if(r < 0)
		return r;
	return sd_bus_message_exit_container(m);
}

/// @brief Reads a GetManagedObjects reply, calling on_object(m, path) to read each object's a{sa{sv}}.
template<typename F>
int read_objects(sd_bus_message* m, F&& on_object) {
	int r{sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{oa{sa{sv}}}")};
	if(r < 0)
		return r;
	while((r = sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "oa{sa{sv}}")) > 0) {
		const char* path{};
		r = sd_bus_message_read(m, "o", &path);
		if(r >= 0)
			r = on_object(m, std::string_view{path});
		if(r >= 0)
			r = sd_bus_message_exit_container(m);
		if(r < 0)
			return r;
	}
	if(r < 0)
		return r;
	return sd_bus_message_exit_container(m);
}

/// @brief Reads a variant holding a boolean.
int read_bool(sd_bus_message* m, bool& out);

/// @brief Reads a variant holding a string or object path; out stays valid while m is.
int read_string(sd_bus_message* m, char type, std::string_view& out);

/// @brief Logs a failed GetManagedObjects reply, unless the daemon just is not running; returns true on error.
bool check_objects_reply(sd_bus_message* m);

}
