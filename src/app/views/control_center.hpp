#pragma once

#include <scene/context.hpp>

namespace ControlCenter {

/// @brief Size of the control center page.
inline constexpr float k_width{420.f};
inline constexpr float k_height{352.f};

/// @brief Fonts of the control center: header line, then switch titles and their status.
struct Fonts {
	FontHandle major_font{};
	FontHandle minor_font{};
	FontHandle label_font{};
	FontHandle caption_font{};
};

struct Callbacks {
	void (*on_wifi_clicked)();
	void (*on_bt_clicked)();
};

void start(Object::Context& ctx, Object::Handle page, Fonts fonts, Callbacks callbacks);

void stop();

}
