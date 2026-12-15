#include "app/views/widgets.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <format>

#include "app/settings.hpp"
#include "backend/sysinfo/spectrum.hpp"
#include "graphics/text.hpp"
#include "music/media.hpp"

using namespace std;
using Object::Handle;

namespace {

constexpr float k_bar_min_height{4.f};
constexpr float k_art_radius{7.f};

}

namespace Widgets {

Object::LayoutData row(float spacing) {
	Object::LayoutData l{};
	l.dir_     = Object::Direction::Row;
	l.spacing_ = spacing;
	l.align_   = Object::Alignment::Center;
	l.justify_ = Object::Justify::Center;
	return l;
}

Handle make_text(Object::Context& ctx, Handle parent, FontHandle font, const Color& color) {
	const Handle t{ctx.create_text(parent, {})};
	ctx.text(t).set_font(font).set_color(color);
	return t;
}

Handle make_art(Object::Context& ctx, Handle parent, const Frame& frame, const Color& placeholder) {
	const Handle box{
		ctx.create_rect(parent, Object::RectDesc{.frame_ = frame, .color_ = placeholder, .radius_ = k_art_radius}),};
	const Handle art{ctx.create_image(box,
			Object::ImageDesc{
				.frame_   = {.x_ = 0.f, .y_ = 0.f, .width_ = frame.width_, .height_ = frame.height_},
				.texture_ = {},
				.radius_  = k_art_radius,
			}),
	};
	ctx.set_size_mode(art, Object::Axis::Horizontal, Object::SizeMode::Fixed);
	ctx.set_size_mode(art, Object::Axis::Vertical, Object::SizeMode::Fixed);
	return art;
}

void refresh_art(Object::Context& ctx, Handle image) {
	const Image::Pixels* const p{Media::get_artwork()};
	// Without a cover the node is only hidden, so the next cover can reuse its GPU image.
	ctx.set_visible(image, p != nullptr);
	if(p)
		ctx.image(image).set_pixels(p->width_, p->height_, Texture::Format::RGBA8, p->rgba_);
}

Handle make_bars(Object::Context& ctx, Handle parent, span<Handle> bars, float bar_width, const Frame& frame) {
	const Handle group{ctx.create_group(parent, frame)};
	ctx.set_layout(group, row(k_bar_gap));
	for(Handle& bar : bars)
		bar = ctx.create_rect(group,
			Object::RectDesc{
				.frame_  = {.x_ = 0.f, .y_ = 0.f, .width_ = bar_width, .height_ = k_bar_min_height},
				.color_  = Color::k_white,
				.radius_ = bar_width * .5f,
			});
	return group;
}

void set_bars(Object::Context& ctx, span<const Handle> bars, bool is_active) {
	const auto levels{SysInfo::Spectrum::get_levels()};
	for(size_t i{}; i < bars.size(); ++i) {
		const float level{is_active && i < levels.size() ? levels[i] : 0.f};
		ctx.set_size(bars[i],
			ctx.get_frame(bars[i]).width_,
			k_bar_min_height + (k_bar_max_height - k_bar_min_height) * level);
	}
}

void hold_spectrum(bool& is_holding, bool should_hold) {
	static size_t holders{};
	if(is_holding == should_hold)
		return;
	is_holding = should_hold;
	if(should_hold) {
		if(holders++ == 0)
			SysInfo::Spectrum::start();
	} else if(--holders == 0) {
		SysInfo::Spectrum::stop();
	}
}

void move_to(Object::Context& ctx, Handle h, Prop p, float value, bool should_animate) {
	if(should_animate) {
		ctx.animate(Object::SAnimDesc{.h_ = h, .to_ = value, .s_ = Springs::k_smooth, .delay_ = 0.f, .p_ = p});
		return;
	}
	ctx.cancel_animation(h, p);
	ctx.set_prop(h, p, value);
}

string elide(string_view text, FontHandle font, float max_width) {
	if(Text::draw(text, font).advance_x_ <= max_width)
		return string{text};

	const auto cut = [text](size_t end) {
		while(end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80)
			--end;
		return format("{}…", text.substr(0, end));
	};
	size_t low{};
	size_t high{text.size() - 1};
	while(low < high) {
		const size_t mid{(low + high + 1) / 2};
		if(Text::draw(cut(mid), font).advance_x_ <= max_width)
			low = mid;
		else
			high = mid - 1;
	}
	return cut(low);
}

string format_time() {
	const bool is_24h{Settings::get_settings().is_24h_};
	const auto local{chrono::current_zone()->to_local(chrono::system_clock::now())};
	string     s{is_24h ? format("{:%H:%M}", local) : format("{:%I:%M %p}", local)};
	if(!is_24h) {
		if(s.front() == '0')
			s.erase(0, 1);
		ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(tolower(c)); });
	}
	return s;
}

}
