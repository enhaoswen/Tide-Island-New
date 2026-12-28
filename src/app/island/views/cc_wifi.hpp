#pragma once

#include "app/island/views/control_center.hpp"
#include "scene/context.hpp"

namespace CcWifi {

/// @brief Builds the Wi-Fi page into `page` and starts the Wi-Fi backend; `on_back` returns to the control center.
void start(Object::Context& ctx, Object::Handle page, ControlCenter::Fonts fonts, void (*on_back)());

/// @brief Destroys the page and stops the Wi-Fi backend.
void stop();

}
