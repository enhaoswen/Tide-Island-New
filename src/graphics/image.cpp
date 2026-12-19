#include "graphics/image.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>

#include "stb_image.h"
#include "utils/log.hpp"

using namespace std;

namespace Image {
optional<Image::Pixels> decode_square(span<const uint8_t> encoded, int side) {
	if(encoded.empty() || side <= 0 || encoded.size() > static_cast<size_t>(numeric_limits<int>::max()))
		return nullopt;

	int                                                         w{}, h{}, channels{};
	const unique_ptr<unsigned char, decltype(&stbi_image_free)> src{
		stbi_load_from_memory(encoded.data(), static_cast<int>(encoded.size()), &w, &h, &channels, 4),
		&stbi_image_free};
	if(!src) {
		Log::logger(Log::LogLevel::Warning, "Failed to decode image: {}", stbi_failure_reason());
		return nullopt;
	}

	const int crop{min(w, h)};
	const int x0{(w - crop) / 2};
	const int y0{(h - crop) / 2};
	const int out{min(side, crop)};

	Pixels pixels{out, out, Texture::Format::RGBA8, PageVector<uint8_t>(static_cast<size_t>(out) * out * 4)};
	for(int oy{0}; oy < out; ++oy) {
		const int sy0{y0 + oy * crop / out};
		const int sy1{max(sy0 + 1, y0 + (oy + 1) * crop / out)};
		for(int ox{0}; ox < out; ++ox) {
			const int sx0{x0 + ox * crop / out};
			const int sx1{max(sx0 + 1, x0 + (ox + 1) * crop / out)};

			uint32_t sum[4]{};
			for(int sy{sy0}; sy < sy1; ++sy) {
				const uint8_t* row{src.get() + (static_cast<size_t>(sy) * w + sx0) * 4};
				for(int sx{sx0}; sx < sx1; ++sx, row += 4)
					for(int c{0}; c < 4; ++c)
						sum[c] += row[c];
			}
			const uint32_t n{static_cast<uint32_t>((sy1 - sy0) * (sx1 - sx0))};
			uint8_t*       dst{pixels.data_.data() + (static_cast<size_t>(oy) * out + ox) * 4};
			for(int c{0}; c < 4; ++c)
				dst[c] = static_cast<uint8_t>((sum[c] + n / 2) / n);
		}
	}
	return pixels;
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
