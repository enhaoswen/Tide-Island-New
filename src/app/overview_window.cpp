#include "app/overview_window.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>

#include <xkbcommon/xkbcommon-keysyms.h>

#include "app/island.hpp"
#include "app/settings.hpp"
#include "app/views/workspace_overview.hpp"
#include "backend/effects/compositor_effects.hpp"
#include "backend/wayland.hpp"
#include "backend/wminfo/detect.hpp"
#include "backend/wminfo/wminfo.hpp"
#include "config/config.hpp"
#include "graphics/renderer.hpp"
#include "scene/animation.hpp"
#include "scene/context.hpp"
#include "scene/render.hpp"

using namespace std;
using namespace std::chrono;

namespace {

constexpr float k_card_radius{44.f};
constexpr float k_hidden_scale{.94f};
constexpr float k_drag_threshold{6.f};

struct Overview {
	optional<Wayland::Surface> surface{}; // first, so that it is destroyed last
	Object::Context            ctx{};
	Object::Handle             root{}; // null before the first frame
	Object::Handle             card{};
	steady_clock::time_point   last_frame{};
	bool                       should_redraw{true};
	bool                       is_closing{};
	bool                       is_finished{}; // to be destroyed as soon as no callback runs
};

unique_ptr<Overview> overview{}; // null while closed

void destroy() {
	if(!overview)
		return;
	WorkspaceOverview::stop();
	WmInfo::stop(WmInfo::Client::Overview);
	overview.reset();
}

void fade(bool is_shown) {
	const Timing& timing{is_shown ? Timings::k_smooth : Timings::k_quick};
	overview->ctx.animate(Object::TAnimDesc{
		.h_  = overview->card,
		.to_ = is_shown ? 1.f : k_hidden_scale,
		.t_  = timing,
		.p_  = Prop::Scale,
	});
	overview->ctx.animate(Object::TAnimDesc{
		.h_       = overview->card,
		.to_      = is_shown ? 1.f : 0.f,
		.t_       = timing,
		.p_       = Prop::Opacity,
		.on_done_ = [] { overview->is_finished = overview->is_closing; },
	});
	OverviewWindow::request_redraw();
}

void on_pointer_motion(void*, float x, float y, float center_x) {
	if(overview && !overview->is_closing)
		overview->ctx.pointer_move(x, y, center_x);
}

void on_pointer_button(void*, Wayland::PointerButton button, bool is_pressed) {
	if(!overview || overview->is_closing)
		return;
	switch(button) {
		case Wayland::PointerButton::Left:
			overview->ctx.pointer_button(Object::Button::Left, is_pressed);
			break;
		case Wayland::PointerButton::Right:
			overview->ctx.pointer_button(Object::Button::Right, is_pressed);
			break;
		case Wayland::PointerButton::Middle:
			overview->ctx.pointer_button(Object::Button::Middle, is_pressed);
			break;
		case Wayland::PointerButton::Other:
			break;
	}
}

void on_pointer_leave(void*) {
	if(overview)
		overview->ctx.pointer_cancel();
}

void on_key(void*, const Wayland::KeyEvent& event) {
	if(event.keysym == XKB_KEY_Escape && !event.is_repeat)
		OverviewWindow::close();
}

void on_surface_closed(void*) {
	if(overview)
		overview->is_finished = true;
}

// 0, which leaves the choice to the compositor, if the focused monitor is unknown.
uint32_t find_focused_output() {
	const auto monitors{WmInfo::get_monitors()};
	const auto focused{ranges::find_if(monitors, &WmInfo::Monitor::is_focused)};
	if(focused == monitors.end() || focused->name.empty())
		return 0;
	const auto outputs{Wayland::get_outputs()};
	const auto output{ranges::find(outputs, focused->name, &Wayland::Output::name)};
	return output != outputs.end() ? output->id : 0;
}

void open() {
	WmInfo::start(WmInfo::Client::Overview);

	auto next{make_unique<Overview>()};
	// Sway takes the focus back from a layer that stops holding it; Hyprland focuses no window while one does.
	const bool should_hold_keyboard{WmInfo::detect_compositor().compositor == WmInfo::Compositor::Sway};
	// The island's namespace, so that the compositor's rules for its look apply here as well.
	next->surface = Wayland::Surface::create({
		.layer                = Wayland::Layer::Overlay,
		.anchor               = Wayland::Anchor::All,
		.output               = find_focused_output(),
		.exclusive_zone       = -1,
		.scale                = Settings::get_settings().scale_,
		.should_hold_keyboard = should_hold_keyboard,
		.pointer              = {
			.motion_ = on_pointer_motion,
			.button_ = on_pointer_button,
			.leave_  = on_pointer_leave,
		},
		.keyboard             = {.key = on_key},
		.closed               = on_surface_closed,
	});
	if(!next->surface) {
		WmInfo::stop(WmInfo::Client::Overview);
		return;
	}
	next->surface->set_keyboard_focusable(true);
	overview = std::move(next);
}

void build_scene(float width, float height) {
	auto& ctx{overview->ctx};
	ctx.set_drag_threshold(k_drag_threshold);
	overview->root = ctx.create_root(width, height);
	ctx.set_layout(overview->root, {.align_ = Object::Alignment::Center, .justify_ = Object::Justify::Center});
	ctx.on_click(overview->root, [](const Object::Event&) { OverviewWindow::close(); });

	overview->card = ctx.create_rect(overview->root, {.color_ = Config::get_config().color, .radius_ = k_card_radius});
	ctx.set_size_mode(overview->card, Object::Axis::Horizontal, Object::SizeMode::Fixed);
	ctx.set_size_mode(overview->card, Object::Axis::Vertical, Object::SizeMode::Fixed);
	ctx.set_pivot(overview->card, .5f, .5f);
	// Keeps clicks between the cells from reaching the root.
	ctx.on_click(overview->card, [](const Object::Event&) {});
	WorkspaceOverview::start(ctx, overview->card, *overview->surface, OverviewWindow::close);

	ctx.set_scale(overview->card, k_hidden_scale);
	ctx.set_opacity(overview->card, 0.f);
	fade(true);
}

void sync_blur() {
	auto&      surface{*overview->surface};
	const bool is_blur{Settings::get_settings().is_blur_};
	surface.set_blur(is_blur);
	if(!is_blur)
		return;
	surface.set_blur_shaped(CompositorEffects::is_blur_shaped());
	const auto& ctx{overview->ctx};
	const Frame f{ctx.get_absolute_frame(overview->card)};
	surface.set_blur_shape(f.x_,
		f.y_,
		f.width_,
		f.height_,
		k_card_radius * ctx.get_absolute_scale(overview->card));
}

}

namespace OverviewWindow {

void toggle() {
	if(!overview) {
		open();
	} else if(!overview->is_closing) {
		close();
	} else if(!overview->is_finished) {
		overview->is_closing = false;
		overview->surface->set_keyboard_focusable(true);
		fade(true);
	}
}

void close() {
	if(!overview || overview->is_closing)
		return;
	overview->is_closing = true;
	if(!overview->root) {
		overview->is_finished = true;
		return;
	}
	overview->ctx.pointer_cancel();
	overview->surface->set_keyboard_focusable(false);
	fade(false);
}

void shutdown() {
	destroy();
}

void request_redraw() {
	if(overview)
		overview->should_redraw = true;
}

bool is_frame_wanted() {
	return overview && (overview->should_redraw || overview->ctx.is_animating());
}

nanoseconds get_frame_delay(nanoseconds frame_interval) {
	return overview ? frame_interval - (steady_clock::now() - overview->last_frame) : 0ns;
}

void draw_if_ready(nanoseconds frame_interval) {
	if(!is_frame_wanted() || !overview->surface->is_frame_ready() || get_frame_delay(frame_interval) > 0ns)
		return;
	auto& surface{*overview->surface};
	auto& ctx{overview->ctx};
	overview->should_redraw = false;

	const float max_dt_ms{max(33.f, 2.f * duration<float, milli>{frame_interval}.count())};
	const auto  now{steady_clock::now()};
	const float dt_ms{min(duration<float, milli>{now - overview->last_frame}.count(), max_dt_ms)};
	overview->last_frame = now;

	surface.sync();
	const auto [width, height]{surface.get_size()};
	if(!overview->root)
		build_scene(width, height);
	else
		ctx.update(dt_ms * Island::get_island().animation_scale_);
	ctx.dispatch_events();
	ctx.set_size(overview->root, width, height);
	ctx.set_pointer_center(width * .5f);
	ctx.layout();
	sync_blur();

	Renderer::begin_frame(surface);
	Object::draw(ctx);
	Renderer::end_frame();

	if(overview->is_finished)
		destroy();
}

void dispatch_events() {
	if(!overview)
		return;
	if(overview->ctx.dispatch_events())
		overview->should_redraw = true;
	if(overview->surface->take_redraw())
		overview->should_redraw = true;
	if(overview->is_finished)
		destroy();
}

}
