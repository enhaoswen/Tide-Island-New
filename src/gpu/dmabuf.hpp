#pragma once

#include <array>
#include <cstdint>
#include <span>

#include <sys/types.h>

// Buffers the compositor draws into and this process samples, so that the pixels never leave the GPU at full size.
// Like GpuSurface, each executable compiles in one implementation. Main thread only, outside a frame.

namespace Dmabuf {

struct Plane {
	int      fd{-1};
	uint32_t offset{};
	uint32_t stride{};
};

/// @brief How the buffer is described to the compositor.
struct Layout {
	uint64_t             modifier{};
	uint32_t             plane_count{};
	std::array<Plane, 4> planes{}; // the buffer keeps the descriptors
};

struct Buffer;

/// @brief Prepares read_scaled ahead of its first use, which would otherwise wait for the shader compiler. Needs
/// the graphics device.
void init();

/// @brief Returns true if this process renders on `device`, the compositor's, and can share buffers with it.
[[nodiscard]] bool is_supported(dev_t device);

/// @brief Allocates a buffer with one of the modifiers; returns nullptr if none works here.
/// @param format DRM fourcc with 8 bits per channel.
[[nodiscard]] Buffer* create(uint32_t width, uint32_t height, uint32_t format, std::span<const uint64_t> modifiers);

[[nodiscard]] const Layout& get_layout(const Buffer& buffer);

/// @brief Frees the buffer; nullptr is ignored.
void destroy(Buffer* buffer);

/// @brief Averages the premultiplied buffer down to width x height, at most its own size, and reads that back as
/// straight RGBA; returns false on failure.
[[nodiscard]] bool read_scaled(const Buffer& buffer, uint32_t width, uint32_t height, std::span<uint8_t> rgba);

/// @brief Frees what is kept between buffers, all of which must be destroyed.
void release();

/// @brief Undoes init; needs the graphics device.
void shutdown();

}
