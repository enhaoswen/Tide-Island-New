#pragma once

#include "context.hpp"

namespace Object {

/// @brief Draws the whole scene graph; call it between Renderer::begin_frame() and Renderer::end_frame().
void draw(Context& ctx);

}
