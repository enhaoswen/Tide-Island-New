#include "graphics/image.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string_view>

#include "stb_image.h"
#include "graphics/svg.hpp"
#include "utils/log.hpp"

using namespace std;

namespace {

using StbPixels = unique_ptr<unsigned char, decltype(&stbi_image_free)>;

// Center-crops RGBA pixels to the aspect of width x height and area-averages them down; never enlarges.
Image::Pixels shrink_to_cover(const uint8_t* src, int w, int h, int width, int height) {
	const double ratio{min(static_cast<double>(w) / width, static_cast<double>(h) / height)};
	const int    crop_w{clamp(static_cast<int>(lround(width * ratio)), 1, w)};
	const int    crop_h{clamp(static_cast<int>(lround(height * ratio)), 1, h)};
	const int    x0{(w - crop_w) / 2};
	const int    y0{(h - crop_h) / 2};
	const int    out_w{min(width, crop_w)};
	const int    out_h{min(height, crop_h)};

	// First source pixel of output pixel `o`; 64-bit, as the product overflows int on large images.
	const auto edge{[](int o, int crop, int out) { return static_cast<int>(static_cast<int64_t>(o) * crop / out); }};

	Image::Pixels pixels{out_w,
		out_h,
		Texture::Format::RGBA8,
		PageVector<uint8_t>(static_cast<size_t>(out_w) * static_cast<size_t>(out_h) * 4)};
	uint8_t* dst{pixels.data_.data()};
	for(int oy{0}; oy < out_h; ++oy) {
		const int sy0{y0 + edge(oy, crop_h, out_h)};
		const int sy1{y0 + edge(oy + 1, crop_h, out_h)};
		for(int ox{0}; ox < out_w; ++ox, dst += 4) {
			const int sx0{x0 + edge(ox, crop_w, out_w)};
			const int sx1{x0 + edge(ox + 1, crop_w, out_w)};

			uint64_t sum[4]{};
			for(int sy{sy0}; sy < sy1; ++sy) {
				const uint8_t* row{src + (static_cast<size_t>(sy) * static_cast<size_t>(w) + static_cast<size_t>(sx0)) * 4};
				for(int sx{sx0}; sx < sx1; ++sx, row += 4)
					for(int c{0}; c < 4; ++c)
						sum[c] += row[c];
			}
			const uint64_t n{static_cast<uint64_t>(sy1 - sy0) * static_cast<uint64_t>(sx1 - sx0)};
			for(int c{0}; c < 4; ++c)
				dst[c] = static_cast<uint8_t>((sum[c] + n / 2) / n);
		}
	}
	return pixels;
}

}

namespace Image {
optional<Image::Pixels> decode_square(span<const uint8_t> encoded, int side) {
	if(encoded.empty() || side <= 0 || encoded.size() > static_cast<size_t>(numeric_limits<int>::max()))
		return nullopt;

	int             w{}, h{}, channels{};
	const StbPixels src{
		stbi_load_from_memory(encoded.data(), static_cast<int>(encoded.size()), &w, &h, &channels, 4),
		&stbi_image_free};
	if(!src) {
		Log::logger(Log::LogLevel::Warning, "Failed to decode image: {}", stbi_failure_reason());
		return nullopt;
	}
	return shrink_to_cover(src.get(), w, h, side, side);
}

optional<Pixels> load_cover(const char* path, int width, int height) {
	if(width <= 0 || height <= 0)
		return nullopt;
	if(string_view{path}.ends_with(".svg"))
		return Svg::load_cover(path, width, height);

	int             w{}, h{}, channels{};
	const StbPixels src{stbi_load(path, &w, &h, &channels, 4), &stbi_image_free};
	if(!src) {
		Log::logger(Log::LogLevel::Warning, R"_(Failed to load image path="{}": {})_", path, stbi_failure_reason());
		return nullopt;
	}
	return shrink_to_cover(src.get(), w, h, width, height);
}

optional<Pixels> load_strip(const char* path, int frames, int side) {
	// Native channels: the last one is alpha, or the grey itself in a one-channel file.
	int                                                         w{}, h{}, channels{};
	const unique_ptr<unsigned char, decltype(&stbi_image_free)> src{stbi_load(path, &w, &h, &channels, 0),
		&stbi_image_free};
	if(!src) {
		Log::logger(Log::LogLevel::Warning, R"_(Failed to load image path="{}": {})_", path, stbi_failure_reason());
		return nullopt;
	}
	if(frames <= 0 || side <= 0 || w != h * frames || channels == 3) {
		Log::logger(Log::LogLevel::Warning, R"_(Not a strip of {} square masks, path="{}")_", frames, path);
		return nullopt;
	}

	const int cell{h};
	const int out{min(side, cell)};
	const int ow{out * frames};

	struct Tap {
		int   i_{};
		float w_{};
	};

	vector<vector<Tap>> taps(static_cast<size_t>(out));
	const float         ratio{static_cast<float>(cell) / static_cast<float>(out)};
	for(int o{0}; o < out; ++o) {
		const float a{static_cast<float>(o) * ratio}, b{a + ratio};
		for(int i{static_cast<int>(a)}; static_cast<float>(i) < b && i < cell; ++i) {
			const float cover{min(b, static_cast<float>(i + 1)) - max(a, static_cast<float>(i))};
			if(cover > 0.f)
				taps[static_cast<size_t>(o)].push_back({i, cover / ratio});
		}
	}

	const size_t        alpha{static_cast<size_t>(channels - 1)};
	PageVector<float>   mid(static_cast<size_t>(out) * h);
	Pixels              pixels{ow, out, Texture::Format::R8, PageVector<uint8_t>(static_cast<size_t>(ow) * out)};
	for(int f{0}; f < frames; ++f) {
		ranges::fill(mid, 0.f);
		for(int y{0}; y < cell; ++y) {
			const uint8_t* row{src.get() + (static_cast<size_t>(y) * w + static_cast<size_t>(f) * cell) * channels};
			for(int o{0}; o < out; ++o) {
				float& d{mid[static_cast<size_t>(y) * out + o]};
				for(const Tap& t : taps[static_cast<size_t>(o)])
					d += row[static_cast<size_t>(t.i_) * channels + alpha] * t.w_;
			}
		}

		for(int o{0}; o < out; ++o)
			for(int x{0}; x < out; ++x) {
				float acc{};
				for(const Tap& t : taps[static_cast<size_t>(o)])
					acc += mid[static_cast<size_t>(t.i_) * out + x] * t.w_;
				pixels.data_[static_cast<size_t>(o) * ow + static_cast<size_t>(f) * out + x] =
					static_cast<uint8_t>(lround(clamp(acc, 0.f, 255.f)));
			}
	}
	return pixels;
}

}
