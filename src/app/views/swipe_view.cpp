#include "app/views/swipe_view.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>
#include <utility>

#include "app/API.hpp"
#include "app/island.hpp"
#include "app/views/clock_view.hpp"
#include "app/views/custom_view.hpp"
#include "app/views/lyrics_view.hpp"
#include "app/views/widgets.hpp"
#include "backend/timer.hpp"
#include "backend/wayland.hpp"
#include "music/media.hpp"
#include "utils/log.hpp"

using namespace std;
using namespace std::chrono;
using Object::Handle;

namespace {

constexpr float k_height{Widgets::k_page_height};
constexpr float k_radius{19.f};
constexpr float k_clock_w{140.f};
constexpr float k_hidden_gap{4.f};

constexpr float k_vertical_tolerance{24.f};
constexpr float k_enter_threshold{0.56f};
constexpr float k_leave_threshold{0.44f};

constexpr Timing k_settle{.duration_ = 220.f, .ease_ = Ease::OutCubic};
constexpr auto   k_tick{milliseconds{33}};

struct Nodes {
	Handle content_{};
	Handle clock_{}, lyrics_{}, custom_{};
};

struct Pose {
	float clock_x_{},     lyrics_x_{},     custom_x_{};
	float clock_alpha_{}, lyrics_alpha_{}, custom_alpha_{};
	float width_{};
};

Object::Context* context{};
SwipeView::Fonts fonts{};

void (*on_page)(StateType){};

struct Drag {
	float start_progress_{};
	float last_x_{};
	float press_y_{};
};

struct Session {
	Handle    bg_{};
	Nodes     n_{};
	StateType page_{StateType::Clock};
	float     progress_{}; // -1 custom, 0 clock, 1 lyrics

	optional<Drag> drag_{};

	Timer::EventHandle ticker_{};
	Timer::EventHandle cull_timer_{};

	bool is_holding_spectrum_{};
};

optional<Session> s{};

// The bars only move while the lyrics page can be seen.
bool is_lyrics_shown() {
	return s->drag_ || s->page_ == StateType::Lyrics;
}

bool is_playing() {
	const auto* state{Media::get_state()};
	return state && state->has_player_ && state->playback_ == LyricsMpris::Playback::Playing;
}

float progress_of(StateType t, source_location l = source_location::current()) {
	if(t == StateType::Clock)
		return 0.f;
	if(t == StateType::Lyrics)
		return 1.f;
	if(t == StateType::Custom)
		return -1.f;

	Log::fatal("{}:{}: Wrong type: {}", l.file_name(), l.line(), std::to_underlying(t));
}

StateType page_of(float p, source_location l = source_location::current()) {
	if(p == 0.f)
		return StateType::Clock;
	if(p == 1.f)
		return StateType::Lyrics;
	if(p == -1.f)
		return StateType::Custom;

	Log::fatal("{}:{}: Wrong value: {}", l.file_name(), l.line(), p);
}

float width_of(float p) {
	const float other{p >= 0.f ? LyricsView::get_width() : CustomView::get_width()};
	return k_clock_w + (other - k_clock_w) * abs(p);
}

float distance_of(float side) {
	return (k_clock_w + (side >= 0.f ? LyricsView::get_width() : CustomView::get_width())) * .5f + k_hidden_gap;
}

Pose pose_of(float p) {
	const float clock_center{p * distance_of(p)};
	return {
		.clock_x_      = clock_center - k_clock_w * .5f,
		.lyrics_x_     = clock_center - distance_of(1.f),
		.custom_x_     = clock_center + distance_of(-1.f),
		.clock_alpha_  = 1.f - abs(p),
		.lyrics_alpha_ = max(p, 0.f),
		.custom_alpha_ = max(-p, 0.f),
		.width_        = width_of(p),
	};
}

void place_pages(float p) {
	const Pose   pose{pose_of(p)};
	const Nodes& n{s->n_};
	context->set_prop(n.clock_, Prop::X, pose.clock_x_);
	context->set_prop(n.lyrics_, Prop::X, pose.lyrics_x_);
	context->set_prop(n.custom_, Prop::X, pose.custom_x_);
	context->set_opacity(n.clock_, pose.clock_alpha_);
	context->set_opacity(n.lyrics_, pose.lyrics_alpha_);
	context->set_opacity(n.custom_, pose.custom_alpha_);
}

void follow_pointer() {
	place_pages(s->progress_);
	context->set_size(s->bg_, pose_of(s->progress_).width_, k_height);
}

void animate_pages(float p) {
	const Pose   pose{pose_of(p)};
	const Nodes& n{s->n_};
	const auto   to = [&](Handle h, Prop prop, float v) {
		context->animate(Object::TAnimDesc{.h_ = h, .to_ = v, .t_ = k_settle, .delay_ = 0.f, .p_ = prop});
	};
	to(n.clock_, Prop::X, pose.clock_x_);
	to(n.lyrics_, Prop::X, pose.lyrics_x_);
	to(n.custom_, Prop::X, pose.custom_x_);
	to(n.clock_, Prop::Opacity, pose.clock_alpha_);
	to(n.lyrics_, Prop::Opacity, pose.lyrics_alpha_);
	to(n.custom_, Prop::Opacity, pose.custom_alpha_);
}

void update_bars() {
	if(LyricsView::is_alive())
		LyricsView::update_bars(is_playing());
}

// Only the pages that can be seen are alive, like the other views: a hidden page is stopped, not just made transparent.
void show_clock() {
	if(!ClockView::is_alive())
		ClockView::start(*context, s->n_.clock_, fonts.clock_);
}

void resize_for_drag() {
	const float widest{max({LyricsView::get_width(), k_clock_w, CustomView::get_width()})};
	const float scale{context->get_scale(s->bg_)};
	Wayland::request_resize(static_cast<uint16_t>(ceil(widest * scale)), static_cast<uint16_t>(ceil(k_height * scale)));
}

void on_custom_resize() {
	if(!s)
		return;
	if(s->drag_) {
		resize_for_drag();
		follow_pointer();
	} else if(s->page_ == StateType::Custom) {
		on_page(s->page_);
	}
}

void show_custom() {
	if(!CustomView::is_alive())
		CustomView::start(*context, s->n_.custom_, fonts.clock_, on_custom_resize);
}

void show_lyrics() {
	if(LyricsView::is_alive())
		return;
	LyricsView::start(*context, s->n_.lyrics_, fonts.text_);
	LyricsView::refresh_artwork();
	LyricsView::refresh(false, false);
	update_bars();
}

// Stops every page that is not the resting one, once a swipe has settled.
void drop_hidden() {
	if(s->drag_)
		return;
	if(s->page_ != StateType::Clock)
		ClockView::stop();
	if(s->page_ != StateType::Lyrics)
		LyricsView::stop();
	if(s->page_ != StateType::Custom)
		CustomView::stop();
}

void on_cull() {
	if(!s)
		return;
	s->cull_timer_ = {};
	drop_hidden();
}

void schedule_tick();

void on_tick() {
	if(!s)
		return;
	s->ticker_ = {};
	if(!is_lyrics_shown() || !is_playing()) {
		Widgets::hold_spectrum(s->is_holding_spectrum_, false);
		return;
	}
	update_bars();
	Island::request_redraw(true);
	schedule_tick();
}

void schedule_tick() {
	const bool should_tick{is_lyrics_shown() && is_playing()};
	Widgets::hold_spectrum(s->is_holding_spectrum_, should_tick);
	if(!should_tick || Timer::is_pending(s->ticker_))
		return;
	s->ticker_ = Api::push_event(duration_cast<microseconds>(k_tick), on_tick, 0);
}

void refresh(bool should_animate) {
	if(!LyricsView::is_alive())
		return;
	const float old_width{LyricsView::get_width()};
	LyricsView::refresh(should_animate && !s->drag_ && s->progress_ > 0.92f, should_animate);
	update_bars();
	schedule_tick();

	if(s->drag_) {
		if(old_width != LyricsView::get_width())
			resize_for_drag();
		follow_pointer();
	} else if(s->page_ == StateType::Lyrics && old_width != LyricsView::get_width()) {
		on_page(s->page_);
	}

}

void on_media(Media::Update u) {
	if(!s || !LyricsView::is_alive())
		return;
	if(Media::has_flag(u, Media::Update::Artwork))
		LyricsView::refresh_artwork();
	refresh(true);
	Island::request_redraw(true);
}

void begin_drag(const Object::Event& e) {
	const Nodes& n{s->n_};
	// A settle may still be running: continue from where the pages are, not where they head.
	s->progress_ = context->get_prop(n.lyrics_, Prop::Opacity).value_or(0.f) -
		context->get_prop(n.custom_, Prop::Opacity).value_or(0.f);
	s->drag_ = Drag{
		.start_progress_ = s->progress_,
		.last_x_         = e.x_ - e.center_x_ - e.dx_,
		.press_y_        = e.y_ - e.dy_,
	};

	// Both neighbours may come into view, and a settle may be about to stop the hidden ones.
	Api::cancel_event(s->cull_timer_);
	s->cull_timer_ = {};
	show_clock();
	show_lyrics();
	show_custom();

	// Blocks the OSD and hover resizes until the swipe settles.
	Island::set_priority(Island::k_priority_expended);
	for(const Handle h : {n.clock_, n.lyrics_, n.custom_}) {
		context->cancel_animation(h, Prop::X);
		context->cancel_animation(h, Prop::Opacity);
	}
	const Handle bg{s->bg_};
	context->cancel_animation(bg, Prop::W);
	context->cancel_animation(bg, Prop::H);
	context->set_size(bg, context->get_frame(bg).width_, k_height);
	context->rect(bg).set_radius(k_radius);

	Media::resync_position();
	LyricsView::refresh_artwork();
	refresh(false);

	resize_for_drag();
}

void update_drag(const Object::Event& e) {
	Drag&       d{*s->drag_};
	const float x{e.x_ - e.center_x_};
	const float dx{x - exchange(d.last_x_, x)};
	if(abs(e.y_ - d.press_y_) >= k_vertical_tolerance)
		return;
	// Work in pixels along the strip, so the side can change at the clock page.
	const float from{s->progress_ * distance_of(s->progress_)};
	const float to{from + dx};
	s->progress_ = clamp(to / distance_of(to), -1.f, 1.f);
	follow_pointer();
}

float resolve(float from, float to) {
	if(from >= .5f) {
		if(to <= -k_enter_threshold)
			return -1.f;
		return to <= k_leave_threshold ? 0.f : 1.f;
	}
	if(from <= -.5f) {
		if(to >= k_enter_threshold)
			return 1.f;
		return to >= -k_leave_threshold ? 0.f : -1.f;
	}
	if(to >= k_enter_threshold)
		return 1.f;
	return to <= -k_enter_threshold ? -1.f : 0.f;
}

void end_drag() {
	const float start_progress{s->drag_->start_progress_};
	s->drag_.reset();
	s->progress_ = resolve(start_progress, s->progress_);
	s->page_     = page_of(s->progress_);
	animate_pages(s->progress_);
	on_page(s->page_);
	schedule_tick();

	// Stop the pages that slid out once the settle animation is over.
	Api::cancel_event(s->cull_timer_);
	s->cull_timer_ = Api::push_event(
		duration_cast<microseconds>(milliseconds{static_cast<long>(k_settle.duration_) + 40}), on_cull, 0);
}

void on_drag(const Object::Event& e) {
	if(!s || e.button_ != Object::Button::Left)
		return;

	if(e.type_ == Object::EventType::DragStart) {
		begin_drag(e);
		update_drag(e);
	} else if(!s->drag_) {
		return;
	} else if(e.type_ == Object::EventType::Drag) {
		update_drag(e);
	} else {
		end_drag();
	}
}

void build() {
	const Handle       bg{s->bg_};
	Nodes&             n{s->n_};
	Object::LayoutData centered{};
	centered.align_   = Object::Alignment::Center;
	centered.justify_ = Object::Justify::Center;
	context->set_layout(bg, centered);
	context->set_clip(bg, true);

	// A zero-width anchor at the island's center. It has no layout, so page positions stick.
	n.content_ = context->create_group(bg, Frame{.x_ = 0.f, .y_ = 0.f, .width_ = 0.f, .height_ = k_height});
	n.clock_   = context->create_group(n.content_,
		Frame{.x_ = -k_clock_w * .5f, .y_ = 0.f, .width_ = k_clock_w, .height_ = k_height});
	n.lyrics_ = context->create_group(n.content_, Frame{.x_ = 0.f, .y_ = 0.f, .width_ = 0.f, .height_ = k_height});
	n.custom_ = context->create_group(n.content_, Frame{.x_ = 0.f, .y_ = 0.f, .width_ = 0.f, .height_ = k_height});
}

}

namespace SwipeView {

void init(Object::Context& ctx, const Fonts& arg_fonts, void (*arg_on_page)(StateType)) {
	context = &ctx;
	fonts   = arg_fonts;
	on_page = arg_on_page;
}

void start(Handle bg, StateType page) {
	stop();
	if(!bg)
		return;

	s.emplace(Session{.bg_ = bg, .page_ = page, .progress_ = progress_of(page)});
	build();

	if(page == StateType::Clock)
		show_clock();
	else if(page == StateType::Lyrics)
		show_lyrics();
	else if(page == StateType::Custom)
		show_custom();
	place_pages(s->progress_);
	schedule_tick();

	context->on(bg, Object::EventType::DragStart | Object::EventType::Drag | Object::EventType::DragEnd, on_drag);
	Media::set_listener(on_media);
	if(page == StateType::Lyrics)
		Media::resync_position();
}

void stop() {
	if(!s)
		return;
	Media::set_listener(nullptr);
	Api::cancel_event(s->ticker_);
	Api::cancel_event(s->cull_timer_);
	Widgets::hold_spectrum(s->is_holding_spectrum_, false);
	ClockView::stop();
	LyricsView::stop();
	CustomView::stop();

	const Handle bg{s->bg_};
	context->off(bg, Object::EventType::DragStart | Object::EventType::Drag | Object::EventType::DragEnd);
	context->set_draggable(bg, false);
	context->destroy(s->n_.content_);
	context->clear_layout(bg);
	context->set_clip(bg, false);

	s.reset();
}

uint32_t get_width(StateType state) {
	switch(state) {
		case StateType::Lyrics:
			return static_cast<uint32_t>(ceil(LyricsView::get_width()));
		case StateType::Custom:
			return static_cast<uint32_t>(ceil(CustomView::get_width()));
		default:
			return static_cast<uint32_t>(ceil(k_clock_w));
	}
}

}
