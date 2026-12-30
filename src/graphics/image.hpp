#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "graphics/texture.hpp"
#include "utils/page_allocator.hpp"

namespace Image {

/// @brief Decoded 8-bit pixels, top-down, tightly packed: RGBA, or one coverage byte for a mask.
struct Pixels {
	int                 width_{};
	int                 height_{};
	Texture::Format     format_{};
	PageVector<uint8_t> data_{};
};

/// @brief Decodes an encoded image and center-crops it to a `side` x `side` square, area-averaged down.
[[nodiscard]] std::optional<Pixels> decode_square(std::span<const uint8_t> encoded, int side);

/// @brief Loads the image at `path`, center-crops it to the aspect of `width` x `height` and area-averages it down
/// to that size. Never enlarges: a smaller image keeps its resolution, cropped to the aspect. An SVG is drawn at
/// exactly that size.
[[nodiscard]] std::optional<Pixels> load_cover(const char* path, int width, int height);

/// @brief Loads a horizontal strip of `frames` square masks from `path`, area-averaged down to `side` px. The mask
/// is the alpha channel, or the grey itself in a file without one.
[[nodiscard]] std::optional<Pixels> load_strip(const char* path, int frames, int side);

}
