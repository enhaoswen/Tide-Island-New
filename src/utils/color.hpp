#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <source_location>
#include <string>
#include <string_view>

// input can be #RRGGBB or #RRGGBBAA
// But not rgb(a,b,c) or rgba(a,b,c,d)

// Ex. #AABBCC or #AABBCCDD
// but not rgb(1,2,3) or rgba(1,2,3,4)

// Values are normalized RGBA in [0, 1], rather than [0, 255].
// Ex. opaque black = {0.0, 0.0, 0.0, 1.0}
// opaque red = {1.0, 0.0, 0.0, 1.0}

namespace ColorDetail {

using Rgba = std::array<float, 4>;

/// @brief Returns true when value is neither NaN nor infinite.
constexpr bool is_finite(float value) {
	return value == value && value <= std::numeric_limits<float>::max() && value >= -std::numeric_limits<float>::max();
}

/// @brief Converts one hexadecimal digit to its value, or -1 when it is not a digit.
constexpr int hex_digit(char c) {
	if(c >= '0' && c <= '9')
		return c - '0';
	if(c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if(c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

/// @brief Parses #RRGGBB or #RRGGBBAA into normalized RGBA.
constexpr std::expected<Rgba, std::string_view> hex_to_rgba(std::string_view str) {
	if(str.size() != 7 && str.size() != 9)
		return std::unexpected("Color must be #RRGGBB or #RRGGBBAA");

	if(str[0] != '#')
		return std::unexpected("Color must start with '#'");

	const auto byte = [&](size_t pos) {
		const int high{hex_digit(str[pos])};
		const int low{hex_digit(str[pos + 1])};

		if(high < 0 || low < 0)
			return -1;

		return high * 16 + low;
	};

	const int r{byte(1)};
	const int g{byte(3)};
	const int b{byte(5)};
	const int a{str.size() == 9 ? byte(7) : 255};

	if(r < 0 || g < 0 || b < 0 || a < 0)
		return std::unexpected("Color contains invalid hexadecimal digits");

	return Rgba{
		static_cast<float>(r) / 255.f,
		static_cast<float>(g) / 255.f,
		static_cast<float>(b) / 255.f,
		static_cast<float>(a) / 255.f,
	};
}

/// @brief Reports an invalid Color during constant evaluation; aborts at runtime.
[[noreturn]] void constant_error(std::string_view message);

/// @brief Parses input, logging an error and returning nullopt on failure.
[[nodiscard]] std::optional<Rgba> parse_or_log(std::string_view input, std::source_location location);

/// @brief Validates color, logging an error and returning nullopt on failure.
[[nodiscard]] std::optional<Rgba> validated_or_log(Rgba color, std::source_location location);

}

/// @brief RGBA color with normalized components in [0, 1].
class Color {
private:
	std::array<float, 4> color_{0.f, 0.f, 0.f, 1.f};

	struct PresetTag {};

	constexpr Color(PresetTag, uint8_t r, uint8_t g, uint8_t b) :
		color_{
			static_cast<float>(r) / 255.f,
			static_cast<float>(g) / 255.f,
			static_cast<float>(b) / 255.f,
			1.f,
		} {}

public:
	/// @brief Opaque black preset.
	static const Color k_black;
	/// @brief Opaque white preset.
	static const Color k_white;
	/// @brief Opaque gray preset.
	static const Color k_gray;
	/// @brief Opaque silver preset.
	static const Color k_silver;
	/// @brief Opaque red preset.
	static const Color k_red;
	/// @brief Opaque maroon preset.
	static const Color k_maroon;
	/// @brief Opaque yellow preset.
	static const Color k_yellow;
	/// @brief Opaque olive preset.
	static const Color k_olive;
	/// @brief Opaque lime preset.
	static const Color k_lime;
	/// @brief Opaque green preset.
	static const Color k_green;
	/// @brief Opaque cyan preset.
	static const Color k_cyan;
	/// @brief Opaque teal preset.
	static const Color k_teal;
	/// @brief Opaque blue preset.
	static const Color k_blue;
	/// @brief Opaque navy preset.
	static const Color k_navy;
	/// @brief Opaque magenta preset.
	static const Color k_magenta;
	/// @brief Opaque purple preset.
	static const Color k_purple;

	/// @brief Default-constructs opaque black.
	constexpr Color() = default;

	/// @brief Constructs from a #RRGGBB or #RRGGBBAA string, logging on error.
	///        An invalid string fails to compile when constructed in a constant expression.
	constexpr Color(std::string_view color, std::source_location location = std::source_location::current()) {
		if consteval {
			const auto parsed{ColorDetail::hex_to_rgba(color)};
			if(!parsed)
				ColorDetail::constant_error(parsed.error());
			else
				color_ = *parsed;
		} else {
			if(const auto parsed{ColorDetail::parse_or_log(color, location)})
				color_ = *parsed;
		}
	}

	/// @brief Constructs from normalized RGB components with opaque alpha.
	constexpr Color(std::array<float, 3> arg_color, std::source_location location = std::source_location::current()) :
		Color(std::array<float, 4>{arg_color[0], arg_color[1], arg_color[2], 1.f}, location) {}

	/// @brief Constructs from normalized RGBA components, logging on error.
	///        Out-of-range components fail to compile when constructed in a constant expression.
	constexpr Color(std::array<float, 4> arg_color, std::source_location location = std::source_location::current()) {
		if consteval {
			for(const float f : arg_color) {
				if(!ColorDetail::is_finite(f) || f > 1.f || f < 0.f)
					ColorDetail::constant_error("Color components must be finite and in [0, 1]");
			}
			color_ = arg_color;
		} else {
			if(const auto validated{ColorDetail::validated_or_log(arg_color, location)})
				color_ = *validated;
		}
	}

	/// @brief Constructs from normalized RGBA components, logging on error.
	constexpr Color(float    r,
		float                g,
		float                b,
		float                a,
		std::source_location location = std::source_location::current()) :
		Color(std::array<float, 4>{r, g, b, a}, location) {}

	/// @brief Constructs from normalized RGB components with opaque alpha.
	constexpr Color(float r, float g, float b, std::source_location location = std::source_location::current()) :
		Color(std::array<float, 4>{r, g, b, 1.f}, location) {}

	/// @brief Parses a #RRGGBB or #RRGGBBAA string into a Color.
	[[nodiscard]] static constexpr std::expected<Color, std::string_view> parse(std::string_view input) {
		const auto parsed{ColorDetail::hex_to_rgba(input)};
		if(!parsed)
			return std::unexpected(parsed.error());

		Color result{};
		result.color_ = *parsed;
		return result;
	}

	/// @brief Formats the color as #RRGGBBAA.
	[[nodiscard]] std::string to_string() const;

	/// @brief Returns the normalized RGBA components.
	[[nodiscard]] constexpr std::array<float, 4> get_rgba() const { return color_; }

	/// @brief Returns a reference to the component at index.
	[[nodiscard]] constexpr float& operator[](size_t index) { return color_[index]; }

	/// @brief Returns a const reference to the component at index.
	[[nodiscard]] constexpr const float& operator[](size_t index) const { return color_[index]; }
};

inline constexpr Color Color::k_black{PresetTag{}, 0, 0, 0};
inline constexpr Color Color::k_white{PresetTag{}, 255, 255, 255};
inline constexpr Color Color::k_gray{PresetTag{}, 128, 128, 128};
inline constexpr Color Color::k_silver{PresetTag{}, 192, 192, 192};
inline constexpr Color Color::k_red{PresetTag{}, 255, 0, 0};
inline constexpr Color Color::k_maroon{PresetTag{}, 128, 0, 0};
inline constexpr Color Color::k_yellow{PresetTag{}, 255, 255, 0};
inline constexpr Color Color::k_olive{PresetTag{}, 128, 128, 0};
inline constexpr Color Color::k_lime{PresetTag{}, 0, 255, 0};
inline constexpr Color Color::k_green{PresetTag{}, 0, 128, 0};
inline constexpr Color Color::k_cyan{PresetTag{}, 0, 255, 255};
inline constexpr Color Color::k_teal{PresetTag{}, 0, 128, 128};
inline constexpr Color Color::k_blue{PresetTag{}, 0, 0, 255};
inline constexpr Color Color::k_navy{PresetTag{}, 0, 0, 128};
inline constexpr Color Color::k_magenta{PresetTag{}, 255, 0, 255};
inline constexpr Color Color::k_purple{PresetTag{}, 128, 0, 128};

/// @brief Linear blend from `from_` to `to_` across a node's box. `angle_` is in degrees, clockwise from
/// left-to-right, so 90 runs top to bottom; the ends land on the box's corners, as in CSS.
struct Gradient {
	Color from_{Color::k_white};
	Color to_{Color::k_white};
	float angle_{};
};

