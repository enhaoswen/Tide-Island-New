#pragma once

#include <optional>
#include <string>

#include "graphics/image.hpp"

// Image::load_cover with the scaled result kept on disk, one file per size, so that it can be shown at once the
// next time without staying in memory.

namespace CoverCache {

/// @brief Returns the cover if it is cached and the image has not changed since. Takes well under a millisecond.
[[nodiscard]] std::optional<Image::Pixels> find(const std::string& path, int width, int height);

/// @brief Decodes the cover and caches it. Slow; may run on any thread, but not twice at the same time.
[[nodiscard]] std::optional<Image::Pixels> load(const std::string& path, int width, int height);

}
