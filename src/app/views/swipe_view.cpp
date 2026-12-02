#include "app/views/swipe_view.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <numbers>
#include <utility>

#include "app/API.hpp"
#include "app/island.hpp"
#include "app/views/clock_view.hpp"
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
constexpr auto   k_tick{milliseconds{64}};

struct Nodes {
	Handle content_{};
	Handle clock_{}, lyrics_{};
};

struct Pose {
	float clock_x_{},     lyrics_x_{};
	float clock_alpha_{}, lyrics_alpha_{};
	float width_{};
};

Object::Context* context{};
SwipeView::Fonts fonts{};

void (*on_page)(StateType){};

Nodes     n{};
Handle    bg{};
StateType page{StateType::Clock};
float     progress{}; // 0 clock, 1 lyrics

bool  is_running{};
bool  is_dragging{};
float start_progress{};
float last_x{}; // relative to the surface center, which stays put when the surface resizes
float press_y{};

float              phase{};
Timer::EventHandle ticker{};

bool is_open() {
	return is_dragging || page != StateType::Clock;
}

bool is_playing() {
	const auto* s{Media::get_state()};
	return s && s->has_player_ && s->playback_ == LyricsMpris::Playback::Playing;
}

float progress_of(StateType t, source_location l = source_location::current()) {

	if(t == StateType::Clock)
		return 0.f;
	if(t == StateType::Lyrics)
		return 1.f;

	Log::fatal("{}:{}: Wrong type: {}", l.file_name(), l.line(), std::to_underlying(t));
}

StateType page_of(float p, source_location l = source_location::current()) {

	if(p == 0.f)
		return StateType::Clock;
	if(p == 1.f)
		return StateType::Lyrics;

	Log::fatal("{}:{}: Wrong value: {}", l.file_name(), l.line(), p);
}

float width_of(float p) {
	return k_clock_w + (LyricsView::get_width() - k_clock_w) * p;
}

// The pages sit edge to edge on a strip. The distance is constant over the drag, so the pages move exactly with the pointer.
float distance_of() {
	return (k_clock_w + LyricsView::get_width()) * .5f + k_hidden_gap;
}

Pose pose_of(float p) {
	const float distance{distance_of()};
	return {
		.clock_x_      = p * distance - k_clock_w * .5f,
		.lyrics_x_     = (p - 1.f) * distance,
		.clock_alpha_  = 1.f - p,
		.lyrics_alpha_ = p,
		.width_        = width_of(p),
	};
}

void place_pages(float p) {
	const Pose pose{pose_of(p)};
	context->set_prop(n.clock_, Prop::X, pose.clock_x_);
	context->set_prop(n.lyrics_, Prop::X, pose.lyrics_x_);
	context->set_opacity(n.clock_, pose.clock_alpha_);
	context->set_opacity(n.lyrics_, pose.lyrics_alpha_);
}

void follow_pointer() {
	place_pages(progress);
	context->set_size(bg, pose_of(progress).width_, k_height);
}

void animate_pages(float p) {
	const Pose pose{pose_of(p)};
	const auto to = [&](Handle h, Prop prop, float v) {
		context->animate(Object::TAnimDesc{.h_ = h, .to_ = v, .t_ = k_settle, .delay_ = 0.f, .p_ = prop});
	};
	to(n.clock_, Prop::X, pose.clock_x_);
	to(n.lyrics_, Prop::X, pose.lyrics_x_);
	to(n.clock_, Prop::Opacity, pose.clock_alpha_);
	to(n.lyrics_, Prop::Opacity, pose.lyrics_alpha_);
}

void update_bars() {
	LyricsView::update_bars(phase, is_playing());
}

void schedule_tick();

void on_tick() {
	ticker = {};
	if(!is_running || !is_open() || !is_playing())
		return;
	phase += 0.18f;
	if(phase > 2.f * numbers::pi_v<float>)
		phase -= 2.f * numbers::pi_v<float>;
	update_bars();
	Island::request_redraw(true);
	schedule_tick();
}

void schedule_tick() {
	if(!is_running || !is_open() || !is_playing() || Timer::is_pending(ticker))
		return;
	ticker = Api::push_event(duration_cast<microseconds>(k_tick), on_tick, 0);
}

void refresh(bool should_animate) {
	const float old_width{LyricsView::get_width()};
	LyricsView::refresh(should_animate && !is_dragging && progress > 0.92f, should_animate);
	update_bars();
	schedule_tick();

	if(is_dragging)
		follow_pointer();
	else if(page == StateType::Lyrics && old_width != LyricsView::get_width())
		on_page(page);
}

void on_media(Media::Update u) {
	if(!is_running || !is_open())
		return;
	if(Media::has_flag(u, Media::Update::Artwork))
		LyricsView::refresh_artwork();
	refresh(true);
	Island::request_redraw(true);
}

void begin_drag(const Object::Event& e) {
	// A settle may still be running: continue from where the pages are, not where they head.
	progress       = 1.f - context->get_prop(n.clock_, Prop::Opacity).value_or(1.f);
	start_progress = progress;
	last_x         = e.x_ - e.dx_ - static_cast<float>(Wayland::get_surface_size()[0]) * .5f;
	press_y        = e.y_ - e.dy_;
	is_dragging    = true;

	// Blocks the OSD and hover resizes until the swipe settles.
	Island::set_priority(Island::k_priority_expended);
	for(const Handle h : {n.clock_, n.lyrics_}) {
		context->cancel_animation(h, Prop::X);
		context->cancel_animation(h, Prop::Opacity);
	}
	context->cancel_animation(bg, Prop::W);
	context->cancel_animation(bg, Prop::H);
	context->set_size(bg, context->get_frame(bg).width_, k_height);
	context->rect(bg).set_radius(k_radius);

	Media::resync_position();
	LyricsView::refresh_artwork();
	refresh(false);

	const float widest{max(LyricsView::get_width(), k_clock_w)};
	const float scale{context->get_scale(bg)};
	Wayland::request_resize(static_cast<uint16_t>(ceil(widest * scale)), static_cast<uint16_t>(ceil(k_height * scale)));
}

void update_drag(const Object::Event& e) {
	const float x{e.x_ - static_cast<float>(Wayland::get_surface_size()[0]) * .5f};
	const float dx{x - exchange(last_x, x)};
	if(abs(e.y_ - press_y) >= k_vertical_tolerance)
		return;
	progress = clamp(progress + dx / distance_of(), 0.f, 1.f);
	follow_pointer();
}

float resolve(float from, float to) {
	if(from >= .5f)
		return to <= k_leave_threshold ? 0.f : 1.f;
	return to >= k_enter_threshold ? 1.f : 0.f;
}

void end_drag() {
	is_dragging = false;
	progress    = resolve(start_progress, progress);
	page        = page_of(progress);
	animate_pages(progress);
	on_page(page);
	schedule_tick();
}

void on_drag(const Object::Event& e) {
	if(e.button_ != Object::Button::Left)
		return;

	if(e.type_ == Object::EventType::DragStart) {
		begin_drag(e);
		update_drag(e);
	} else if(!is_dragging) {
		return;
	} else if(e.type_ == Object::EventType::Drag) {
		update_drag(e);
	} else {
		end_drag();
	}
}

void build() {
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

	ClockView::start(*context, n.clock_, fonts.clock_);
	LyricsView::start(*context, n.lyrics_, fonts.text_);
}

}

namespace SwipeView {

void init(Object::Context& ctx, const Fonts& arg_fonts, void (*arg_on_page)(StateType)) {
	context = &ctx;
	fonts   = arg_fonts;
	on_page = arg_on_page;
}

void start(Handle arg_bg, StateType arg_page) {
	stop();
	if(!arg_bg)
		return;

	bg       = arg_bg;
	page     = arg_page;
	progress = progress_of(page);
	build();
	is_running = true;

	LyricsView::refresh_artwork();
	LyricsView::refresh(false, false);
	update_bars();
	place_pages(progress);
	schedule_tick();

	context->on(bg, Object::EventType::DragStart | Object::EventType::Drag | Object::EventType::DragEnd, on_drag);
	Media::set_listener(on_media);
	if(is_open())
		Media::resync_position();
}

void stop() {
	if(!is_running)
		return;
	is_running  = false;
	is_dragging = false;
	Media::set_listener(nullptr);
	Api::cancel_event(ticker);
	ticker = {};
	ClockView::stop();

	context->off(bg, Object::EventType::DragStart | Object::EventType::Drag | Object::EventType::DragEnd);
	context->set_draggable(bg, false);
	context->destroy(n.content_);
	context->clear_layout(bg);
	context->set_clip(bg, false);

	n  = {};
	bg = {};
}

uint32_t get_width(StateType state) {
	return static_cast<uint32_t>(ceil(state == StateType::Lyrics ? LyricsView::get_width() : k_clock_w));
}

}
