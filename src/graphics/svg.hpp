#pragma once

#include <optional>

#include "graphics/image.hpp"

namespace Svg {

/// @brief Draws the SVG at `path` as RGBA, scaled to cover `width` x `height` and centered. Filters, masks and text
/// are not supported.
[[nodiscard]] std::optional<Image::Pixels> load_cover(const char* path, int width, int height);

}
