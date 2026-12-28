#pragma once

#include "basic.hpp"
#include "graphics/texture.hpp"
#include "utils/color.hpp"
#include "utils/struct.hpp"


namespace Object {

/// @brief Description of a root to create
struct RootDesc {
	Frame frame_{};
};

/// @brief Description of a rectangle to create.
struct RectDesc {
	Frame     frame_{}; // leave it empty if u don't need it
	Color     color_{};
	float     radius_{};
	SizeMode  size_mode_{};
	Direction direction_{};
	Justify   justify_{};
	Alignment alignment_{};
};

/// @brief Description of an image to create.
struct ImageDesc {
	Frame     frame_{};
	Texture   texture_{};
	float     radius_{};
	SizeMode  size_mode_{};
	Direction direction_{};
	Justify   justify_{};
	Alignment alignment_{};
};

/// @brief Description of a text node to create.
struct TextDesc {
	Frame      frame_{};
	Texture    texture_{};
	FontHandle font_{};
	Color      color_{};
};

/// @brief Description of a ring to create.
struct RingDesc {
	Frame                frame_{};
	Color                color_{};
	std::optional<Color> track_{};
	float                progress_{};
	float                thickness_{4.f};
};

Handle create_root(RootDesc desc);

Handle create_rect(RectDesc desc);

}
