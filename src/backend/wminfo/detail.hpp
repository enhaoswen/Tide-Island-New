#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <memory_resource>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "backend/wminfo/wminfo.hpp"

// Helpers shared by the backends; private to the wminfo layer.

namespace WmInfo::Detail {

using Workspaces = std::array<Workspace, k_workspace_count>;
using Monitors   = std::pmr::vector<Monitor>;

/// @brief Parses a hexadecimal window identifier, with or without the 0x prefix; returns 0 on error.
inline uint64_t parse_hex(std::string_view s) {
	if(s.starts_with("0x"))
		s.remove_prefix(2);
	uint64_t value{};
	const auto [end, ec]{std::from_chars(s.data(), s.data() + s.size(), value, 16)};
	return ec == std::errc{} && end == s.data() + s.size() ? value : 0;
}

/// @brief Returns workspaces 1 to k_workspace_count, all absent: the state of a stopped backend.
constexpr Workspaces absent_workspaces() {
	Workspaces out{};
	for(int32_t i{}; i < k_workspace_count; ++i)
		out[static_cast<size_t>(i)].id = i + 1;
	return out;
}

/// @brief Returns true for ids 1 to k_workspace_count.
constexpr bool is_tracked(int64_t id) {
	return id >= 1 && id <= k_workspace_count;
}

/// @brief Clamps to the uint16_t range.
constexpr uint16_t to_u16(int64_t v) {
	return static_cast<uint16_t>(std::clamp<int64_t>(v, 0, UINT16_MAX));
}

/// @brief Frees a container's storage; assigning {} keeps the capacity.
template<typename C>
void release(C& c) {
	C{c.get_allocator()}.swap(c);
}

/// @brief The focused window's strings, kept in a backend's arena.
class Focus {
public:
	explicit Focus(std::pmr::memory_resource* resource) :
		title_{resource},
		app_id_{resource} {}

	/// @brief Stores a new focused window; returns Update::Focus if it differs from the stored one.
	[[nodiscard]] Update set(std::string_view title, std::string_view app_id) {
		if(title == title_ && app_id == app_id_)
			return Update::None;
		title_.assign(title);
		app_id_.assign(app_id);
		return Update::Focus;
	}

	/// @brief Forgets the focused window; returns Update::Focus if one was stored.
	[[nodiscard]] Update clear() { return set({}, {}); }

	/// @brief Frees both strings; call before releasing the arena.
	void release() {
		std::pmr::string{title_.get_allocator()}.swap(title_);
		std::pmr::string{app_id_.get_allocator()}.swap(app_id_);
	}

	/// @brief Returns views of the stored strings.
	[[nodiscard]] FocusedWindow get() const { return {.title = title_, .app_id = app_id_}; }

private:
	std::pmr::string title_;
	std::pmr::string app_id_;
};

/// @brief Returns freed heap memory to the system.
void trim_heap();

/// @brief Calls the listener if anything changed.
inline void notify(void (*listener)(Update), Update u) {
	if(u != Update::None && listener)
		listener(u);
}

/// @brief Publishes a new state and reports what changed: Workspaces for any difference, Active when the active
/// workspace or the focused monitor moved.
Update commit(Monitors& monitors,
	Workspaces&         workspaces,
	int32_t&            active,
	Monitors&&          new_monitors,
	const Workspaces&   new_workspaces,
	int32_t             new_active);

/// @brief Connects a blocking stream socket to a Unix path with 1 s send and receive timeouts, so a hung
/// compositor cannot hang the island; returns -1 and logs under `tag` on failure.
[[nodiscard]] int connect_unix(std::string_view path, std::string_view tag);

/// @brief Writes all of data; logs under `tag` and returns false on failure.
[[nodiscard]] bool send_all(int fd, std::string_view data, std::string_view tag);

/// @brief Sets O_NONBLOCK; logs under `tag` and returns false on failure.
[[nodiscard]] bool set_nonblocking(int fd, std::string_view tag);

/// @brief Reads everything available from a non-blocking descriptor into out; returns false once the peer
/// closed or an error occurred, after logging under `tag`.
[[nodiscard]] bool read_available(int fd, std::pmr::string& out, std::string_view tag);

}
