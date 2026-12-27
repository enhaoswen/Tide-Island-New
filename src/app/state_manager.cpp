#include "app/state_manager.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <utility>

#include <xkbcommon/xkbcommon-keysyms.h>

#include "app/API.hpp"
#include "app/island.hpp"
#include "app/settings.hpp"
#include "app/views/cc_bt.hpp"
#include "app/views/cc_wifi.hpp"
#include "app/views/control_center.hpp"
#include "app/views/music_player.hpp"
#include "app/views/swipe_view.hpp"
#include "app/views/sysinfo.hpp"
#include "backend/timer.hpp"
#include "backend/wayland.hpp"
#include "backend/shortcuts/shortcuts.hpp"
#include "backend/wminfo/wminfo.hpp"
#include "config/config.hpp"
#include "scene/animation.hpp"
#include "utils/log.hpp"
#include "utils/memory.hpp"
#include "views/workspace_overview.hpp"

using namespace std;
using namespace std::chrono;

// Sizes of the pages still to come, from the QML island. Built pages take theirs from size_of().

// Size of Workspace (long_capsule): 220*38                   radius 19
// Size of BluetoothExpanded: 410*165                         radius 32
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

constexpr float k_workspace_min_width  = 180.f;
constexpr float k_workspace_min_height = 120.f;

constexpr float k_overview_gap           = 6.f;
constexpr float k_overview_padding       = 14.f;
constexpr float k_overview_corner_radius = 30.f; // outer corners of the workspace grid
constexpr float k_overview_max_share     = .95f; // of the monitor's usable area, per axis

struct StateSize {
	uint32_t width_{};
	uint32_t height_{};
	float    radius_{};
};

constexpr uint32_t to_px(float size) {
	return static_cast<uint32_t>(size);
}

float get_overview_span(float cell, int cells) {
	const auto count{static_cast<float>(cells)};
	return cell * count + k_overview_gap * (count - 1.f) + k_overview_padding * 2.f;
}

WorkspaceOverview::Cell get_workspace_cell() {
	const auto monitors{WmInfo::get_monitors()};
	if(monitors.empty())
		return {.width = k_workspace_min_width, .height = k_workspace_min_height};

	const auto  focused{ranges::find_if(monitors, &WmInfo::Monitor::is_focused)};
	const auto& monitor{focused != monitors.end() ? *focused : monitors.front()};
	const auto  [left, top, right, bottom]{monitor.reserved};
	const float usable_width{static_cast<float>(monitor.width - left - right)};
	const float usable_height{static_cast<float>(monitor.height - top - bottom)};
	const float width{max(k_workspace_min_width, usable_width * WorkspaceOverview::k_workspace_scale)};
	const float height{max(k_workspace_min_height, usable_height * WorkspaceOverview::k_workspace_scale)};

	// The cells follow the monitor's size, so a scaled-up grid could outgrow it: shrink them until it fits.
	const auto  [columns, rows]{WorkspaceOverview::get_grid()};
	const float island_scale{Settings::get_settings().scale_};
	const auto  fit_of{[island_scale](float usable, float cell, int cells) {
		const float cells_span{cell * static_cast<float>(cells)};
		const float chrome{get_overview_span(cell, cells) - cells_span};
		return (usable * k_overview_max_share / island_scale - chrome) / cells_span;
	}};
	const float fit{min({1.f, fit_of(usable_width, width, columns), fit_of(usable_height, height, rows)})};
	if(fit <= 0.f)
		return {.width = width, .height = height};
	return {
		.width       = width * fit,
		.height      = height * fit,
		.image_scale = WorkspaceOverview::k_workspace_scale * fit,
	};
}

StateSize get_overview_size() {
	const WorkspaceOverview::Cell cell{get_workspace_cell()};
	const auto                    [columns, rows]{WorkspaceOverview::get_grid()};
	return {
		.width_  = to_px(round(get_overview_span(cell.width, columns))),
		.height_ = to_px(round(get_overview_span(cell.height, rows))),
		.radius_ = k_overview_corner_radius + k_overview_padding,
	};
}

StateSize size_of(StateType t) {
	switch(t) {
		case StateType::Clock:
		case StateType::Lyrics:
		case StateType::Custom:
			return {.width_ = SwipeView::get_width(t), .height_ = 38, .radius_ = 19};
		case StateType::MusicPlayer:
			return {.width_  = to_px(MusicPlayerView::k_width), .height_ = to_px(MusicPlayerView::k_height),
			        .radius_ = 32};
		case StateType::ControlCenter:
			return {.width_  = to_px(ControlCenter::k_width), .height_ = to_px(ControlCenter::get_height()),
			        .radius_ = 28};
		case StateType::Osd:
			return {.width_ = SysInfoView::get_width(), .height_ = 38, .radius_ = 19};
		case StateType::Wifi:
			return {.width_ = 440, .height_ = 452, .radius_ = 20};
		case StateType::Bluetooth:
			return {.width_ = 440, .height_ = 392, .radius_ = 20};
		case StateType::WorkspaceOverview:
			return get_overview_size();
		case StateType::None:
			return {.width_ = Island::k_rest_width, .height_ = 0, .radius_ = Island::k_rest_radius};
	}
	return {.width_ = Island::k_rest_width, .height_ = Island::k_rest_height, .radius_ = Island::k_rest_radius};
}

StateManager::Resources resources{};
Object::Context         ctx{};
Object::Handle          root{};
Object::Handle          bg{};

constexpr float k_hover_scale{1.03f};
constexpr float k_drag_threshold{6.f};

constexpr auto k_reveal_after{milliseconds{80}};
constexpr auto k_hide_after{milliseconds{400}};

float              top_gap{}; // between the surface's top and the island, in island units
bool               is_pointer_near{};
Timer::EventHandle reveal_timer{};

StateType resting_state{StateType::Clock}; // collapsed page to return to

bool is_expended(StateType type) {
	switch(type) {
		case StateType::Clock:
		case StateType::Lyrics:
		case StateType::Custom:
		case StateType::Osd:
		case StateType::None:
			return false;

		case StateType::MusicPlayer:
		case StateType::ControlCenter:
		case StateType::Wifi:
		case StateType::Bluetooth:
		case StateType::WorkspaceOverview:
			return true;
	}

	return false;
}

void toggle_page(StateType page) {
	if(is_expended(Island::get_state()))
		StateManager::collapse();
	else
		StateManager::switch_state(page);
}

void on_bg_click(const Object::Event& e) {
	if(e.button_ == Object::Button::Left) {
		toggle_page(StateType::MusicPlayer);
	} else if(e.button_ == Object::Button::Right) {
		toggle_page(StateType::ControlCenter);
	}
}

void hover(bool is_on);

void resize(const uint32_t width, const uint32_t height, bool is_expended, float radius = -1.f) {

	Island::set_priority(is_expended ? Island::k_priority_expended : Island::k_priority_transition);

	AnimCallback on_done{};

	if(!is_expended) {
		on_done = [] {
			if(ctx.is_animating(bg, Prop::W) || ctx.is_animating(bg, Prop::H))
				return;
			Island::set_priority(Island::k_priority_normal);
			// Hover events were dropped during the transition; catch up with the pointer.
			if(ctx.get_hovered() == bg)
				hover(true);
			Island::request_redraw(true);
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
}

void scale_bg(const float to) {
	ctx.animate(Object::SAnimDesc{
		.h_     = bg,
		.to_    = to,
		.s_     = Springs::k_gentle,
		.delay_ = 0,
		.p_     = Prop::Scale,
	});
}

void hover(const bool is_on) {
	scale_bg(is_on ? k_hover_scale : 1.f);
}

// The only place that sizes the surface: it grows at once to fit where the island is heading,
// and shrinks only once the island has settled, so it never clips the capsule mid-animation.
void fit_surface() {
	const Frame f{ctx.get_frame(bg)};
	const auto  peak = [](Prop p, float now) { return max(now, ctx.get_anim_target(bg, p).value_or(now)); };
	const float scale{max(1.f, peak(Prop::Scale, ctx.get_scale(bg)))};
	const float w{max(peak(Prop::W, f.width_), SwipeView::get_drag_width())};
	const float h{peak(Prop::H, f.height_)};

	static uint16_t asked_w{}, asked_h{};
	auto            need_w{static_cast<uint16_t>(ceil(w * scale))};
	// With no page, a strip along the edge stays to catch the pointer.
	auto            need_h{static_cast<uint16_t>(h > 0.f ? max(1.f, ceil(top_gap + h * scale)) : 1.f)};
	const bool      is_settling{ctx.is_animating(bg, Prop::W) || ctx.is_animating(bg, Prop::H) ||
		ctx.is_animating(bg, Prop::Scale) || SwipeView::get_drag_width() > 0.f};
	if(is_settling) {
		need_w = max(need_w, asked_w);
		need_h = max(need_h, asked_h);
	}
	if(need_w == 0 || need_h == 0 || (need_w == asked_w && need_h == asked_h))
		return;
	asked_w = need_w;
	asked_h = need_h;
	Island::get_surface().request_resize(need_w, need_h);
	Island::request_redraw(true);
}

void on_hovered([[maybe_unused]] const Object::Event& event) {
	if(is_expended(Island::get_state()) || Island::get_island().current_priority_ > Island::k_priority_hover)
		return;
	hover(ctx.get_hovered() == bg);
}

void toggle_overview() {
	if(Island::get_state() == StateType::WorkspaceOverview)
		StateManager::collapse();
	else
		StateManager::switch_state(StateType::WorkspaceOverview);
}

void on_reveal_timer() {
	reveal_timer = {};
	if(ctx.is_dragging()) {
		reveal_timer = Api::push_event(k_hide_after, on_reveal_timer, 0.f);
		return;
	}
	const StateType state{Island::get_state()};
	if(!is_expended(state) && is_pointer_near == (state == StateType::None))
		StateManager::collapse();
}

void set_pointer_near(bool is_near) {
	if(!Settings::get_settings().is_auto_hide_ || is_near == is_pointer_near)
		return;
	is_pointer_near = is_near;
	Api::cancel_event(reveal_timer);
	reveal_timer = Api::push_event(is_near ? k_reveal_after : k_hide_after, on_reveal_timer, 0.f);
}

void on_wifi_clicked();

void on_bt_clicked();

void on_control_center_back();

void on_overview_focus();

void on_swipe_page(const StateType page) {
	resting_state = page;
	Island::set_state(page);
	const StateSize size{size_of(page)};
	resize(size.width_, size.height_, false, size.radius_);
	// The hover-leave of a drag released outside is dropped during the transition.
	if(ctx.get_hovered() != bg && (ctx.get_scale(bg) != 1.f || ctx.is_animating(bg, Prop::Scale)))
		scale_bg(1.f);
	Island::request_redraw(true);
}
}

namespace StateManager {
void init(const Resources& arg_resources) {
	resources = arg_resources;

	const Config::TideConfig& config{Config::get_config()};
	const bool                is_auto_hide{Settings::get_settings().is_auto_hide_};
	if(is_auto_hide)
		top_gap = static_cast<float>(config.anchor_top) / Settings::get_settings().scale_;
	root = ctx.create_root(Island::k_rest_width, Island::k_rest_height);

	bg = ctx.create_rect(root,
		Object::RectDesc{
			.frame_ =
			Frame{
				.x_      = 0.f,
				.y_      = 0.f,
				.width_  = static_cast<float>(Island::k_rest_width),
				.height_ = is_auto_hide ? 0.f : static_cast<float>(Island::k_rest_height),
			},

			.color_  = config.color,
			.radius_ = Island::k_rest_radius,
		});

	ctx.set_layout(root,
		Object::LayoutData{
			.padding_ = {.top_ = top_gap},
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

	if(!config.overview_shortcut.empty())
		static_cast<void>(Shortcuts::bind(config.overview_shortcut, toggle_overview));
}

Object::Context& get_context() {
	return ctx;
}

void sync_surface() {
	if(root)
		fit_surface();
	// Root follows the surface: it may only change in the frame the new buffer is used.
	Island::get_surface().sync();
	if(!root)
		return;
	// Actual size: the backend pads and rounds the requested one.
	if(!Island::get_surface().is_resize_pending()) {
		const auto [w, h] = Island::get_surface().get_size();
		ctx.set_size(root, w, h);
		ctx.set_pointer_center(w * .5f);
		ctx.layout();
	}

	const bool is_blur{Settings::get_settings().is_blur_};
	Island::get_surface().set_blur(is_blur);
	if(is_blur) {
		const Frame f{ctx.get_absolute_frame(bg)};
		Island::get_surface().set_blur_shape(f.x_,
			f.y_,
			f.width_,
			f.height_,
			ctx.rect(bg).get_radius() * ctx.get_absolute_scale(bg));
	}
}

void switch_state(const StateType state) {
	stop();
	// The next state looks up again whatever fallback it needs, e.g. for a CJK title.
	Api::release_font_fallbacks();
	Utils::trim_heap();

	Island::set_state(state);
	Island::get_surface().set_keyboard_focusable(is_expended(state));
	if(ctx.get_scale(bg) != 1.f || ctx.is_animating(bg, Prop::Scale))
		scale_bg(1.f);

	switch(state) {
		case StateType::Clock:
		case StateType::Lyrics:
		case StateType::Custom:
			SwipeView::start(bg, state);
			break;

		case StateType::MusicPlayer:
			MusicPlayerView::start(ctx,
				bg,
				{
					.title_  = resources.title_,
					.artist_ = resources.artist_,
					.time_   = resources.time_,
				});
			break;

		case StateType::ControlCenter:
			ControlCenter::start(ctx,
				bg,
				{
					.major_font   = resources.main_font_,
					.minor_font   = resources.artist_,
					.label_font   = resources.label_,
					.caption_font = resources.time_,
				},
				{
					.on_wifi_clicked = on_wifi_clicked,
					.on_bt_clicked   = on_bt_clicked,
				}
				);
			break;

		case StateType::Osd:
			SysInfoView::start(bg);
			break;

		case StateType::Wifi:
			CcWifi::start(ctx,
				bg,
				{
					.major_font   = resources.main_font_,
					.minor_font   = resources.artist_,
					.label_font   = resources.label_,
					.caption_font = resources.time_,
				},
				on_control_center_back);
			break;

		case StateType::Bluetooth:
			CcBT::start(ctx,
				bg,
				{
					.major_font   = resources.main_font_,
					.minor_font   = resources.artist_,
					.label_font   = resources.label_,
					.caption_font = resources.time_,
				},
				on_control_center_back);
			break;

		case StateType::WorkspaceOverview:
			WmInfo::start();
			WorkspaceOverview::start(ctx, bg, get_workspace_cell(), on_overview_focus);
			break;

		case StateType::None:
			break;
	}

	const StateSize size{size_of(state)};
	resize(size.width_, size.height_, is_expended(state), size.radius_);

	Island::request_redraw(true);
}

void collapse() {
	const bool should_hide{Settings::get_settings().is_auto_hide_ && !is_pointer_near};
	switch_state(should_hide ? StateType::None : resting_state);
}

void on_pointer_moved(float y) {
	set_pointer_near(y <= top_gap + static_cast<float>(Island::k_rest_height) * k_hover_scale);
}

void on_pointer_left() {
	set_pointer_near(false);
}

void handle_key(void*, const Wayland::KeyEvent& event) {
	const auto has_modifier = [&event](Wayland::KeyModifier m) { return (event.modifiers & to_underlying(m)) != 0; };
	if(ctx.dispatch_key({
		.keysym_    = event.keysym,
		.text_      = event.text,
		.is_shift_  = has_modifier(Wayland::KeyModifier::Shift),
		.is_ctrl_   = has_modifier(Wayland::KeyModifier::Ctrl),
		.is_alt_    = has_modifier(Wayland::KeyModifier::Alt),
		.is_super_  = has_modifier(Wayland::KeyModifier::Super),
		.is_repeat_ = event.is_repeat,
	})) {
		Island::request_redraw(true);
		return;
	}
	if(event.keysym == XKB_KEY_Escape && !event.is_repeat && is_expended(Island::get_state()))
		collapse();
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
		case StateType::ControlCenter:
			ControlCenter::stop();
			break;
		case StateType::Wifi:
			CcWifi::stop();
			break;
		case StateType::Bluetooth:
			CcBT::stop();
			break;
		case StateType::WorkspaceOverview:
			WorkspaceOverview::stop();
			WmInfo::stop();
			break;

		default:
			break;
	}
}

}

namespace {

void on_wifi_clicked() {
	StateManager::switch_state(StateType::Wifi);
}

void on_bt_clicked() {
	StateManager::switch_state(StateType::Bluetooth);
}

void on_control_center_back() {
	StateManager::switch_state(StateType::ControlCenter);
}

void on_overview_focus() {
	StateManager::collapse();
}

}
