#pragma once

#include <string_view>

// Commands that another process, such as one started by a compositor's key binding, sends to the running island.
namespace Control {

using Handler = void (*)(std::string_view command);

/// @brief Sends a command to the island running on this Wayland display; returns false, after logging, if there is none.
[[nodiscard]] bool send(std::string_view command);

/// @brief Starts to receive commands, unless another island on this display already does.
void start(Handler handler);

/// @brief Stops receiving and removes the socket.
void stop();

/// @brief Returns the fd to poll with POLLIN, or -1.
[[nodiscard]] int get_fd();

/// @brief Hands the received commands to the handler.
void process();

}