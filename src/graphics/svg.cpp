#include "graphics/svg.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <new>

// What nanosvg includes, read before malloc and free are renamed for it.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "utils/log.hpp"
#include "utils/page_allocator.hpp"
#include "utils/page_resource.hpp"

using namespace std;

namespace {

// nanosvg makes many small allocations. While one of its images is worked on, they come from pages of their own
// instead of the malloc heap, which would keep some of them.
thread_local PageResource* memory{};

// Precedes each block, as free and realloc are not told the size.
struct alignas(max_align_t) Header {
	size_t bytes{};
};

void* svg_malloc(size_t bytes) {
	const size_t total{sizeof(Header) + bytes};
	return new(memory->allocate(total)) Header{total} + 1;
}

void svg_free(void* p) {
	if(!p)
		return;
	Header* const header{static_cast<Header*>(p) - 1};
	memory->deallocate(header, header->bytes);
}

void* svg_realloc(void* p, size_t bytes) {
	void* const moved{svg_malloc(bytes)};
	if(p) {
		memcpy(moved, p, min(bytes, (static_cast<Header*>(p) - 1)->bytes - sizeof(Header)));
		svg_free(p);
	}
	return moved;
}

}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#ifndef __clang__
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif
#define malloc  svg_malloc
#define realloc svg_realloc
#define free    svg_free
#define NANOSVG_IMPLEMENTATION
#include "nanosvg.h"
#define NANOSVGRAST_IMPLEMENTATION
#include "nanosvgrast.h"
#undef malloc
#undef realloc
#undef free
#pragma GCC diagnostic pop

namespace {

// Nothing is deleted one by one: the pages go all at once with `pages`.
optional<Image::Pixels> draw(const char* path, int width, int height) {
	NSVGimage* const image{nsvgParseFromFile(path, "px", 96.f)};
	if(!image || !(image->width > 0.f) || !(image->height > 0.f))
		return nullopt;

	const float scale{
		max(static_cast<float>(width) / image->width, static_cast<float>(height) / image->height),
	};
	const float x{(static_cast<float>(width) - image->width * scale) / 2.f};
	const float y{(static_cast<float>(height) - image->height * scale) / 2.f};

	Image::Pixels pixels{width,
		height,
		Texture::Format::RGBA8,
		PageVector<uint8_t>(static_cast<size_t>(width) * static_cast<size_t>(height) * 4)};
	nsvgRasterize(nsvgCreateRasterizer(), image, x, y, scale, pixels.data_.data(), width, height, width * 4);
	return pixels;
}

}

namespace Svg {

optional<Image::Pixels> load_cover(const char* path, int width, int height) {
	PageResource pages{};
	memory = &pages;
	auto pixels{draw(path, width, height)};
	memory = nullptr;
	if(!pixels)
		Log::logger(Log::LogLevel::Warning, R"_(Failed to load SVG path="{}")_", path);
	return pixels;
}

}
