#pragma once

#include <cstdint>
#include <string_view>

#include "graphics/texture.hpp"
#include "utils/color.hpp"
#include "utils/struct.hpp"

namespace Wayland {
class Surface;
}

namespace Renderer {

/// @brief Initializes the GPU renderer and its shader pipelines; needs a surface that is ready.
void init();

// Destroy scene objects before calling shutdown, while the GPU surface still exists.
/// @brief Tears down the renderer; scene objects must be destroyed first while the GPU surface exists.
void shutdown();

// Several scenes on surfaces of different scales: set the target before updating each one, or its text is
// rasterized for another scale first and again when drawn.
/// @brief Sets the surface whose scale text is rasterized at outside of frames, or nullptr for a scale of 1.
/// It must neither move nor be destroyed while set.
void set_target(const Wayland::Surface* surface);

/// @brief Begins a render pass on `surface`, which must have been synced for this frame.
void begin_frame(Wayland::Surface& surface);

/// @brief Ends the render pass, commits, and presents. Each surface takes a frame of its own.
void end_frame();

/// @brief Number of frames submitted so far.
[[nodiscard]] uint64_t get_frame_index();

// Content -> texture. String / path handling lives here (not in the scene
// graph), because font rasterization and image decoding are renderer concerns.
// Text is rasterized at the surface scale and tagged with it so the scene graph
// can recover logical dimensions for layout.
/// @brief Loads an image file at `path` into a texture.
[[nodiscard]] Texture prepare_image(std::string_view path);

// Rasterization scale for text (physical pixels per logical pixel).
/// @brief Returns the rasterization scale for text (physical pixels per logical pixel).
[[nodiscard]] float get_text_scale();

/// @brief Rasterizes `text` in `font` at the current surface scale into a texture.
[[nodiscard]] Texture prepare_text(std::string_view text, FontHandle font);

/// @brief Rasterizes `text` in `font` at `scale` with subpixel offsets `sub_x`/`sub_y` into a texture.
[[nodiscard]] Texture
prepare_text(std::string_view text, FontHandle font, float scale, float sub_x = 0.f, float sub_y = 0.f);

/// @brief Draws a solid rectangle with corner `radius` and `opacity`.
void draw_rect(const Frame& frame, const Color& color, float radius, float opacity);

/// @brief Draws `texture` over `frame` sampling `uv`, multiplied by `tint`, with corner `radius` and `opacity`.
/// A mask texture is drawn as coverage of the tint alone.
void draw_image(const Frame& frame,
	const Texture&           texture,
	const UvRect&            uv,
	const Gradient&          tint,
	float                    radius,
	float                    opacity);

/// @brief Draws `texture` tinted by `color` with `opacity`.
void draw_text(const Frame& frame, const Texture& texture, FontHandle font, const Color& color, float opacity);

/// @brief Draws a ring/arc; `progress` in [0,1], `thickness`, `track` background, `opacity`.
void draw_ring(const Frame& frame,
	const Color&            color,
	const Color&            track,
	float                   progress,
	float                   thickness,
	float                   opacity);

/// @brief Pushes a scissor clip intersected with the current one.
void push_clip(const Frame& frame, float radius);

/// @brief Restores the previously pushed clip.
void pop_clip();

}
