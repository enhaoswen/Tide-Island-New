#pragma once

#include <string_view>

// Global shortcuts registered with the running compositor over its IPC, so the user's compositor config stays
// untouched. Hyprland with Lua support, Sway and KWin are implemented.

namespace Shortcuts {

using Callback = void (*)();

/// @brief Registers a global shortcut and connects to the compositor on first use. It survives compositor config
/// reloads. The callback runs on the main loop.
/// @param keys Modifiers and one XKB key name joined by '+', such as "SUPER + SHIFT + I"; case-insensitive.
/// @return False, after logging why, if the keys are invalid or taken or the compositor is unsupported. Sway cannot
/// tell that keys are taken; the user's own binding then simply keeps precedence.
[[nodiscard]] bool bind(std::string_view keys, Callback callback);

/// @brief Removes a shortcut added by bind(); returns false if there is none on these keys.
bool unbind(std::string_view keys);

/// @brief Removes every shortcut, closes the connection and frees its memory.
void stop();

/// @brief Returns the fd to poll for compositor events, or -1.
[[nodiscard]] int get_fd();

/// @brief Handles poll results for get_fd(): runs the callbacks of pressed shortcuts.
void process();

}
