#pragma once

#include "scene/struct.hpp"

namespace Launcher {

void start();

void draw_if_ready();

void stop();

/// @brief Opens the launcher, or closes it if it is open.
void toggle();

}
