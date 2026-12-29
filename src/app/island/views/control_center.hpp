#pragma once

#include <scene/context.hpp>

#include "app/island/views/widgets.hpp"
#include "graphics/text.hpp"

namespace ControlCenter {

/// @brief Width of the control center page.
inline constexpr float k_width{420.f};

/// @brief Returns the page height, which is smaller on machines without a backlight.
[[nodiscard]] float get_height();

/// @brief Fonts the control center shares with its Wi-Fi and Bluetooth pages: header line, titles, status lines.
struct Fonts {
	Text::Font major_font{Widgets::k_font_family, 18, Text::Weight::Bold};
	Text::Font label_font{Widgets::k_font_family, 15, Text::Weight::Bold};
	Text::Font caption_font{Widgets::k_font_family, 12, Text::Weight::Medium};
};

struct Callbacks {
	void (*on_wifi_clicked)();
	void (*on_bt_clicked)();
};

void start(Object::Context& ctx, Object::Handle page, Callbacks callbacks);

void stop();

}
