#include "app/views/lyrics_view.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <string_view>
#include <utility>

#include "app/views/widgets.hpp"
#include "graphics/text.hpp"
#include "music/media.hpp"

using namespace std;
using Object::Handle;

namespace {

constexpr float k_pad{14.f};
constexpr float k_cover{24.f};
constexpr float k_spacing{35.f};
constexpr float k_text_left{k_pad + k_cover + k_spacing};

constexpr size_t k_bar_count{5};
constexpr float  k_bar_w{3.f};
constexpr float  k_bars_w{Widgets::bars_width(k_bar_count, k_bar_w)};
constexpr float  k_chrome{k_text_left + k_spacing + k_bars_w + k_pad}; // everything but the text

constexpr float  k_slide_in{12.f};
constexpr float  k_slide_out{14.f};
constexpr Timing k_line_change{260.f, Ease::OutCubic};

const Color k_art_placeholder{"#2c2c2e"};

struct Line {
	Handle h_{};
	float  y_{};
	float  width_{};
};

struct Nodes {
	Handle                     cover_{}, art_{}, viewport_{}, cava_{};
	Line                       line_{},  previous_{};
	array<Handle, k_bar_count> bars_{};
};

Object::Context* context{};
FontHandle       font{};
Nodes            n{};
string           shown{};
float            width{Widgets::k_page_min_width};

[[nodiscard]] float line_y(string_view s) {
	const Text::Bitmap sample{Text::draw("Ag国", font)};
	const float        center{static_cast<float>(sample.offset_y_) + static_cast<float>(sample.height_) * .5f};
	return Widgets::k_page_height * .5f - center + static_cast<float>(Text::draw(s, font).offset_y_);
}

[[nodiscard]] string get_lyric_text() {
	const auto* s{Media::get_state()};
	if(!s || !s->has_player_ || s->title_.empty())
		return "No music playing";
	if(s->lyrics_search_ == LyricsMpris::SearchState::NotFound || s->lyrics_search_ == LyricsMpris::SearchState::Failed)
		return "no lyrics";
	const string_view lyric{Media::get_current_lyric()};
	return lyric.empty() ? s->title_ : string{lyric};
}

void update_line(bool should_slide) {
	string text{get_lyric_text()};
	if(text == shown)
		return;

	const bool is_sliding{should_slide && !shown.empty()};
	shown = std::move(text);
	if(is_sliding)
		swap(n.line_, n.previous_);

	const string fitted{Widgets::elide(shown, font, Widgets::k_page_max_width - k_chrome)};
	context->text(n.line_.h_).set_text(fitted);
	n.line_.width_ = context->text(n.line_.h_).get_texture_width();
	n.line_.y_     = line_y(fitted);
	width          = clamp(ceil(n.line_.width_) + k_chrome, Widgets::k_page_min_width, Widgets::k_page_max_width);

	for(const Handle h : {n.line_.h_, n.previous_.h_}) {
		context->cancel_animation(h, Prop::Y);
		context->cancel_animation(h, Prop::Opacity);
	}
	const float x{(context->get_frame(n.viewport_).width_ - n.line_.width_) * .5f};
	context->cancel_animation(n.line_.h_, Prop::X);
	context->set_pos(n.line_.h_, x, n.line_.y_ + (is_sliding ? k_slide_in : 0.f));
	context->set_opacity(n.line_.h_, is_sliding ? 0.f : 1.f);
	if(!is_sliding) {
		context->set_opacity(n.previous_.h_, 0.f);
		return;
	}

	const auto slide = [&](Handle h, Prop p, float v) {
		context->animate(Object::TAnimDesc{.h_ = h, .to_ = v, .t_ = k_line_change, .delay_ = 0.f, .p_ = p});
	};
	slide(n.line_.h_, Prop::Y, n.line_.y_);
	slide(n.line_.h_, Prop::Opacity, 1.f);
	slide(n.previous_.h_, Prop::Y, n.previous_.y_ - k_slide_out);
	slide(n.previous_.h_, Prop::Opacity, 0.f);
}

void arrange(bool should_animate) {
	const float half{width * .5f};
	const float text_w{width - k_chrome};
	Widgets::move_to(*context, n.cover_, Prop::X, -half + k_pad, should_animate);
	Widgets::move_to(*context, n.cava_, Prop::X, half - k_pad - k_bars_w, should_animate);
	Widgets::move_to(*context, n.viewport_, Prop::X, -half + k_text_left, should_animate);
	Widgets::move_to(*context, n.viewport_, Prop::W, text_w, should_animate);
	for(const Line& line : {n.line_, n.previous_})
		Widgets::move_to(*context, line.h_, Prop::X, (text_w - line.width_) * .5f, should_animate);
}

}

namespace LyricsView {

void start(Object::Context& ctx, Handle page, FontHandle arg_font) {
	context = &ctx;
	font    = arg_font;
	n       = {};
	shown   = {};

	constexpr Frame cover{0.f, (Widgets::k_page_height - k_cover) * .5f, k_cover, k_cover};
	n.art_   = Widgets::make_art(ctx, page, cover, k_art_placeholder);
	n.cover_ = ctx.parent(n.art_);

	n.viewport_ = ctx.create_group(page,
		Frame{.x_ = 0.f, .y_ = 0.f, .width_ = Widgets::k_page_min_width - k_chrome, .height_ = Widgets::k_page_height});
	ctx.set_clip(n.viewport_, true);
	n.line_.h_     = Widgets::make_text(ctx, n.viewport_, font, Color::k_white);
	n.previous_.h_ = Widgets::make_text(ctx, n.viewport_, font, Color::k_white);

	n.cava_ = Widgets::make_bars(ctx,
		page,
		n.bars_,
		k_bar_w,
		Frame{.x_      = 0.f, .y_ = (Widgets::k_page_height - Widgets::k_bar_max_height) * .5f, .width_ = k_bars_w,
		      .height_ = Widgets::k_bar_max_height,});
}

void stop() {
	if(!context)
		return;
	for(const Handle h : {n.cover_, n.viewport_, n.cava_})
		if(h)
			context->destroy(h);
	n = {};
	shown.clear();
}

bool is_alive() {
	return static_cast<bool>(n.cover_);
}

void refresh(bool should_slide, bool should_animate) {
	update_line(should_slide);
	arrange(should_animate);
}

void refresh_artwork() {
	Widgets::refresh_art(*context, n.art_);
}

void update_bars(bool is_active) {
	Widgets::set_bars(*context, n.bars_, is_active);
}

float get_width() {
	return width;
}

}
