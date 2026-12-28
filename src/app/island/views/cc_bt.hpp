#pragma once

#include "app/island/views/control_center.hpp"
#include "scene/context.hpp"

namespace CcBT {

/// @brief Builds the Bluetooth page into `page` and starts the Bluetooth backend; `on_back` returns to the control
/// center.
void start(Object::Context& ctx, Object::Handle page, ControlCenter::Fonts fonts, void (*on_back)());

/// @brief Destroys the page and stops the Bluetooth backend.
void stop();

}
