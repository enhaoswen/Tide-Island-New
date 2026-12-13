#include "utils/color.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <source_location>
#include <string_view>

#include "utils/log.hpp"

using namespace std;

namespace {

using Rgba = array<float, 4>;

string array_to_string(const Rgba& arr) {
	string result{};

	for(size_t i{}; i < arr.size(); ++i) {
		if(i)
			result += ',';

		result += format("{}", arr[i]);
	}

	return result;
}

}

namespace ColorDetail {

[[noreturn]] void constant_error(string_view message) {
	Log::logger(Log::LogLevel::Error, R"_(invalid constexpr Color, value="{}")_", message);
	abort();
}

optional<Rgba> parse_or_log(string_view input, source_location location) {
	const auto parsed{hex_to_rgba(input)};
	if(!parsed) {
		Log::logger(Log::LogLevel::Error,
			R"_({}:{}: {}, value="{}")_",
			location.file_name(),
			location.line(),
			parsed.error(),
			input);
		return nullopt;
	}

	return *parsed;
}

optional<Rgba> validated_or_log(Rgba color, source_location location) {
	for(const float f : color) {
		if(!is_finite(f) || f > 1.f || f < 0.f) {
			Log::logger(Log::LogLevel::Error,
				R"_({}:{}: Unsupported color type, value="{}")_",
				location.file_name(),
				location.line(),
				array_to_string(color));
			return nullopt;
		}
	}

	return color;
}

}

string Color::to_string() const {
	const auto byte = [](float value) {
		if(!ColorDetail::is_finite(value))
			return 0;
		return static_cast<int>(round(clamp(value, 0.f, 1.f) * 255.f));
	};

	return format("#{:02x}{:02x}{:02x}{:02x}", byte(color_[0]), byte(color_[1]), byte(color_[2]), byte(color_[3]));
}
