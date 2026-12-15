#include "app/state_manager.hpp"

#include <cmath>
#ifdef __GLIBC__
#include <malloc.h>
#endif

#include "app/API.hpp"
#include "app/island.hpp"
#include "app/settings.hpp"
#include "app/views/control_center.hpp"
#include "app/views/music_player.hpp"
#include "app/views/swipe_view.hpp"
#include "app/views/sysinfo.hpp"
#include "backend/config.hpp"
#include "backend/wayland.hpp"
#include "scene/animation.hpp"

using namespace std;

// Tide Island QS size

// Size of Clock: 140*38                                      radius 19
// Size of Lyrics: dynamic*38 (minimum width: 220)            radius 19
// Size of Custom: dynamic*38 (minimum width: 220)            radius 19
// Size of Split: 140*38 / 220*38 / 248*38 (icon/text/progress)radius 19
// Size of Workspace (long_capsule): 220*38                   radius 19
// Size of MusicPlayer (expanded): 410*165                    radius 32
// Size of BluetoothExpanded: 410*165                         radius 32
// Size of ControlCenter: 420*352                             radius 28
// Size of ControlCenterPowerView: 420*150                    radius 28
// Size of NotificationCenter: 410*dynamic                    radius 28
// Size of WallpaperPicker: 1100*260                          radius 28
// Size of ApplicationLauncher: 1100*260                      radius 28
// Size of FileShelf: 1100*260                                radius 28
// Size of Clipboard: 520*350                                 radius 28
// Size of ClipboardImagePreview: 520*400                     radius 28
// Size of Weather: 460*340                                   radius 28
// Size of Calendar: 420*340                                  radius 28
// Size of Notification: (272–400)*(56 or 68)                 radius 28 (56/2) 或 34 (68/2)
// Size of NotificationExpanded: 520*(84–240)                 radius 28

namespace {
struct StateSize {
	uint32_t width_{};
	uint32_t height_{};
	float    radius_{};
};

StateSize size_of(StateType t) {
	switch(t) {
		case StateType::Clock:
		case StateType::Lyrics:
		case StateType::Custom:
			return {.width_ = SwipeView::get_width(t), .height_ = 38, .radius_ = 19};
		case StateType::MusicPlayer:
			return {.width_ = 410, .height_ = 165, .radius_ = 32};
		case StateType::ControlCenter:
			return {.width_ = 420, .height_ = 352, .radius_ = 28};
		case StateType::Osd:
			return {.width_ = SysInfoView::get_width(), .height_ = 38, .radius_ = 19};
	}
	return {.width_ = Island::k_rest_width, .height_ = Island::k_rest_height, .radius_ = Island::k_rest_radius};
}

StateManager::Resources resources{};
Object::Context         ctx{};
Object::Handle          root{};
Object::Handle          bg{};

constexpr float k_hover_scale{1.03f};
constexpr float k_drag_threshold{6.f};

StateType resting_state{StateType::Clock}; // collapsed page to return to

bool is_expended(StateType type) {
	switch(type) {
		case StateType::Clock:
		case StateType::Lyrics:
		case StateType::Custom:
		case StateType::Osd:
			return false;

		case StateType::MusicPlayer:
		case StateType::ControlCenter:
			return true;
	}

	return false;
}

void on_bg_click(const Object::Event& e) {
	if(e.button_ == Object::Button::Left) {
		StateManager::switch_state(is_expended(Island::get_state()) ? resting_state : StateType::MusicPlayer);
	}
}

void hover(bool is_on);

void resize(const uint32_t width, const uint32_t height, bool is_expended, float radius = -1.f) {

	Island::set_priority(is_expended ? Island::k_priority_expended : Island::k_priority_transition);

	const auto [sw, sh] = Wayland::get_surface_size();

	AnimCallback on_done{};

	if(!is_expended || width < sw || height < sh) {
		on_done = [width, height, is_expended] {
			if(!ctx.is_animating(bg, Prop::W) && !ctx.is_animating(bg, Prop::H)) {
				if(!is_expended) {
					Island::set_priority(Island::k_priority_normal);

					// Hover events were dropped during the transition; catch up with the pointer.
					if(ctx.get_hovered() == bg) {
						hover(true);
					} else {
						const float scale{max(1.f, ctx.get_scale(bg))};
						Wayland::request_resize(static_cast<uint32_t>(ceil(static_cast<float>(width) * scale)),
							static_cast<uint32_t>(ceil(static_cast<float>(height) * scale)));
					}
				} else {
					Wayland::request_resize(width, height);
				}

				Island::request_redraw(true);
			}
		};
	}

	ctx.animate(Object::SAnimDesc{
		.h_       = bg,
		.to_      = static_cast<float>(width),
		.s_       = Springs::k_smooth,
		.delay_   = 0,
		.p_       = Prop::W,
		.on_done_ = on_done,
	});

	ctx.animate(Object::SAnimDesc{
		.h_       = bg,
		.to_      = static_cast<float>(height),
		.s_       = Springs::k_smooth,
		.delay_   = 0,
		.p_       = Prop::H,
		.on_done_ = on_done,
	});

	if(radius != -1.f) {
		ctx.animate(Object::TAnimDesc{
			.h_       = bg,
			.to_      = radius,
			.t_       = Timings::k_smooth,
			.delay_   = 0,
			.p_       = Prop::Radius,
			.on_done_ = nullptr,
		});
	}

	if(width > sw || height > sh)
		Wayland::request_resize(max(width, sw), max(height, sh));
}

void scale_bg(const float to, AnimCallback on_done = {}) {
	ctx.animate(Object::SAnimDesc{
		.h_       = bg,
		.to_      = to,
		.s_       = Springs::k_gentle,
		.delay_   = 0,
		.p_       = Prop::Scale,
		.on_done_ = std::move(on_done),
	});
}

void hover(const bool is_on) {
	const StateSize size{size_of(Island::get_state())};

	if(is_on) {
		const auto grown = [](const uint32_t v) {
			return v + static_cast<uint32_t>(ceil(static_cast<float>(v) * (k_hover_scale - 1.f)));
		};
		Wayland::request_resize(grown(size.width_), grown(size.height_));
		scale_bg(k_hover_scale);
	} else {
		scale_bg(1.f,
			[] {
				// A swipe or transition may have taken over the surface size while the scale settled.
				if(Island::get_island().current_priority_ > Island::k_priority_hover)
					return;
				const StateSize now{size_of(Island::get_state())};
				Wayland::request_resize(now.width_, now.height_);
				Island::request_redraw(true);
			});
	}
}

void on_hovered([[maybe_unused]] const Object::Event& event) {
	if(is_expended(Island::get_state()) || Island::get_island().current_priority_ > Island::k_priority_hover)
		return;
	hover(ctx.get_hovered() == bg);
}

void on_wifi_clicked() {

}

void on_bt_clicked() {

}

void on_swipe_page(const StateType page) {
	resting_state = page;
	Island::set_state(page);
	const StateSize size{size_of(page)};
	resize(size.width_, size.height_, false, size.radius_);
	// The hover-leave of a drag released outside is dropped during the transition.
	if(ctx.get_hovered() != bg && (ctx.get_scale(bg) != 1.f || ctx.is_animating(bg, Prop::Scale))) {
		scale_bg(1.f, [] {
			if(Island::get_island().current_priority_ > Island::k_priority_hover)
				return;
			const StateSize now{size_of(Island::get_state())};
			Wayland::request_resize(now.width_, now.height_);
			Island::request_redraw(true);
		});
	}
	Island::request_redraw(true);
}
}

namespace StateManager {
void init(const Resources& arg_resources) {
	resources = arg_resources;

	const Config::TideConfig& config{Config::get_config()};
	root = ctx.create_root(Island::k_rest_width, Island::k_rest_height);

	bg = ctx.create_rect(root,
		Object::RectDesc{
			.frame_ =
			Frame{
				.x_      = 0.f,
				.y_      = 0.f,
				.width_  = static_cast<float>(Island::k_rest_width),
				.height_ = static_cast<float>(Island::k_rest_height),
			},

			.color_  = config.color,
			.radius_ = Island::k_rest_radius,
		});

	ctx.set_layout(root,
		Object::LayoutData{
			.dir_     = Object::Direction::Row,
			.justify_ = Object::Justify::Center,
		});

	ctx.set_size_mode(bg, Object::Axis::Horizontal, Object::SizeMode::Fixed);
	ctx.set_size_mode(bg, Object::Axis::Vertical, Object::SizeMode::Fixed);
	ctx.on_click(bg, on_bg_click);
	ctx.set_drag_threshold(k_drag_threshold);
	ctx.set_pivot(bg, .5f, 0.f);
	// Hover grows only the capsule: scaled content would move its items by fractions of a pixel each frame.
	ctx.set_scale_inherited(bg, false);
	ctx.on(bg, Object::EventType::HoverEnter | Object::EventType::HoverLeave, on_hovered);

	SysInfoView::init(ctx, {.value_ = resources.main_font_, .label_ = resources.title_}, StateManager::switch_state);
	SwipeView::init(ctx, {.clock_ = resources.main_font_, .text_ = resources.title_}, on_swipe_page);
}

Object::Context& get_context() {
	return ctx;
}

void sync_surface() {
	// Root follows the surface: it may only change in the frame the new buffer is used.
	Wayland::sync_surface();
	if(!root)
		return;
	// Actual size: the backend pads and rounds the requested one.
	if(!Wayland::is_resize_pending()) {
		const auto [w, h] = Wayland::get_surface_size();
		ctx.set_size(root, static_cast<float>(w), static_cast<float>(h));
		ctx.layout();
	}

	const bool is_blur{Settings::get_settings().is_blur_};
	Wayland::set_blur(is_blur);
	if(is_blur) {
		const Frame f{ctx.get_absolute_frame(bg)};
		Wayland::set_blur_shape(f.x_, f.y_, f.width_, f.height_, ctx.rect(bg).get_radius());
	}
}

void switch_state(const StateType state) {
	stop();
	// The next state looks up again whatever fallback it needs, e.g. for a CJK title.
	Api::release_font_fallbacks();
#ifdef __GLIBC__
	static_cast<void>(malloc_trim(0));
#endif

	Island::set_state(state);
	if(ctx.get_scale(bg) != 1.f || ctx.is_animating(bg, Prop::Scale))
		scale_bg(1.f);

	switch(state) {
		case StateType::Clock:
		case StateType::Lyrics:
		case StateType::Custom:
			SwipeView::start(bg, state);
			resize(SwipeView::get_width(state), 38, false, 19);
			break;

		case StateType::MusicPlayer:
			resize(410, 165, true, 32);
			MusicPlayerView::start(ctx,
				bg,
				{
					.title_  = resources.title_,
					.artist_ = resources.artist_,
					.time_   = resources.time_,
				});
			break;

		case StateType::ControlCenter:
			resize(420, 352, true, 28);
			ControlCenter::start(ctx,
				bg,
				{
					.major_font = resources.main_font_,
					.minor_font = resources.artist_,
				},
				{
					.on_wifi_clicked = on_wifi_clicked,
					.on_bt_clicked   = on_bt_clicked,
				}
				);

		case StateType::Osd:
			resize(SysInfoView::get_width(), 38, false, 19);
			SysInfoView::start(bg);
			break;
	}

	Island::request_redraw(true);
}

void stop() {
	switch(Island::get_state()) {
		case StateType::Clock:
		case StateType::Lyrics:
		case StateType::Custom:
			SwipeView::stop();
			break;
		case StateType::MusicPlayer:
			MusicPlayerView::stop();
			break;
		case StateType::Osd:
			SysInfoView::stop();
			break;
		default:
			break;
	}
}

}
