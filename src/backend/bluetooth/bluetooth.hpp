#pragma once

#include <cstdint>
#include <span>
#include <string_view>
#include <utility>

namespace Bluetooth {

/// @brief Bitmask of what changed in a single notification.
enum class Update : uint8_t {
	None    = 0,
	State   = 1, // status or discovery
	Devices = 2, // the device list or any device's properties
	Error   = 4, // an action failed; see get_error()
};

/// @brief Combines update flags.
[[nodiscard]] constexpr Update operator|(Update a, Update b) {
	return static_cast<Update>(std::to_underlying(a) | std::to_underlying(b));
}

/// @brief Returns true if flag u is set in set.
[[nodiscard]] constexpr bool has_flag(Update set, Update u) {
	return (std::to_underlying(set) & std::to_underlying(u)) != 0;
}

/// @brief Power status of the adapter.
enum class Status : uint8_t {
	Unavailable, // stopped, BlueZ is not running, or there is no adapter
	Off,         // powered off, or blocked by rfkill
	On,
};

/// @brief What a device is, from the icon name BlueZ derives from its class.
enum class Kind : uint8_t {
	Other,
	Headphones, // including headsets
	Speaker,
	Keyboard,
	Mouse, // including tablets
	Gamepad,
	Phone,
	Computer,
};

/// @brief Why the last action failed.
enum class Error : uint8_t {
	None,
	Denied,     // polkit refused the action
	Blocked,    // a hardware switch keeps the adapter off
	AuthFailed, // pairing was rejected, canceled or timed out
	NotFound,   // the device is gone or out of range
	Failed,
};

/// @brief State of the adapter.
struct State {
	Status status{};
	bool   is_scanning{}; // a refresh() is running
};

/// @brief A device BlueZ knows about, paired or seen in the last scans.
struct Device {
	std::string_view name;
	std::string_view address; // "AA:BB:CC:DD:EE:FF"; identifies the device in actions
	Kind             kind{};
	int8_t           battery{-1}; // 0 to 100, or -1 if the device does not report it
	bool             is_paired{};
	bool             is_connected{};
	bool             is_busy{}; // a connect() or disconnect() of it is running
};

/// @brief Connects to the system bus and loads the adapter and its devices from BlueZ. Does nothing if already
/// started. Stays started with Status::Unavailable while BlueZ is not running, and picks it up when it appears.
void start();

/// @brief Closes the bus connection and releases every resource. Safe to call when not started.
void stop();

/// @brief Returns true between start() and stop().
[[nodiscard]] bool is_active();

/// @brief Returns the bus fd to poll for input, or -1 if not started.
[[nodiscard]] int get_fd();

/// @brief Handles pending bus traffic, then calls the listener once if anything changed.
void process();

/// @brief Sets the function called after process() with what changed; nullptr removes it.
void set_listener(void (*listener)(Update));

/// @brief Returns the adapter state.
[[nodiscard]] State get_state();

/// @brief Returns the devices, connected first, then paired, then by name. Valid until the next process().
[[nodiscard]] std::span<const Device> get_devices();

/// @brief Returns why the last action failed; cleared when the next action starts.
[[nodiscard]] Error get_error();

/// @brief Powers the adapter on or off, lifting a soft rfkill block when powering on.
void set_enabled(bool is_enabled);

/// @brief Looks for nearby devices for a few seconds; calling it again during a scan restarts the countdown.
void refresh();

/// @brief Connects to a device, pairing and trusting it first if it is not paired yet.
void connect(std::string_view address);

/// @brief Disconnects a device.
void disconnect(std::string_view address);

/// @brief Removes a device and its pairing.
void forget(std::string_view address);

}
