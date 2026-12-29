#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <string_view>

#include "scene/context.hpp"
#include "utils/color.hpp"
#include "utils/struct.hpp"

// Building blocks shared by the collapsed pages.
namespace Widgets {

inline constexpr std::string_view k_font_family{"Sans Serif"};

inline constexpr float k_page_height{38.f};
inline constexpr float k_page_min_width{220.f};
inline constexpr float k_page_max_width{640.f};
inline constexpr float k_bar_gap{3.f};
inline constexpr float k_bar_max_height{18.f};

/// @brief Returns the width of a row of `count` bars.
[[nodiscard]] constexpr float bars_width(size_t count, float bar_width) {
	return static_cast<float>(count) * bar_width + static_cast<float>(count - 1) * k_bar_gap;
}

/// @brief Returns a centered row layout.
[[nodiscard]] Object::LayoutData row(float spacing);

/// @brief Creates an empty text node with a font and color.
Object::Handle make_text(Object::Context& ctx, Object::Handle parent, FontHandle font, const Color& color);

/// @brief Creates a rounded cover box and returns the image node inside it.
Object::Handle make_art(Object::Context& ctx, Object::Handle parent, const Frame& frame, const Color& placeholder);

/// @brief Uploads the current cover into `image`, hiding it when there is none.
void refresh_art(Object::Context& ctx, Object::Handle image);

/// @brief Creates one bar per element of `bars` and returns their group.
Object::Handle make_bars(Object::Context& ctx,
	Object::Handle                        parent,
	std::span<Object::Handle>             bars,
	float                                 bar_width,
	const Frame&                          frame);

/// @brief Sets bar i to spectrum band i; inactive bars rest at the minimum.
void set_bars(Object::Context& ctx, std::span<const Object::Handle> bars, bool is_active);

/// @brief Starts or stops this caller's use of the audio spectrum; capture runs while anyone holds it.
void hold_spectrum(bool& is_holding, bool should_hold);

/// @brief Sets a property, either with a spring or immediately.
void move_to(Object::Context& ctx, Object::Handle h, Prop p, float value, bool should_animate);

/// @brief Cuts UTF-8 text to `max_width` pixels, ending it with an ellipsis.
[[nodiscard]] std::string elide(std::string_view text, FontHandle font, float max_width);

/// @brief Current local time as the clock shows it, following the 12/24h setting.
[[nodiscard]] std::string format_time();

}
