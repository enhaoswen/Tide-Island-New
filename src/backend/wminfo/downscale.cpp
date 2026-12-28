#include "backend/wminfo/downscale.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <utility>

#include <sys/mman.h>

#include "backend/worker.hpp"

using namespace std;

namespace WmInfo::Detail {

namespace {

// A column sum over this many rows of 8-bit values still fits 16 bits.
constexpr uint32_t k_max_u16_rows{UINT16_MAX / UINT8_MAX};

template<typename Acc>
void average(const PixelBuffer& source, uint32_t dw, uint32_t dh, uint8_t* out) {
	const auto [src, sw, sh, stride, layout]{source};
	const size_t row_bytes{size_t{sw} * 4};

	PageVector<uint32_t> xs(size_t{dw} + 1);
	for(uint32_t i{}; i <= dw; ++i)
		xs[i] = static_cast<uint32_t>(uint64_t{i} * sw / dw);
	PageVector<Acc> columns(row_bytes);

	for(uint32_t oy{}; oy < dh; ++oy) {
		const uint32_t y0{static_cast<uint32_t>(uint64_t{oy} * sh / dh)};
		const uint32_t y1{static_cast<uint32_t>(uint64_t{oy + 1} * sh / dh)};

		Acc* __restrict const col{columns.data()};
		{
			const uint8_t* __restrict const row{src + size_t{y0} * stride};
			for(size_t i{}; i < row_bytes; ++i)
				col[i] = row[i];
		}
		for(uint32_t y{y0 + 1}; y < y1; ++y) {
			const uint8_t* __restrict const row{src + size_t{y} * stride};
			for(size_t i{}; i < row_bytes; ++i)
				col[i] = static_cast<Acc>(col[i] + row[i]);
		}

		uint8_t* dst{out + size_t{oy} * dw * 4};
		for(uint32_t ox{}; ox < dw; ++ox, dst += 4) {
			uint64_t b{}, g{}, r{}, a{};
			for(uint32_t x{xs[ox]}; x < xs[ox + 1]; ++x) {
				const Acc* const p{col + size_t{x} * 4};
				b += p[2 - layout.red];
				g += p[1];
				r += p[layout.red];
				a += p[3];
			}
			const uint64_t count{uint64_t{y1 - y0} * (xs[ox + 1] - xs[ox])};
			const uint64_t alpha{layout.has_alpha ? a : 255 * count};
			if(alpha == 0) {
				ranges::fill_n(dst, 4, uint8_t{0});
				continue;
			}
			dst[0] = static_cast<uint8_t>(min<uint64_t>(255, (r * 255 + alpha / 2) / alpha));
			dst[1] = static_cast<uint8_t>(min<uint64_t>(255, (g * 255 + alpha / 2) / alpha));
			dst[2] = static_cast<uint8_t>(min<uint64_t>(255, (b * 255 + alpha / 2) / alpha));
			dst[3] = static_cast<uint8_t>((alpha + count / 2) / count);
		}
	}
}

struct ScaleJob final : Worker::Job {
	MappingPtr  mapping;
	PixelBuffer source{};
	ScaledFrame frame{};
	void        (*on_done)(ScaledFrame&&){};

	void run() override {
		if(mapping.use_count() == 1)
			return; // the window is gone
		frame.rgba.resize(size_t{frame.width} * frame.height * 4);
		const uint32_t rows{(source.height + frame.height - 1) / frame.height};
		const auto     scale{rows <= k_max_u16_rows ? average<uint16_t> : average<uint32_t>};
		scale(source, frame.width, frame.height, frame.rgba.data());
	}

	void finish() override { on_done(std::move(frame)); }
};

}

Mapping::~Mapping() {
	munmap(const_cast<uint8_t*>(data), size);
}

uint32_t scale_extent(uint32_t extent, double factor) {
	return clamp<uint32_t>(static_cast<uint32_t>(lround(extent * factor)), 1, extent);
}

void post_downscale(MappingPtr mapping,
	const PixelBuffer&         source,
	double                     factor,
	uint64_t                   watch_id,
	void (*on_done)(ScaledFrame&& frame)) {
	auto job{make_unique<ScaleJob>()};
	job->mapping = std::move(mapping);
	job->source  = source;
	job->frame   = {
		.watch_id = watch_id,
		.factor   = factor,
		.width    = scale_extent(source.width, factor),
		.height   = scale_extent(source.height, factor),
	};
	job->on_done = on_done;
	Worker::post(std::move(job));
}

bool update_image(Image& image, ScaledFrame&& frame) {
	const auto [width, height]{pair{static_cast<uint16_t>(frame.width), static_cast<uint16_t>(frame.height)}};
	if(frame.rgba.empty() ||
		(image.serial != 0 && image.width == width && image.height == height && image.rgba == frame.rgba))
		return false;
	image.width  = width;
	image.height = height;
	image.rgba   = std::move(frame.rgba);
	++image.serial;
	return true;
}

}
