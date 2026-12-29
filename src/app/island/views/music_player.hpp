#pragma once

#include "scene/context.hpp"
#include "scene/struct.hpp"
#include "utils/struct.hpp"

namespace MusicPlayerView {

/// @brief Size of the expanded player.
inline constexpr float k_width{410.f};
inline constexpr float k_height{165.f};

/// @brief Builds and starts the music player view on the given background.
void start(Object::Context& ctx, Object::Handle bg);

/// @brief Stops the music player and destroys its nodes.
void stop();

}
