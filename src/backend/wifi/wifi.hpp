#pragma once

#include <cstdint>
#include <span>
#include <string_view>
#include <utility>

namespace Wifi {

/// @brief Bitmask of what changed in a single notification.
enum class Update : uint8_t {
	None     = 0,
	State    = 1, // status, radio switch, scanning, or the current network and its strength
	Networks = 2, // visible networks, their strength, or the saved profiles
	Error    = 4, // an action failed; see get_error()
};

/// @brief Combines update flags.
[[nodiscard]] constexpr Update operator|(Update a, Update b) {
	return static_cast<Update>(std::to_underlying(a) | std::to_underlying(b));
}

/// @brief Returns true if flag u is set in set.
[[nodiscard]] constexpr bool has_flag(Update set, Update u) {
	return (std::to_underlying(set) & std::to_underlying(u)) != 0;
}

/// @brief Connection status of the Wi-Fi device.
enum class Status : uint8_t {
	Unavailable, // stopped, neither NetworkManager nor iwd is running, or there is no Wi-Fi device
	Off,         // radio switched off, in software or by a hardware switch
	Disconnected,
	Connecting,
	Connected,
};

/// @brief What a network asks for before it lets a device in.
enum class Security : uint8_t {
	Open, // including Enhanced Open (OWE)
	Wep,
	Personal,   // WPA, WPA2 or WPA3 with a password
	Enterprise, // 802.1X
};

/// @brief Why the last action failed.
enum class Error : uint8_t {
	None,
	Denied,        // polkit refused the action
	WrongPassword, // missing, malformed, or rejected by the network
	NotFound,      // the network is out of range
	Unsupported,   // WEP and 802.1X networks can only be joined through a saved profile
	Failed,
};

/// @brief State of the Wi-Fi device.
struct State {
	Status           status{};
	bool             is_scanning{};
	std::string_view ssid;       // the network being joined or joined; empty otherwise
	uint8_t          strength{}; // 0 to 100, of that network
};

/// @brief A visible network; access points sharing an SSID are merged into the strongest one.
struct Network {
	std::string_view ssid;
	uint8_t          strength{}; // 0 to 100
	Security         security{};
	bool             is_saved{};
	bool             is_active{}; // being joined or joined
};

/// @brief Connects to the system bus and loads the Wi-Fi state from NetworkManager, or from iwd when only iwd
/// runs. Does nothing if already started. Follows the daemons as they start and stop, staying started with
/// Status::Unavailable while neither runs.
void start();

/// @brief Closes the bus connection and frees every resource of this module.
void stop();

/// @brief Returns true between start and stop.
[[nodiscard]] bool is_active();

/// @brief Returns the bus descriptor to poll with POLLIN, or -1 while stopped.
[[nodiscard]] int get_fd();

/// @brief Reads pending bus messages and notifies the listener of changes.
void process();

/// @brief Registers the listener invoked with what changed.
void set_listener(void (*listener)(Update));

/// @brief Returns the device state. Its view stays valid until the next process() or stop().
[[nodiscard]] State get_state();

/// @brief Returns visible networks, the active one first, then by strength. Views stay valid until the next
/// process() or stop().
[[nodiscard]] std::span<const Network> get_networks();

/// @brief Returns the SSIDs of saved Wi-Fi profiles, sorted, in range or not. Views stay valid until the next
/// process() or stop().
[[nodiscard]] std::span<const std::string_view> get_saved();

/// @brief Returns why the last action failed, until the next action is requested.
[[nodiscard]] Error get_error();

/// @brief Switches the Wi-Fi radio on or off; returns false if the request could not be sent.
bool set_enabled(bool is_enabled);

/// @brief Asks the device to scan; returns false if the request could not be sent.
bool scan();

/// @brief Joins a visible network, or a saved one when password is empty. A non-empty password replaces any
/// saved profile; a new profile is kept only once it connects. Returns false, with get_error() set, if the
/// request could not be sent; later failures arrive as Update::Error.
bool connect(std::string_view ssid, std::string_view password = {});

/// @brief Disconnects the device. The daemon will not auto-connect again until the next connect().
bool disconnect();

/// @brief Deletes every saved profile for ssid; returns false if there is none.
bool forget(std::string_view ssid);

}
