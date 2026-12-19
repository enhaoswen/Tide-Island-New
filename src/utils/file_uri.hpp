#pragma once

#include <charconv>
#include <string>
#include <string_view>
#include <system_error>

namespace Utils {

/// @brief Decodes a local file:// URI into a path; empty if it is not one, names another host, or is malformed.
[[nodiscard]] inline std::string file_uri_to_path(std::string_view uri) {
	constexpr std::string_view k_scheme{"file://"};
	if(!uri.starts_with(k_scheme))
		return {};
	uri.remove_prefix(k_scheme.size());
	if(uri.starts_with("localhost/"))
		uri.remove_prefix(std::string_view{"localhost"}.size());
	if(!uri.starts_with('/'))
		return {};
	uri = uri.substr(0, uri.find_first_of("?#"));
	std::string path;
	path.reserve(uri.size());
	while(!uri.empty()) {
		if(uri.front() != '%') {
			path += uri.front();
			uri.remove_prefix(1);
			continue;
		}
		unsigned   byte{};
		const auto [end, error]{uri.size() < 3
			? std::from_chars_result{uri.data(), std::errc::invalid_argument}
			: std::from_chars(uri.data() + 1, uri.data() + 3, byte, 16),};
		if(error != std::errc{} || end != uri.data() + 3 || byte == 0)
			return {};
		path += static_cast<char>(byte);
		uri.remove_prefix(3);
	}
	return path;
}

}
