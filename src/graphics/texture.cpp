#include "graphics/texture.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>

#include "sokol_gfx.h"
#include "graphics/renderer.hpp"
#include "utils/log.hpp"

using namespace std;

namespace {

constexpr uint64_t k_never{numeric_limits<uint64_t>::max()};

[[nodiscard]] sg_pixel_format checked_format(int width, int height, Texture::Format format, size_t size) {
	if(width <= 0 || height <= 0) {
		Log::fatal("Invalid texture dimensions: {}*{}", width, height);
	}

	size_t          channels{};
	sg_pixel_format pixel_format{};
	switch(format) {
		case Texture::Format::R8:
			channels = 1;
			pixel_format = SG_PIXELFORMAT_R8;
			break;
		case Texture::Format::RGBA8:
			channels = 4;
			pixel_format = SG_PIXELFORMAT_RGBA8;
			break;
		default:
			Log::fatal("Invalid texture format");
	}

	const auto pixel_width{static_cast<size_t>(width)};
	const auto pixel_height{static_cast<size_t>(height)};
	if(pixel_width > numeric_limits<size_t>::max() / pixel_height / channels) {
		Log::fatal("Texture dimensions are too large");
	}
	const auto required{pixel_width * pixel_height * channels};
	if(size != required) {
		Log::fatal("Texture pixel data size mismatch: expected={}, actual={}", required, size);
	}
	if(!sg_isvalid()) {
		Log::fatal("Texture upload requires an initialized renderer");
	}
	return pixel_format;
}

}

struct Texture::Impl {
	sg_image        image_{};
	sg_view         view_{};
	int             width_{};
	int             height_{};
	sg_pixel_format format_{};
	uint64_t        updated_frame_{k_never};
	float           scale_{1.f};
	float           origin_x_{};
	float           origin_y_{};
	bool            is_dynamic_{};
	uint16_t        ref_count_{1};

	void reset() {
		release();
		scale_    = 1.f;
		origin_x_ = origin_y_ = 0.f;
	}

	void release() {
		if(view_.id)
			sg_destroy_view(view_);
		if(image_.id)
			sg_destroy_image(image_);

		view_          = {};
		image_         = {};
		width_         = height_ = 0;
		format_        = {};
		is_dynamic_    = false;
		updated_frame_ = k_never;
	}

	void create(int width, int height, sg_pixel_format format, const sg_range& pixels) {
		sg_image_desc desc{};
		desc.width        = width;
		desc.height       = height;
		desc.pixel_format = format;
		if(pixels.ptr) {
			desc.usage.immutable    = true;
			desc.data.mip_levels[0] = pixels;
		} else {
			desc.usage.dynamic_update = true;
		}
		image_ = sg_make_image(&desc);
		if(sg_query_image_state(image_) != SG_RESOURCESTATE_VALID) {
			release();
			Log::fatal("Failed to create texture");
		}

		sg_view_desc view_desc{};
		view_desc.texture.image = image_;
		view_                   = sg_make_view(&view_desc);
		if(sg_query_view_state(view_) != SG_RESOURCESTATE_VALID) {
			release();
			Log::fatal("Failed to create texture view");
		}

		width_      = width;
		height_     = height;
		format_     = format;
		is_dynamic_ = !pixels.ptr;
	}

	~Impl() { release(); }
};

Texture::Texture() : impl_{new Impl{}} {
}

Texture::~Texture() {
	drop();
}

bool Texture::is_shared() const {
	return impl_ && impl_->ref_count_ > 1;
}

void Texture::drop() {
	if(impl_ && --impl_->ref_count_ == 0)
		delete impl_;
	impl_ = nullptr;
}

Texture Texture::share() const {
	if(impl_)
		++impl_->ref_count_;
	return Texture{impl_};
}

void Texture::reset() {
	if(is_shared()) {
		drop();
	} else if(impl_) {
		impl_->reset();
	}
}

void Texture::upload(int width, int height, Format format, span<const uint8_t> pixels) {
	const sg_pixel_format pixel_format{checked_format(width, height, format, pixels.size())};
	if(is_shared())
		drop();
	if(!impl_) {
		impl_ = new Impl{};
	}
	impl_->reset();
	impl_->create(width, height, pixel_format, {pixels.data(), pixels.size()});
}

void Texture::update(int width, int height, Format format, span<const uint8_t> pixels) {
	const sg_pixel_format pixel_format{checked_format(width, height, format, pixels.size())};
	if(is_shared()) {
		const float scale{impl_->scale_}, origin_x{impl_->origin_x_}, origin_y{impl_->origin_y_};
		drop();
		impl_            = new Impl{};
		impl_->scale_    = scale;
		impl_->origin_x_ = origin_x;
		impl_->origin_y_ = origin_y;
	}
	if(!impl_) {
		impl_ = new Impl{};
	}

	// sokol takes one update per image and frame; a second one gets a fresh image.
	const uint64_t frame{Renderer::get_frame_index()};
	const bool     can_reuse{impl_->is_dynamic_ && impl_->width_ == width && impl_->height_ == height &&
		impl_->format_ == pixel_format && impl_->updated_frame_ != frame};
	if(!can_reuse) {
		impl_->release();
		impl_->create(width, height, pixel_format, {});
	}

	sg_image_data data{};
	data.mip_levels[0] = {pixels.data(), pixels.size()};
	sg_update_image(impl_->image_, &data);
	impl_->updated_frame_ = frame;
}

bool Texture::is_valid() const {
	return impl_ && impl_->view_.id != 0;
}

bool Texture::is_mask() const {
	return impl_ && impl_->format_ == SG_PIXELFORMAT_R8;
}

int Texture::get_width() const {
	return impl_ ? impl_->width_ : 0;
}

int Texture::get_height() const {
	return impl_ ? impl_->height_ : 0;
}

uint32_t Texture::get_view_id() const {
	return impl_ ? impl_->view_.id : 0;
}

void Texture::set_scale(float scale) {
	if(impl_)
		impl_->scale_ = scale > 0.f ? scale : 1.f;
}

float Texture::get_scale() const {
	return impl_ ? impl_->scale_ : 1.f;
}

void Texture::set_origin(float x, float y) {
	if(impl_) {
		impl_->origin_x_ = x;
		impl_->origin_y_ = y;
	}
}

float Texture::get_origin_x() const {
	return impl_ ? impl_->origin_x_ : 0.f;
}

float Texture::get_origin_y() const {
	return impl_ ? impl_->origin_y_ : 0.f;
}

float Texture::get_logical_width() const {
	return impl_ ? static_cast<float>(impl_->width_) / impl_->scale_ : 0.f;
}

float Texture::get_logical_height() const {
	return impl_ ? static_cast<float>(impl_->height_) / impl_->scale_ : 0.f;
}
