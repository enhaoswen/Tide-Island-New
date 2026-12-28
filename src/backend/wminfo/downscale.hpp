#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

#include "backend/wminfo/wminfo.hpp"
#include "utils/page_allocator.hpp"

// Turns captured window buffers into WmInfo::Image; private to the wminfo layer.

namespace WmInfo::Detail {

/// @brief Where the channels of a premultiplied 32-bit pixel are; green is at byte 1.
struct PixelLayout {
	bool    has_alpha{};
	uint8_t red{}; // byte offset of red; blue is at 2 - red
};

struct PixelBuffer {
	const uint8_t* data{};
	uint32_t       width{};
	uint32_t       height{};
	size_t         stride{};
	PixelLayout    layout{};
};

/// @brief Read-only shared memory, unmapped by the destructor.
struct Mapping {
	const uint8_t* data{};
	size_t         size{};

	Mapping(const uint8_t* arg_data, size_t arg_size) :
		data{arg_data},
		size{arg_size} {}

	Mapping(const Mapping&) = delete;

	Mapping& operator=(const Mapping&) = delete;

	~Mapping();
};

using MappingPtr = std::shared_ptr<const Mapping>;

struct ScaledFrame {
	uint64_t            watch_id{};
	double              factor{};
	uint32_t            width{};
	uint32_t            height{};
	PageVector<uint8_t> rgba{}; // empty if the mapping had no other owner left
};

/// @brief Returns the image extent for a buffer extent.
[[nodiscard]] uint32_t scale_extent(uint32_t extent, double factor);

/// @brief Averages source, which lies in mapping, down by factor (at most 1) on the worker, then calls on_done on
/// the main thread. The mapping lives until then, even if the window goes.
void post_downscale(MappingPtr mapping,
	const PixelBuffer&         source,
	double                     factor,
	uint64_t                   watch_id,
	void (*on_done)(ScaledFrame&& frame));

/// @brief Stores a new frame and raises the serial; returns false, changing nothing, if it is empty or equals the
/// last one.
bool update_image(Image& image, ScaledFrame&& frame);

}
