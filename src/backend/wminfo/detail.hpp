#pragma once

#include <charconv>
#include <cstdint>
#include <string_view>
#include <system_error>

namespace WmInfo::Detail {

/// @brief Parses a hexadecimal window identifier, with or without the 0x prefix; returns 0 on error.
inline uint64_t parse_hex(std::string_view s) {
	if(s.starts_with("0x"))
		s.remove_prefix(2);
	uint64_t value{};
	const auto [end, ec]{std::from_chars(s.data(), s.data() + s.size(), value, 16)};
	return ec == std::errc{} && end == s.data() + s.size() ? value : 0;
}

}
