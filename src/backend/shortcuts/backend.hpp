#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <xkbcommon/xkbcommon.h>

// Private to the shortcuts layer: what each compositor backend provides to the dispatcher.

namespace Shortcuts::Detail {

inline constexpr std::string_view k_tag{"Shortcuts"};

/// @brief Modifier bits of Keys::modmask, the ones Hyprland uses.
enum Modifier : uint32_t {
	Shift = 1,
	Ctrl  = 4,
	Alt   = 8,
	Super = 64,
};

struct Keys {
	uint32_t     modmask{};
	xkb_keysym_t keysym{XKB_KEY_NoSymbol};

	bool operator==(const Keys&) const = default;
};

/// @brief What happened since the last read.
struct Events {
	std::vector<uint32_t> pressed{};     // ids of shortcuts
	bool                  is_reloaded{}; // the compositor dropped every shortcut
	bool                  is_closed{};
};

struct Backend {
	bool (*connect)(){};
	void (*disconnect)(){};
	int (*get_fd)(){};
	/// Reads pending events from the non-blocking descriptor.
	Events (*read_events)(){};
	bool (*add)(uint32_t id, const Keys& keys){};
	void (*remove)(uint32_t id, const Keys& keys){};
};

[[nodiscard]] const Backend& hyprland_backend();
[[nodiscard]] const Backend& sway_backend();
#ifdef TIDE_HAS_KWIN
[[nodiscard]] const Backend& kwin_backend();
#endif

/// @brief Returns the XKB name of a key.
[[nodiscard]] std::string get_key_name(xkb_keysym_t keysym);

/// @brief Returns the lower-case key of a case-insensitive XKB name, or XKB_KEY_NoSymbol.
[[nodiscard]] xkb_keysym_t find_keysym(std::string_view name);

/// @brief Returns the keys as "SUPER + ALT + Tab", the form Hyprland takes.
[[nodiscard]] std::string to_string(const Keys& keys);

/// @brief Connects a non-blocking event socket; returns -1 after logging on failure.
[[nodiscard]] int connect_events(std::string_view path);

/// @brief Appends everything available on fd to out; returns false once the compositor closed the socket.
[[nodiscard]] bool read_available(int fd, std::string& out);

}
