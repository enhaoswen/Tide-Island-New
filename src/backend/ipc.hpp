#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

// Socket plumbing shared by the compositor clients in wminfo/ and effects/.

namespace Ipc {

/// @brief Longest line read from a Hyprland event socket before the stream is treated as corrupt.
inline constexpr std::size_t k_hyprland_max_line{std::size_t{64} * 1024};

/// @brief Connects a blocking stream socket to a Unix path with 1 s send and receive timeouts, so a hung
/// compositor cannot hang the island; returns -1 and logs under `tag` on failure.
[[nodiscard]] int connect_unix(std::string_view path, std::string_view tag);

/// @brief Writes all of data; logs under `tag` and returns false on failure.
[[nodiscard]] bool send_all(int fd, std::string_view data, std::string_view tag);

/// @brief Reads exactly size bytes from a blocking socket; logs under `tag` and returns false on failure.
[[nodiscard]] bool read_exact(int fd, char* out, std::size_t size, std::string_view tag);

}

namespace Ipc::Hyprland {

/// @brief Returns "$XDG_RUNTIME_DIR/hypr/$HYPRLAND_INSTANCE_SIGNATURE/"; nullopt, after logging under `tag`, if a
/// variable is unset.
[[nodiscard]] std::optional<std::string> get_socket_dir(std::string_view tag);

/// @brief Sends one command over the request socket in socket_dir and returns the reply; empty on failure.
[[nodiscard]] std::string request(std::string_view socket_dir, std::string_view command, std::string_view tag);

}

// The i3 IPC that Sway and SwayFX speak: every message is a magic, a payload length and a type, both
// native-endian, then the payload.
namespace Ipc::I3 {

inline constexpr std::string_view k_magic{"i3-ipc"};
inline constexpr std::size_t      k_header_size{k_magic.size() + 2 * sizeof(uint32_t)};
inline constexpr std::size_t      k_max_message{std::size_t{16} * 1024 * 1024};

/// @brief Length and type of a message.
struct Header {
	uint32_t length{};
	uint32_t type{};
};

/// @brief Builds a whole message.
[[nodiscard]] std::string frame(uint32_t type, std::string_view payload);

/// @brief Decodes the first k_header_size bytes; nullopt, after logging under `tag`, if they are no header or
/// announce a payload over k_max_message.
[[nodiscard]] std::optional<Header> parse_header(std::string_view bytes, std::string_view tag);

/// @brief Sends a message and reads the reply's payload on a blocking socket; nullopt on failure.
[[nodiscard]] std::optional<std::string> request(int fd, uint32_t type, std::string_view payload, std::string_view tag);

}
