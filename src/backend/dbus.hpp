#pragma once

#include <array>
#include <format>
#include <optional>
#include <string>
#include <string_view>

#include <systemd/sd-bus.h>

// Readers for the message shapes the freedesktop interfaces use, shared by the sd-bus backends.

namespace DBus {

inline constexpr const char* k_props_iface{"org.freedesktop.DBus.Properties"};

/// @brief Match rule for the bus's NameOwnerChanged about one well-known name.
[[nodiscard]] inline std::string owner_rule(std::string_view name) {
	return std::format("type='signal',sender='org.freedesktop.DBus',path='/org/freedesktop/DBus',"
					   "interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='{}'",
		name);
}

/// @brief Asks the bus who owns name; on_reply gets the unique name ("s"), or an error while nobody does.
inline int get_owner_async(sd_bus* bus, const char* name, sd_bus_message_handler_t on_reply, void* userdata) {
	return sd_bus_call_method_async(bus,
		nullptr,
		"org.freedesktop.DBus",
		"/org/freedesktop/DBus",
		"org.freedesktop.DBus",
		"GetNameOwner",
		on_reply,
		userdata,
		"s",
		name);
}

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
inline int read_bool(sd_bus_message* m, bool& out) {
	int       value{};
	const int r{sd_bus_message_read(m, "v", "b", &value)};
	if(r >= 0)
		out = value != 0;
	return r;
}

/// @brief Reads a variant holding a string or object path; out stays valid while m is.
inline int read_string(sd_bus_message* m, char type, std::string_view& out) {
	const std::array<char, 2> signature{type, '\0'};
	const char*               value{};
	const int                 r{sd_bus_message_read(m, "v", signature.data(), &value)};
	if(r >= 0)
		out = value ? value : "";
	return r;
}

}
