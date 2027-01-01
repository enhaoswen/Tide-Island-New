// Tide Island Wayland backend

//
// This translation unit owns the native Wayland and layer-shell state; the
// graphics-API windows live in GpuSurface.
//

#include "backend/wayland.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <poll.h>
#include <unistd.h>
#include <wayland-client-core.h>
#include <wayland-client-protocol.h>
#include <wayland-client.h>
#include <linux/input-event-codes.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-compose.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include "ext-background-effect-v1-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "text-input-unstable-v3-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "backend/timer.hpp"
#include "gpu/gpu_surface.hpp"
#include "utils/log.hpp"
#include "utils/memory.hpp"
#include "utils/page_allocator.hpp"

using namespace std;

namespace {

template<auto DeleteFunc>
struct DeleteWayland {
	void operator()(auto* ptr) const {
		if(ptr) {
			DeleteFunc(ptr);
		}
	}
};

unique_ptr<wl_display, DeleteWayland<wl_display_disconnect> >                display{nullptr};
unique_ptr<wl_registry, DeleteWayland<wl_registry_destroy> >                 registry{nullptr};
unique_ptr<wl_compositor, DeleteWayland<wl_compositor_destroy> >             compositor{nullptr};
unique_ptr<zwlr_layer_shell_v1, DeleteWayland<zwlr_layer_shell_v1_destroy> > layer_shell{nullptr};
unique_ptr<wp_fractional_scale_manager_v1, DeleteWayland<wp_fractional_scale_manager_v1_destroy> >
fractional_scale_manager{nullptr};
unique_ptr<wp_viewporter, DeleteWayland<wp_viewporter_destroy> > viewporter{nullptr};
unique_ptr<wl_seat, DeleteWayland<wl_seat_release> > seat{nullptr};
unique_ptr<wl_pointer, DeleteWayland<wl_pointer_release> > pointer{nullptr};
unique_ptr<wl_keyboard, DeleteWayland<wl_keyboard_release> > keyboard{nullptr};
// Declared context → keymap → state so static destruction releases them in reverse.
unique_ptr<xkb_context, DeleteWayland<xkb_context_unref> > xkb_ctx{nullptr};
unique_ptr<xkb_keymap, DeleteWayland<xkb_keymap_unref> > xkb_map{nullptr};
unique_ptr<xkb_state, DeleteWayland<xkb_state_unref> > xkb_kb_state{nullptr};
unique_ptr<xkb_compose_state, DeleteWayland<xkb_compose_state_unref> > compose_state{nullptr}; // see compose()
unique_ptr<zwp_text_input_manager_v3, DeleteWayland<zwp_text_input_manager_v3_destroy> > text_input_manager{nullptr};
unique_ptr<zwp_text_input_v3, DeleteWayland<zwp_text_input_v3_destroy> > text_input{nullptr};
unique_ptr<ext_background_effect_manager_v1, DeleteWayland<ext_background_effect_manager_v1_destroy> > effect_manager{
	nullptr};

struct BlurShape {
	float x_{}, y_{}, width_{}, height_{}, radius_{};
};

using BlurRects = PageVector<array<int32_t, 4> >;

}

namespace Wayland {

// Lives in pages of its own, so destroying it leaves nothing behind in the malloc heap.
struct SurfaceState : PageAllocated {
	// Declared in the order of creation; destruction runs in reverse, which the protocols ask for.
	unique_ptr<wl_surface, DeleteWayland<wl_surface_destroy> >                         surface{nullptr};
	unique_ptr<wp_fractional_scale_v1, DeleteWayland<wp_fractional_scale_v1_destroy> > fractional_scale{nullptr};
	unique_ptr<wp_viewport, DeleteWayland<wp_viewport_destroy> >                       viewport{nullptr};
	unique_ptr<ext_background_effect_surface_v1, DeleteWayland<ext_background_effect_surface_v1_destroy> >
	background_effect{nullptr};
	unique_ptr<zwlr_layer_surface_v1, DeleteWayland<zwlr_layer_surface_v1_destroy> > layer_surface{nullptr};
	unique_ptr<GpuSurface::Window, DeleteWayland<GpuSurface::destroy_window> >       window{nullptr};
	unique_ptr<wl_callback, DeleteWayland<wl_callback_destroy> >                     frame_callback{nullptr};

	SurfaceState* next{}; // in the list of all surfaces

	PointerCallbacks  pointer_callbacks{};
	KeyboardCallbacks keyboard_callbacks{};

	void (*closed)(void* user_data){};

	void* user_data{};

	uint32_t current_width{};
	uint32_t current_height{};
	uint32_t configured_width{};
	uint32_t prev_configured_width{};
	uint32_t requested_width{};
	uint32_t requested_height{};
	uint32_t asked_width{};
	uint32_t asked_height{};
	uint32_t padding_side{};
	uint32_t padding_below{};
	uint32_t buffer_width{};
	uint32_t buffer_height{};
	uint32_t pending_width{};
	uint32_t pending_height{};
	uint32_t pending_buffer_width{};
	uint32_t pending_buffer_height{};
	float    output_scale{1.f};
	float    scale{1.f}; // logical pixels per surface unit
	float    last_rel_x{};

	bool fills_width{}; // the compositor sizes this axis
	bool fills_height{};
	bool is_configured{};
	bool is_closed{};
	bool is_resize_deferred{}; // requested before the first configure
	bool has_pending{};
	bool has_pending_redraw{};
	bool should_draw_hidden{true};

	chrono::steady_clock::time_point frame_requested{};

	bool is_keyboard_focusable{};
	bool has_interactivity_pending{};
	// ON_DEMAND only gets focus on hover or click, so focus is taken with EXCLUSIVE and
	// handed back to ON_DEMAND once it arrives; other windows can take it again from there.
	bool is_grabbing_keyboard{};
	bool should_hold_keyboard{}; // stays EXCLUSIVE instead

	array<int32_t, 4> text_caret{}; // x, y, width, height in logical pixels

	bool      is_blur_enabled{};
	bool      is_blur_shaped{};
	BlurShape blur_shape{};
	BlurRects blur_sent{};
	BlurRects blur_scratch{};
};

}

namespace {

using Wayland::SurfaceState;

struct OutputEntry {
	wl_output*      proxy{};
	Wayland::Output info{};
	bool            is_announced{};
};

void destroy_output(wl_output* output) {
	if(wl_output_get_version(output) >= WL_OUTPUT_RELEASE_SINCE_VERSION)
		wl_output_release(output);
	else
		wl_output_destroy(output);
}

vector<OutputEntry>      outputs{};
Wayland::OutputCallbacks output_callbacks{};

// Set once exit() has begun: the driver may already be torn down, so surfaces in globals are left to the system.
bool is_exiting{};

SurfaceState* first_surface{};
SurfaceState* pointer_focus{};
SurfaceState* keyboard_focus{};
SurfaceState* text_focus{}; // takes text from the input method

float pointer_x{};
float pointer_y{};
float pointer_center_x{};
bool  is_pointer_motion_pending{};
float pending_scroll{};
bool  has_pointer_frames{}; // wl_pointer >= v5 groups events with wl_pointer.frame

int wayland_fd{-1};

int32_t            repeat_rate{};  // keys per second; 0 disables repeat
int32_t            repeat_delay{}; // ms
uint32_t           repeat_key{};   // XKB keycode
Timer::EventHandle repeat_timer{};

// What the input method sent since its last `done`, which applies it as a whole.
struct PendingText {
	string commit{};
	string preedit{};
	size_t caret{};
};

PendingText       pending_text{};
array<int32_t, 4> sent_text_caret{};
uint32_t          text_commits{};  // state commits sent, which `done` echoes
bool              is_text_stale{}; // the last `done` answered an older commit, so no state may be sent

bool is_blur_capable{false};
bool has_blur_warned{false};

// Null for a surface that is already destroyed or was not made here.
SurfaceState* find_surface(const wl_surface* proxy) {
	if(!proxy)
		return nullptr;
	for(SurfaceState* it{first_surface}; it; it = it->next)
		if(it->surface.get() == proxy)
			return it;
	return nullptr;
}

uint32_t to_logical(const SurfaceState& s, uint32_t extent) {
	// The tolerance keeps float error, as in 140 * 1.1f, from adding a pixel.
	return static_cast<uint32_t>(ceil(static_cast<float>(extent) * s.scale - 1e-3f));
}

float get_output_scale(const SurfaceState& s) {
	return s.viewport && s.fractional_scale ? s.output_scale : 1.0f;
}

void frame_done(void* data, wl_callback*, uint32_t) {
	static_cast<SurfaceState*>(data)->frame_callback.reset();
}

constexpr wl_callback_listener k_frame_listener{.done = frame_done};

void effect_capabilities(void*, ext_background_effect_manager_v1*, uint32_t flags) {
	const bool is_capable{(flags & EXT_BACKGROUND_EFFECT_MANAGER_V1_CAPABILITY_BLUR) != 0};
	if(is_capable != is_blur_capable) {
		is_blur_capable = is_capable;
		for(SurfaceState* it{first_surface}; it; it = it->next) {
			it->blur_sent.clear();
			it->has_pending_redraw = true;
		}
	}
	Log::logger(Log::LogLevel::Debug, "Background effect capabilities: 0x{:x}", flags);
}

constexpr ext_background_effect_manager_v1_listener k_effect_manager_listener{
	.capabilities = effect_capabilities,
};

void build_blur_rects(const BlurShape& shape, bool is_shaped, BlurRects& out) {
	out.clear();
	if(!(shape.width_ > 0.f) || !(shape.height_ > 0.f))
		return;
	// Each strip would otherwise remap the growing vector.
	out.reserve(256);
	if(is_shaped) {
		const int left{static_cast<int>(floor(shape.x_))};
		const int top{static_cast<int>(floor(shape.y_))};
		out.push_back({left,
		               top,
		               static_cast<int>(ceil(shape.x_ + shape.width_)) - left,
		               static_cast<int>(ceil(shape.y_ + shape.height_)) - top,});
		return;
	}
	const float r{clamp(shape.radius_, 0.f, min(shape.width_, shape.height_) * 0.5f)};
	const float top_center{shape.y_ + r};
	const float bottom_center{shape.y_ + shape.height_ - r};
	// Most compositors clip blur to whole logical pixels without looking at alpha: keep every strip inside the curve,
	// since blur past the drawn edge shows far more than an unblurred rim inside it.
	const int   first_row{static_cast<int>(ceil(shape.y_))};
	const int   last_row{static_cast<int>(floor(shape.y_ + shape.height_))};

	for(int row{first_row}; row < last_row; ++row) {
		// Distance from the corner circle center to the row edge farther from it: the narrowest the curve gets.
		float d{0.f};
		if(static_cast<float>(row) < top_center)
			d = top_center - static_cast<float>(row);
		else if(static_cast<float>(row + 1) > bottom_center)
			d = static_cast<float>(row + 1) - bottom_center;
		const float inset{d > 0.f ? r - sqrt(max(0.f, r * r - d * d)) : 0.f};
		const int   left{static_cast<int>(ceil(shape.x_ + inset))};
		const int   right{static_cast<int>(floor(shape.x_ + shape.width_ - inset))};
		if(right <= left)
			continue;

		if(!out.empty()) {
			auto& last{out.back()};
			if(last[0] == left && last[2] == right - left && last[1] + last[3] == row) {
				++last[3];
				continue;
			}
		}
		out.push_back({left, row, right - left, 1});
	}
}

void flush_blur(SurfaceState& s) {
	if(!s.background_effect || !is_blur_capable)
		return;

	if(s.is_blur_enabled)
		build_blur_rects(s.blur_shape, s.is_blur_shaped, s.blur_scratch);
	else
		s.blur_scratch.clear();

	if(s.blur_scratch == s.blur_sent)
		return;

	if(s.blur_scratch.empty()) {
		ext_background_effect_surface_v1_set_blur_region(s.background_effect.get(), nullptr);
	} else {
		wl_region* region{wl_compositor_create_region(compositor.get())};
		if(!region) {
			Log::logger(Log::LogLevel::Error, "Failed to create blur region");
			return;
		}
		for(const auto& [x, y, w, h] : s.blur_scratch)
			wl_region_add(region, x, y, w, h);
		ext_background_effect_surface_v1_set_blur_region(s.background_effect.get(), region);
		wl_region_destroy(region);
	}
	s.blur_sent.swap(s.blur_scratch);
}

// A callback may destroy the surface it is called for, so nothing below touches one after calling back.

void flush_pointer_motion() {
	if(!exchange(is_pointer_motion_pending, false) || !pointer_focus || !pointer_focus->pointer_callbacks.motion_)
		return;
	const float scale{pointer_focus->scale};
	pointer_focus->pointer_callbacks.motion_(pointer_focus->user_data,
		pointer_x / scale,
		pointer_y / scale,
		pointer_center_x / scale);
}

void flush_pointer_scroll() {
	if(const float dy{exchange(pending_scroll, 0.f)};
		dy != 0.f && pointer_focus && pointer_focus->pointer_callbacks.scroll_)
		pointer_focus->pointer_callbacks.scroll_(pointer_focus->user_data, dy / pointer_focus->scale);
}

void queue_pointer_motion(wl_fixed_t surface_x, wl_fixed_t surface_y) {
	SurfaceState& s{*pointer_focus};
	pointer_x = static_cast<float>(wl_fixed_to_double(surface_x));
	pointer_y = static_cast<float>(wl_fixed_to_double(surface_y));

	// An in-flight motion event may still use the pre-configure surface width.
	float center_x{static_cast<float>(s.configured_width) * .5f};
	if(s.prev_configured_width != 0) {
		const float old_center{static_cast<float>(s.prev_configured_width) * .5f};
		if(abs((pointer_x - old_center) - s.last_rel_x) < abs((pointer_x - center_x) - s.last_rel_x)) {
			center_x = old_center;
		} else {
			s.prev_configured_width = 0;
		}
	}
	pointer_center_x          = center_x;
	s.last_rel_x              = pointer_x - center_x;
	is_pointer_motion_pending = true;
	if(!has_pointer_frames) {
		flush_pointer_motion();
	}
}

SurfaceState* drop_pointer_focus() {
	is_pointer_motion_pending = false;
	pending_scroll            = 0.f;
	return exchange(pointer_focus, nullptr);
}

void release_pointer_focus() {
	SurfaceState* const left{drop_pointer_focus()};
	if(!left)
		return;
	left->prev_configured_width = 0;
	if(left->pointer_callbacks.leave_) {
		left->pointer_callbacks.leave_(left->user_data);
	}
}

Wayland::PointerButton to_pointer_button(uint32_t button) {
	switch(button) {
		case BTN_LEFT:
			return Wayland::PointerButton::Left;
		case BTN_RIGHT:
			return Wayland::PointerButton::Right;
		case BTN_MIDDLE:
			return Wayland::PointerButton::Middle;
		default:
			return Wayland::PointerButton::Other;
	}
}

void pointer_enter(void*,
	wl_pointer*,
	uint32_t,
	wl_surface* entered_surface,
	wl_fixed_t  surface_x,
	wl_fixed_t  surface_y) {
	release_pointer_focus();
	pointer_focus = find_surface(entered_surface);
	if(!pointer_focus)
		return;

	pointer_focus->prev_configured_width = 0;
	queue_pointer_motion(surface_x, surface_y);
}

void pointer_leave(void*, wl_pointer*, uint32_t, wl_surface* left_surface) {
	if(pointer_focus && pointer_focus == find_surface(left_surface)) {
		release_pointer_focus();
	}
}

void pointer_motion(void*, wl_pointer*, uint32_t, wl_fixed_t surface_x, wl_fixed_t surface_y) {
	if(pointer_focus) {
		queue_pointer_motion(surface_x, surface_y);
	}
}

void pointer_button(void*, wl_pointer*, uint32_t, uint32_t, uint32_t button, uint32_t state) {
	// The press must be hit-tested at the position it happened at.
	flush_pointer_motion();

	if(pointer_focus && pointer_focus->pointer_callbacks.button_) {
		pointer_focus->pointer_callbacks.button_(pointer_focus->user_data,
			to_pointer_button(button),
			state == WL_POINTER_BUTTON_STATE_PRESSED);
	}
}

void pointer_axis(void*, wl_pointer*, uint32_t, uint32_t axis, wl_fixed_t value) {
	if(!pointer_focus || axis != WL_POINTER_AXIS_VERTICAL_SCROLL)
		return;
	pending_scroll += static_cast<float>(wl_fixed_to_double(value));
	if(!has_pointer_frames)
		flush_pointer_scroll();
}

void pointer_frame(void*, wl_pointer*) {
	flush_pointer_motion();
	flush_pointer_scroll();
}

void pointer_axis_source(void*, wl_pointer*, uint32_t) {
}

void pointer_axis_stop(void*, wl_pointer*, uint32_t, uint32_t) {
}

void pointer_axis_discrete(void*, wl_pointer*, uint32_t, int32_t) {
}

constexpr wl_pointer_listener k_pointer_listener{
	.enter                   = pointer_enter,
	.leave                   = pointer_leave,
	.motion                  = pointer_motion,
	.button                  = pointer_button,
	.axis                    = pointer_axis,
	.frame                   = pointer_frame,
	.axis_source             = pointer_axis_source,
	.axis_stop               = pointer_axis_stop,
	.axis_discrete           = pointer_axis_discrete,
	.axis_value120           = nullptr,
	.axis_relative_direction = nullptr,
#ifdef WL_POINTER_WARP_SINCE_VERSION
	.warp = nullptr,
#endif
};

uint8_t get_modifiers() {
	constexpr array<pair<const char*, Wayland::KeyModifier>, 4> k_names{{
		{XKB_MOD_NAME_SHIFT, Wayland::KeyModifier::Shift},
		{XKB_MOD_NAME_CTRL, Wayland::KeyModifier::Ctrl},
		{XKB_VMOD_NAME_ALT, Wayland::KeyModifier::Alt},
		{XKB_VMOD_NAME_SUPER, Wayland::KeyModifier::Super},
	}};
	uint8_t flags{};
	for(const auto& [name, modifier] : k_names) {
		if(xkb_state_mod_name_is_active(xkb_kb_state.get(), name, XKB_STATE_MODS_EFFECTIVE) > 0)
			flags |= to_underlying(modifier);
	}
	return flags;
}

// Dead keys and the Compose key. The table takes memory few layouts need, so it is loaded by the first such key
// and dropped with the keyboard focus. Returns Nothing for a key that is not part of a sequence.
xkb_compose_status compose(xkb_keysym_t keysym) {
	if(!compose_state) {
		if(keysym != XKB_KEY_Multi_key && (keysym < XKB_KEY_dead_grave || keysym > XKB_KEY_dead_longsolidusoverlay))
			return XKB_COMPOSE_NOTHING;
		const char* locale{"C"};
		for(const char* const name : {"LC_ALL", "LC_CTYPE", "LANG"})
			if(const char* const value{getenv(name)}; value && *value) {
				locale = value;
				break;
			}
		xkb_compose_table* const table{
			xkb_compose_table_new_from_locale(xkb_ctx.get(), locale, XKB_COMPOSE_COMPILE_NO_FLAGS)};
		if(!table)
			return XKB_COMPOSE_NOTHING;
		compose_state.reset(xkb_compose_state_new(table, XKB_COMPOSE_STATE_NO_FLAGS));
		xkb_compose_table_unref(table);
		if(!compose_state)
			return XKB_COMPOSE_NOTHING;
	}
	if(xkb_compose_state_feed(compose_state.get(), keysym) == XKB_COMPOSE_FEED_IGNORED)
		return XKB_COMPOSE_NOTHING;
	return xkb_compose_state_get_status(compose_state.get());
}

void emit_key(uint32_t code, bool is_repeat) {
	if(!keyboard_focus || !keyboard_focus->keyboard_callbacks.key)
		return;
	array<char, 64> utf8{};
	xkb_keysym_t    keysym{xkb_state_key_get_one_sym(xkb_kb_state.get(), code)};
	int             length{};
	switch(is_repeat ? XKB_COMPOSE_NOTHING : compose(keysym)) {
		case XKB_COMPOSE_COMPOSING:
		case XKB_COMPOSE_CANCELLED:
			return;
		case XKB_COMPOSE_COMPOSED:
			keysym = xkb_compose_state_get_one_sym(compose_state.get());
			length = xkb_compose_state_get_utf8(compose_state.get(), utf8.data(), utf8.size());
			break;
		case XKB_COMPOSE_NOTHING:
			length = xkb_state_key_get_utf8(xkb_kb_state.get(), code, utf8.data(), utf8.size());
			break;
	}
	string_view     text{utf8.data(), static_cast<size_t>(clamp(length, 0, static_cast<int>(utf8.size()) - 1))};
	// Enter, Backspace, Escape, Ctrl+letter etc. come out as C0 controls; consumers match their keysym instead.
	if(text.size() == 1 && (static_cast<unsigned char>(text[0]) < 0x20 || text[0] == 0x7f))
		text = {};
	keyboard_focus->keyboard_callbacks.key(keyboard_focus->user_data,
	{
		.keysym    = keysym,
		.modifiers = get_modifiers(),
		.text      = text,
		.is_repeat = is_repeat,
	});
}

void stop_repeat() {
	Timer::cancel(repeat_timer);
	repeat_timer = {};
	repeat_key   = 0;
}

void on_repeat() {
	repeat_timer = {};
	if(!keyboard_focus || !xkb_kb_state || repeat_key == 0 || repeat_rate <= 0)
		return;
	repeat_timer = Timer::push(chrono::microseconds{1'000'000 / repeat_rate}, on_repeat, 0.f);
	emit_key(repeat_key, true);
}

void release_keyboard_focus() {
	stop_repeat();
	compose_state.reset();
	if(SurfaceState* const left{exchange(keyboard_focus, nullptr)}; left && left->keyboard_callbacks.leave)
		left->keyboard_callbacks.leave(left->user_data);
}

void keyboard_keymap(void*, wl_keyboard*, uint32_t format, int32_t fd, uint32_t size) {
	if(format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
		close(fd);
		return;
	}
	// Since wl_seat v7 the compositor may share the fd read-only, so it must be mapped private.
	void* const data{mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0)};
	close(fd);
	if(data == MAP_FAILED) {
		Log::logger(Log::LogLevel::Error, "Failed to map keymap: {}", strerror(errno));
		return;
	}
	stop_repeat();
	xkb_kb_state.reset();
	xkb_map.reset(xkb_keymap_new_from_string(xkb_ctx.get(),
		static_cast<const char*>(data),
		XKB_KEYMAP_FORMAT_TEXT_V1,
		XKB_KEYMAP_COMPILE_NO_FLAGS));
	munmap(data, size);
	if(xkb_map)
		xkb_kb_state.reset(xkb_state_new(xkb_map.get()));
	if(!xkb_kb_state)
		Log::logger(Log::LogLevel::Error, "Failed to compile keymap, keyboard input disabled");
}

void keyboard_enter(void*, wl_keyboard*, uint32_t, wl_surface* entered_surface, wl_array*) {
	release_keyboard_focus();
	keyboard_focus = find_surface(entered_surface);
	if(keyboard_focus && !keyboard_focus->should_hold_keyboard && exchange(keyboard_focus->is_grabbing_keyboard, false)) {
		keyboard_focus->has_interactivity_pending = true;
		keyboard_focus->has_pending_redraw        = true;
	}
}

void keyboard_leave(void*, wl_keyboard*, uint32_t, wl_surface* left_surface) {
	if(keyboard_focus && keyboard_focus == find_surface(left_surface))
		release_keyboard_focus();
}

void keyboard_key(void*, wl_keyboard*, uint32_t, uint32_t, uint32_t key, uint32_t state) {
	if(!keyboard_focus || !xkb_kb_state)
		return;
	// Wayland sends evdev codes; XKB keycodes are offset by 8.
	const uint32_t code{key + 8};
	if(state != WL_KEYBOARD_KEY_STATE_PRESSED) {
		if(code == repeat_key)
			stop_repeat();
		return;
	}
	stop_repeat();
	if(repeat_rate > 0 && xkb_keymap_key_repeats(xkb_map.get(), code)) {
		repeat_key   = code;
		repeat_timer = Timer::push(chrono::milliseconds{repeat_delay}, on_repeat, 0.f);
	}
	emit_key(code, false);
}

void keyboard_modifiers(void*,
	wl_keyboard*,
	uint32_t,
	uint32_t depressed,
	uint32_t latched,
	uint32_t locked,
	uint32_t group) {
	if(xkb_kb_state)
		xkb_state_update_mask(xkb_kb_state.get(), depressed, latched, locked, 0, 0, group);
}

void keyboard_repeat_info(void*, wl_keyboard*, int32_t rate, int32_t delay) {
	repeat_rate  = max(rate, 0);
	repeat_delay = max(delay, 0);
	if(repeat_rate == 0)
		stop_repeat();
}

constexpr wl_keyboard_listener k_keyboard_listener{
	.keymap      = keyboard_keymap,
	.enter       = keyboard_enter,
	.leave       = keyboard_leave,
	.key         = keyboard_key,
	.modifiers   = keyboard_modifiers,
	.repeat_info = keyboard_repeat_info,
};

void flush_interactivity(SurfaceState& s) {
	if(!exchange(s.has_interactivity_pending, false))
		return;
	auto mode{ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE};
	if(s.is_keyboard_focusable) {
		mode = s.is_grabbing_keyboard
			? ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE
			: ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND;
	}
	zwlr_layer_surface_v1_set_keyboard_interactivity(s.layer_surface.get(), mode);
}

void commit_text_input() {
	zwp_text_input_v3_commit(text_input.get());
	++text_commits;
}

void send_text_caret() {
	sent_text_caret                   = text_focus->text_caret;
	const auto& [x, y, width, height] = sent_text_caret;
	zwp_text_input_v3_set_cursor_rectangle(text_input.get(), x, y, width, height);
}

void disable_text_input() {
	text_focus   = nullptr;
	pending_text = {};
	zwp_text_input_v3_disable(text_input.get());
	commit_text_input();
}

void text_input_enter(void*, zwp_text_input_v3*, wl_surface* entered_surface) {
	SurfaceState* const s{find_surface(entered_surface)};
	if(!s || !s->keyboard_callbacks.text)
		return;
	text_focus    = s;
	is_text_stale = false;
	zwp_text_input_v3_enable(text_input.get());
	zwp_text_input_v3_set_content_type(text_input.get(),
		ZWP_TEXT_INPUT_V3_CONTENT_HINT_NONE,
		ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL);
	send_text_caret();
	commit_text_input();
}

void text_input_leave(void*, zwp_text_input_v3*, wl_surface*) {
	SurfaceState* const left{text_focus};
	if(!left)
		return;
	disable_text_input();
	left->keyboard_callbacks.text(left->user_data, {}); // takes unfinished text off the screen
}

void text_input_preedit(void*, zwp_text_input_v3*, const char* text, int32_t begin, int32_t) {
	pending_text.preedit = text ? text : "";
	// A negative position asks for no caret; it stays at the end instead.
	pending_text.caret = min(begin < 0 ? string::npos : static_cast<size_t>(begin), pending_text.preedit.size());
}

void text_input_commit(void*, zwp_text_input_v3*, const char* text) {
	pending_text.commit = text ? text : "";
}

// Never sent, as the text around the caret is not shared with the input method.
void text_input_delete(void*, zwp_text_input_v3*, uint32_t, uint32_t) {
}

void text_input_done(void*, zwp_text_input_v3*, uint32_t serial) {
	const PendingText text{exchange(pending_text, {})};
	is_text_stale = serial != text_commits;
	if(text_focus)
		text_focus->keyboard_callbacks.text(text_focus->user_data,
			{.commit = text.commit, .preedit = text.preedit, .caret = text.caret});
}

constexpr zwp_text_input_v3_listener k_text_input_listener{
	.enter                   = text_input_enter,
	.leave                   = text_input_leave,
	.preedit_string          = text_input_preedit,
	.commit_string           = text_input_commit,
	.delete_surrounding_text = text_input_delete,
	.done                    = text_input_done,
	.action                  = nullptr, // these need version 2
	.language                = nullptr,
	.preedit_hint            = nullptr,
};

void seat_capabilities(void*, wl_seat* current_seat, uint32_t capabilities) {
	const bool has_pointer{(capabilities & WL_SEAT_CAPABILITY_POINTER) != 0};

	if(has_pointer && !pointer) {
		pointer.reset(wl_seat_get_pointer(current_seat));

		if(!pointer) {
			Log::fatal("Failed to create Wayland pointer");
		}

		if(wl_pointer_add_listener(pointer.get(), &k_pointer_listener, nullptr) == -1) {
			Log::fatal("Failed to add Wayland pointer listener");
		}
		has_pointer_frames = wl_pointer_get_version(pointer.get()) >= WL_POINTER_FRAME_SINCE_VERSION;
	} else if(!has_pointer && pointer) {
		release_pointer_focus();
		pointer.reset();
	}

	const bool has_keyboard{(capabilities & WL_SEAT_CAPABILITY_KEYBOARD) != 0};

	if(has_keyboard && !keyboard) {
		if(!xkb_ctx)
			xkb_ctx.reset(xkb_context_new(XKB_CONTEXT_NO_FLAGS));
		if(!xkb_ctx) {
			Log::logger(Log::LogLevel::Error, "Failed to create XKB context, keyboard input disabled");
			return;
		}
		keyboard.reset(wl_seat_get_keyboard(current_seat));
		if(!keyboard) {
			Log::fatal("Failed to create Wayland keyboard");
		}
		if(wl_keyboard_add_listener(keyboard.get(), &k_keyboard_listener, nullptr) == -1) {
			Log::fatal("Failed to add Wayland keyboard listener");
		}
	} else if(!has_keyboard && keyboard) {
		release_keyboard_focus();
		keyboard.reset();
		xkb_kb_state.reset();
		xkb_map.reset();
	}
}

void seat_name(void*, wl_seat*, const char*) {
}

constexpr wl_seat_listener k_seat_listener{
	.capabilities = seat_capabilities,
	.name         = seat_name,
};

OutputEntry* find_output(const wl_output* proxy) {
	const auto it{ranges::find(outputs, proxy, &OutputEntry::proxy)};
	return it != outputs.end() ? &*it : nullptr;
}

void output_geometry(void*,
	wl_output*,
	int32_t,
	int32_t,
	int32_t,
	int32_t,
	int32_t,
	const char*,
	const char*,
	int32_t) {
}

void output_mode(void*, wl_output* proxy, uint32_t flags, int32_t width, int32_t height, int32_t) {
	OutputEntry* const entry{find_output(proxy)};
	if(entry && (flags & WL_OUTPUT_MODE_CURRENT)) {
		entry->info.width  = width;
		entry->info.height = height;
	}
}

void output_done(void*, wl_output* proxy) {
	OutputEntry* const entry{find_output(proxy)};
	if(!entry || exchange(entry->is_announced, true))
		return;
	Log::logger(Log::LogLevel::Debug,
		"Output {}: \"{}\", {}*{}",
		entry->info.id,
		entry->info.name,
		entry->info.width,
		entry->info.height);
	if(output_callbacks.added) {
		const Wayland::Output info{entry->info};
		output_callbacks.added(info);
	}
}

void output_scale(void*, wl_output*, int32_t) {
}

void output_name(void*, wl_output* proxy, const char* name) {
	if(OutputEntry* const entry{find_output(proxy)})
		entry->info.name = name;
}

void output_description(void*, wl_output*, const char*) {
}

constexpr wl_output_listener k_output_listener{
	.geometry    = output_geometry,
	.mode        = output_mode,
	.done        = output_done,
	.scale       = output_scale,
	.name        = output_name,
	.description = output_description,
};

void registry_global(void*, wl_registry* registry, uint32_t name, const char* interface, uint32_t version) {
	const string_view interface_name{interface};

	if(interface_name == wl_compositor_interface.name) {
		compositor.reset(
			static_cast<wl_compositor*>(wl_registry_bind(registry, name, &wl_compositor_interface, min(version, 4u))));
	} else if(interface_name == zwlr_layer_shell_v1_interface.name) {
		layer_shell.reset(static_cast<zwlr_layer_shell_v1*>(
			wl_registry_bind(registry, name, &zwlr_layer_shell_v1_interface, min(version, 4u))));
	} else if(interface_name == wp_fractional_scale_manager_v1_interface.name) {
		fractional_scale_manager.reset(static_cast<wp_fractional_scale_manager_v1*>(
			wl_registry_bind(registry, name, &wp_fractional_scale_manager_v1_interface, min(version, 1u))));

		if(!fractional_scale_manager) {
			Log::fatal("Failed to bind fractional scale manager");
		}
		Log::logger(Log::LogLevel::Debug, "Fractional scale manager bound successfully");
	} else if(interface_name == wp_viewporter_interface.name) {
		viewporter.reset(
			static_cast<wp_viewporter*>(wl_registry_bind(registry, name, &wp_viewporter_interface, min(version, 1u))));

		if(!viewporter) {
			Log::fatal("Failed to bind viewporter");
		}
		Log::logger(Log::LogLevel::Debug, "Viewporter bound successfully");
	} else if(interface_name == ext_background_effect_manager_v1_interface.name) {
		effect_manager.reset(static_cast<ext_background_effect_manager_v1*>(
			wl_registry_bind(registry, name, &ext_background_effect_manager_v1_interface, min(version, 1u))));

		if(!effect_manager) {
			Log::logger(Log::LogLevel::Error, "Failed to bind background effect manager, blur disabled");
			return;
		}
		if(ext_background_effect_manager_v1_add_listener(effect_manager.get(), &k_effect_manager_listener, nullptr) ==
			-1) {
			Log::logger(Log::LogLevel::Error, "Failed to add background effect manager listener, blur disabled");
			effect_manager.reset();
			return;
		}
		Log::logger(Log::LogLevel::Debug, "Background effect manager bound successfully");
	} else if(interface_name == zwp_text_input_manager_v3_interface.name) {
		text_input_manager.reset(static_cast<zwp_text_input_manager_v3*>(
			wl_registry_bind(registry, name, &zwp_text_input_manager_v3_interface, 1)));
	} else if(interface_name == wl_seat_interface.name) {
		seat.reset(static_cast<wl_seat*>(wl_registry_bind(registry, name, &wl_seat_interface, min(version, 7u))));

		if(!seat) {
			Log::fatal("Failed to bind Wayland seat");
		}

		if(wl_seat_add_listener(seat.get(), &k_seat_listener, nullptr) == -1) {
			Log::fatal("Failed to add Wayland seat listener");
		}
	} else if(interface_name == wl_output_interface.name && version >= WL_OUTPUT_DONE_SINCE_VERSION) {
		auto* const output{
			static_cast<wl_output*>(wl_registry_bind(registry, name, &wl_output_interface, min(version, 4u)))};
		if(!output) {
			Log::fatal("Failed to bind Wayland output");
		}
		outputs.push_back({.proxy = output, .info = {.id = name, .name = {}}});
		if(wl_output_add_listener(output, &k_output_listener, nullptr) == -1) {
			Log::fatal("Failed to add Wayland output listener");
		}
	}
}

void registry_remove(void*, wl_registry*, uint32_t id) {
	const auto it{ranges::find(outputs, id, [](const OutputEntry& entry) { return entry.info.id; })};
	if(it == outputs.end()) {
		Log::logger(Log::LogLevel::Error, "Wayland global resource removed (id: {})", id);
		return;
	}
	Log::logger(Log::LogLevel::Debug, "Output {} removed", id);
	const bool was_announced{it->is_announced};
	destroy_output(it->proxy);
	outputs.erase(it);
	if(was_announced && output_callbacks.removed)
		output_callbacks.removed(id);
}

constexpr wl_registry_listener k_registry_listener{
	.global        = registry_global,
	.global_remove = registry_remove,
};

// Surface geometry changes are staged, not applied directly.
//
// With EGL, wl_egl_window_resize() only tells the driver which size the *next*
// buffer should have; the driver decides when it actually reallocates (Mesa and
// NVIDIA egl-wayland2 both do it on the first draw after the resize). Vulkan
// recreates its swapchain at the applied size when the frame is acquired. The
// viewport destination and layer size, however, are plain double-buffered
// surface state committed by that very swap. If they get ahead of the driver,
// the compositor scales a stale-size buffer into the new destination and the
// whole island visibly shrinks/stretches for a frame.
//
// So the GPU window is told right away, and the logical size, viewport and
// layer size are switched together (in Surface::sync) right before the
// next frame is drawn, so all of them land in the same commit as that buffer.
void apply_pending(SurfaceState& s) {
	if(!s.has_pending) {
		return;
	}
	if(s.pending_width != s.current_width || s.pending_height != s.current_height) {
		zwlr_layer_surface_v1_set_size(s.layer_surface.get(),
			s.fills_width ? 0 : s.pending_width,
			s.fills_height ? 0 : s.pending_height);
	}
	if(s.viewport) {
		wl_surface_set_buffer_scale(s.surface.get(), 1);
		wp_viewport_set_destination(s.viewport.get(),
			static_cast<int>(s.pending_width),
			static_cast<int>(s.pending_height));
	}
	s.current_width  = s.pending_width;
	s.current_height = s.pending_height;

	if(!s.window)
		s.configured_width = s.current_width;

	s.buffer_width       = s.pending_buffer_width;
	s.buffer_height      = s.pending_buffer_height;
	s.has_pending        = false;
	s.has_pending_redraw = true;
	Log::logger(Log::LogLevel::Debug, "Surface scale: {:.3f}", s.output_scale);
	Log::logger(Log::LogLevel::Debug, "GPU buffer: {}*{}", s.buffer_width, s.buffer_height);
}

void stage_size(SurfaceState& s, uint32_t width, uint32_t height) {
	if(width == 0 || height == 0 || width > static_cast<uint32_t>(numeric_limits<int32_t>::max()) ||
		height > static_cast<uint32_t>(numeric_limits<int32_t>::max())) {
		Log::fatal("Invalid logical surface size: {}*{}", width, height);
	}
	// A viewport maps the pixel buffer back to the logical surface size.
	const float scale{get_output_scale(s)};
	const float buf_w{round(static_cast<float>(width) * scale)};
	const float buf_h{round(static_cast<float>(height) * scale)};
	if(buf_w < 1 || buf_h < 1 || buf_w >= static_cast<float>(numeric_limits<int>::max()) ||
		buf_h >= static_cast<float>(numeric_limits<int>::max())) {
		Log::fatal("Invalid GPU buffer size: {}*{}", buf_w, buf_h);
	}
	s.pending_width         = width;
	s.pending_height        = height;
	s.pending_buffer_width  = static_cast<uint32_t>(buf_w);
	s.pending_buffer_height = static_cast<uint32_t>(buf_h);
	s.has_pending           = true;

	if(s.window) {
		GpuSurface::resize(*s.window, s.pending_buffer_width, s.pending_buffer_height);
	} else {
		// Nothing renders yet: there is no driver state to wait for.
		apply_pending(s);
	}
	s.has_pending_redraw = true;
}

uint32_t fit_extent(const SurfaceState& s, uint32_t v, bool is_even) {
	const float scale{get_output_scale(s)};
	for(uint32_t c{v}; c < v + 240; ++c) {
		if(is_even && c % 2 != 0)
			continue;
		const float physical{static_cast<float>(c) * scale};
		const float rounded{round(physical)};
		if(abs(physical - rounded) < 1e-3f && (!is_even || static_cast<uint32_t>(rounded) % 2 == 0)) {
			return c;
		}
	}
	return v;
}

// On an axis that fills the screen, `asked` is what the compositor configured and is taken as is.
void apply_size(SurfaceState& s) {
	const uint32_t width{
		s.fills_width ? s.asked_width : fit_extent(s, s.asked_width + 2 * to_logical(s, s.padding_side), true)};
	const uint32_t height{
		s.fills_height ? s.asked_height : fit_extent(s, s.asked_height + to_logical(s, s.padding_below), false)};
	if(width == s.requested_width && height == s.requested_height) {
		return;
	}
	s.requested_width  = width;
	s.requested_height = height;
	stage_size(s, width, height);
}

void preferred_scale(void* data, wp_fractional_scale_v1*, uint32_t scale) {
	SurfaceState& s{*static_cast<SurfaceState*>(data)};
	s.output_scale       = static_cast<float>(scale) / 120.0f;
	s.has_pending_redraw = true;
	if(s.is_configured) {
		// Re-fit to the new scale; force restaging even if the fit is unchanged.
		s.requested_width = s.requested_height = 0;
		apply_size(s);
	}
}

constexpr wp_fractional_scale_v1_listener k_fractional_scale_listener{
	.preferred_scale = preferred_scale,
};

void layer_surface_configure(void* data,
	zwlr_layer_surface_v1*         layer,
	uint32_t                       serial,
	uint32_t                       width,
	uint32_t                       height) {
	SurfaceState& s{*static_cast<SurfaceState*>(data)};
	zwlr_layer_surface_v1_ack_configure(layer, serial);

	if(width != 0 && width != s.configured_width) {
		s.prev_configured_width = s.configured_width;
		s.configured_width      = width;
	}
	if(s.fills_width && width != 0)
		s.asked_width = width;
	if(s.fills_height && height != 0)
		s.asked_height = height;

	if(s.is_configured) {
		const uint32_t effective_width{width != 0 ? width : s.current_width};
		if(effective_width != s.configured_width) {
			s.prev_configured_width = s.configured_width;
			s.configured_width      = effective_width;
		}
		if(s.fills_width || s.fills_height)
			apply_size(s);
		return;
	}

	if(s.asked_width == 0 || s.asked_height == 0) {
		Log::logger(Log::LogLevel::Error, "The compositor gave no size to a surface that fills the screen");
		return;
	}
	s.requested_width       = width != 0 ? width : s.requested_width;
	s.requested_height      = height != 0 ? height : s.requested_height;
	s.configured_width      = s.requested_width;
	s.prev_configured_width = 0;
	s.is_configured         = true;
	stage_size(s, s.requested_width, s.requested_height);
	if(exchange(s.is_resize_deferred, false))
		apply_size(s);
}

void layer_surface_closed(void* data, zwlr_layer_surface_v1*) {
	SurfaceState& s{*static_cast<SurfaceState*>(data)};
	Log::logger(Log::LogLevel::Debug, "Layer surface was closed by compositor");
	s.is_closed = true;
	if(s.closed)
		s.closed(s.user_data);
}

constexpr zwlr_layer_surface_v1_listener k_layer_surface_listener{
	.configure = layer_surface_configure,
	.closed    = layer_surface_closed,
};

constexpr zwlr_layer_shell_v1_layer to_layer(Wayland::Layer layer) {
	switch(layer) {
		case Wayland::Layer::Background:
			return ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND;
		case Wayland::Layer::Bottom:
			return ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM;
		case Wayland::Layer::Top:
			return ZWLR_LAYER_SHELL_V1_LAYER_TOP;
		case Wayland::Layer::Overlay:
			return ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY;
	}
	return ZWLR_LAYER_SHELL_V1_LAYER_TOP;
}

static_assert(to_underlying(Wayland::Anchor::Top) == ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP);
static_assert(to_underlying(Wayland::Anchor::Bottom) == ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM);
static_assert(to_underlying(Wayland::Anchor::Left) == ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
static_assert(to_underlying(Wayland::Anchor::Right) == ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);

constexpr bool has_anchors(Wayland::Anchor anchor, Wayland::Anchor wanted) {
	return (to_underlying(anchor) & to_underlying(wanted)) == to_underlying(wanted);
}

// The region is copied by the request, and the compositor clips it to the surface.
void set_region(wl_surface* surface, void (*set)(wl_surface*, wl_region*), bool is_whole) {
	wl_region* const region{wl_compositor_create_region(compositor.get())};
	if(!region) {
		Log::fatal("Failed to create surface region");
	}
	if(is_whole)
		wl_region_add(region, 0, 0, numeric_limits<int32_t>::max(), numeric_limits<int32_t>::max());
	set(surface, region);
	wl_region_destroy(region);
}

void ensure_window(SurfaceState& s) {
	if(!s.window)
		s.window.reset(GpuSurface::create_window(display.get(), s.surface.get(), s.buffer_width, s.buffer_height));
}

}

namespace Wayland {

void init() {
	display.reset(wl_display_connect(nullptr));
	if(!display) {
		Log::fatal("Failed to connect Wayland");
	}

	registry.reset(wl_display_get_registry(display.get()));

	if(!registry) {
		Log::fatal("Failed to get registry");
	}

	if(wl_registry_add_listener(registry.get(), &k_registry_listener, nullptr) == -1) {
		Log::fatal("Failed to add Wayland registry listener");
	}
	if(wl_display_roundtrip(display.get()) == -1) {
		Log::fatal("Wayland roundtrip failed");
	}

	if(wl_display_roundtrip(display.get()) == -1) {
		Log::fatal("Wayland roundtrip failed");
	}

	if(!compositor) {
		Log::fatal("No compositor found");
	}

	if(!layer_shell) {
		Log::fatal("No layer shell found");
	}

	if(text_input_manager && seat) {
		text_input.reset(zwp_text_input_manager_v3_get_text_input(text_input_manager.get(), seat.get()));
		if(!text_input || zwp_text_input_v3_add_listener(text_input.get(), &k_text_input_listener, nullptr) == -1) {
			Log::logger(Log::LogLevel::Error, "Failed to create text input, input methods disabled");
			text_input.reset();
		}
	}

	wayland_fd = wl_display_get_fd(display.get());
	atexit([] { is_exiting = true; });
}

vector<Output> get_outputs() {
	vector<Output> result{};
	for(const OutputEntry& entry : outputs)
		if(entry.is_announced)
			result.push_back(entry.info);
	return result;
}

void set_output_callbacks(const OutputCallbacks& callbacks) {
	output_callbacks = callbacks;
}

optional<Surface> Surface::create(const SurfaceDesc& desc) {
	if(!display) {
		Log::fatal("Surface::create called before Wayland::init");
	}
	if(!isfinite(desc.scale) || desc.scale <= 0.f) {
		Log::logger(Log::LogLevel::Error, "Invalid surface scale: {}", desc.scale);
		return nullopt;
	}
	if((desc.width == 0 && !has_anchors(desc.anchor, Anchor::Left | Anchor::Right)) ||
		(desc.height == 0 && !has_anchors(desc.anchor, Anchor::Top | Anchor::Bottom))) {
		Log::logger(Log::LogLevel::Error, "A surface without a size must be anchored to both edges of that axis");
		return nullopt;
	}
	wl_output* output{};
	if(desc.output != 0) {
		const auto it{ranges::find(outputs, desc.output, [](const OutputEntry& entry) { return entry.info.id; })};
		if(it == outputs.end()) {
			Log::logger(Log::LogLevel::Error, "No output with id {}", desc.output);
			return nullopt;
		}
		output = it->proxy;
	}

	auto  owner{unique_ptr<SurfaceState, Destroy>{new SurfaceState{}}};
	auto& s{*owner};
	s.next                 = first_surface;
	first_surface          = &s;
	s.pointer_callbacks    = desc.pointer;
	s.keyboard_callbacks   = desc.keyboard;
	s.closed               = desc.closed;
	s.user_data            = desc.user_data;
	s.scale                = desc.scale;
	s.should_draw_hidden   = desc.should_draw_hidden;
	s.should_hold_keyboard = desc.should_hold_keyboard;
	s.fills_width          = desc.width == 0;
	s.fills_height         = desc.height == 0;

	// Hyprland Error
	// see more info in Hyprland Discussion #12878
	// we add 1 pixel to avoid the issue
	// Widen before adding so a configured size of 65535 does not wrap to zero.
	s.asked_width      = s.fills_width ? 0 : to_logical(s, desc.width) + 1;
	s.asked_height     = s.fills_height ? 0 : to_logical(s, desc.height) + 1;
	s.requested_width  = s.asked_width;
	s.requested_height = s.asked_height;

	s.surface.reset(wl_compositor_create_surface(compositor.get()));
	if(!s.surface) {
		Log::fatal("Failed to create surface");
	}

	if(fractional_scale_manager) {
		s.fractional_scale.reset(
			wp_fractional_scale_manager_v1_get_fractional_scale(fractional_scale_manager.get(), s.surface.get()));
		if(!s.fractional_scale) {
			Log::fatal("Failed to create fractional scale object");
		}
		if(wp_fractional_scale_v1_add_listener(s.fractional_scale.get(), &k_fractional_scale_listener, &s) == -1) {
			Log::fatal("Failed to add fractional scale listener");
		}
	}

	if(viewporter) {
		s.viewport.reset(wp_viewporter_get_viewport(viewporter.get(), s.surface.get()));
		if(!s.viewport) {
			Log::fatal("Failed to create viewport");
		}
	}

	if(effect_manager) {
		s.background_effect.reset(
			ext_background_effect_manager_v1_get_background_effect(effect_manager.get(), s.surface.get()));
		if(!s.background_effect) {
			Log::logger(Log::LogLevel::Error, "Failed to create background effect object, blur disabled");
		}
	}

	s.layer_surface.reset(zwlr_layer_shell_v1_get_layer_surface(layer_shell.get(),
		s.surface.get(),
		output,
		to_layer(desc.layer),
		string{desc.layer_namespace}.c_str()));
	if(!s.layer_surface) {
		Log::fatal("Failed to create layer surface");
	}

	zwlr_layer_surface_v1_set_anchor(s.layer_surface.get(), to_underlying(desc.anchor));
	zwlr_layer_surface_v1_set_size(s.layer_surface.get(), s.asked_width, s.asked_height);
	zwlr_layer_surface_v1_set_exclusive_zone(s.layer_surface.get(), desc.exclusive_zone);
	zwlr_layer_surface_v1_set_margin(s.layer_surface.get(),
		desc.margin.top,
		desc.margin.right,
		desc.margin.bottom,
		desc.margin.left);

	if(zwlr_layer_surface_v1_add_listener(s.layer_surface.get(), &k_layer_surface_listener, &s) == -1) {
		Log::fatal("Failed to add layer surface listener");
	}
	if(!desc.accepts_input)
		set_region(s.surface.get(), wl_surface_set_input_region, false);
	if(desc.is_opaque)
		set_region(s.surface.get(), wl_surface_set_opaque_region, true);
	wl_surface_commit(s.surface.get());

	return Surface{std::move(owner)};
}

void Surface::Destroy::operator()(SurfaceState* state) const {
	if(is_exiting)
		return;
	if(pointer_focus == state)
		drop_pointer_focus();
	if(keyboard_focus == state) {
		stop_repeat();
		compose_state.reset();
		keyboard_focus = nullptr;
	}
	if(text_focus == state)
		disable_text_input();
	SurfaceState** link{&first_surface};
	while(*link != state)
		link = &(*link)->next;
	*link = state->next;

	delete state;
	Utils::trim_heap();
}

bool Surface::wait_until_ready() {
	while(!state_->is_configured && !state_->is_closed) {
		if(wl_display_dispatch(display.get()) == -1) {
			Log::fatal("Failed to wait for initial layer surface configure");
		}
	}
	if(state_->is_closed)
		return false;
	ensure_window(*state_);
	return true;
}

void Surface::swap_buffer() {
	flush_blur(*state_);
	flush_interactivity(*state_);
	// Must precede the swap to be part of its commit.
	state_->frame_callback.reset(wl_surface_frame(state_->surface.get()));
	wl_callback_add_listener(state_->frame_callback.get(), &k_frame_listener, state_.get());
	state_->frame_requested = chrono::steady_clock::now();
	if(!GpuSurface::present(*state_->window)) {
		// Nothing was committed, so the callback would never fire; draw again instead.
		state_->frame_callback.reset();
		state_->has_pending_redraw = true;
	} else if(state_->current_width != state_->configured_width) {
		state_->prev_configured_width = state_->configured_width;
		state_->configured_width      = state_->current_width;
	}
}

void Surface::request_resize(uint16_t width, uint16_t height) {
	if((width == 0 && !state_->fills_width) || (height == 0 && !state_->fills_height)) {
		Log::fatal("Surface width and height must be positive");
	}

	// Hyprland Error
	// see more info in Hyprland Discussion #12878
	// we add 1 pixel to avoid the issue
	// Widen before adding so a configured size of 65535 does not wrap to zero.
	if(!state_->fills_width)
		state_->asked_width = to_logical(*state_, width) + 1;
	if(!state_->fills_height)
		state_->asked_height = to_logical(*state_, height) + 1;
	if(state_->is_configured)
		apply_size(*state_);
	else
		state_->is_resize_deferred = true;
}

void Surface::set_padding(uint16_t side, uint16_t below) {
	if(side == state_->padding_side && below == state_->padding_below)
		return;
	state_->padding_side  = side;
	state_->padding_below = below;
	if(state_->is_configured)
		apply_size(*state_);
	else
		state_->is_resize_deferred = true;
}

array<float, 2> Surface::get_size() const {
	return {static_cast<float>(state_->current_width) / state_->scale,
	        static_cast<float>(state_->current_height) / state_->scale};
}

array<uint32_t, 2> Surface::get_buffer_size() const {
	return {state_->buffer_width, state_->buffer_height};
}

float Surface::get_scale() const {
	return get_output_scale(*state_) * state_->scale;
}

GpuSurface::Window* Surface::get_window() const {
	return state_->window.get();
}

void Surface::set_blur(bool is_enabled) {
	if(is_enabled && !has_blur_warned && (!state_->background_effect || !is_blur_capable)) {
		has_blur_warned = true;
		Log::logger(Log::LogLevel::Warning,
			"Compositor does not support blur via ext-background-effect-v1; background blur is disabled");
	}
	state_->is_blur_enabled = is_enabled;
}

void Surface::set_blur_shaped(bool is_shaped) {
	if(exchange(state_->is_blur_shaped, is_shaped) != is_shaped)
		state_->has_pending_redraw = true;
}

void Surface::set_blur_shape(float x, float y, float width, float height, float radius) {
	state_->blur_shape = {
		.x_      = x * state_->scale,
		.y_      = y * state_->scale,
		.width_  = width * state_->scale,
		.height_ = height * state_->scale,
		.radius_ = radius * state_->scale,
	};
}

void Surface::set_keyboard_focusable(bool is_focusable) {
	if(is_focusable == state_->is_keyboard_focusable)
		return;
	if(is_focusable &&
		zwlr_layer_surface_v1_get_version(state_->layer_surface.get()) <
		ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND_SINCE_VERSION) {
		Log::logger(Log::LogLevel::Warning, "Compositor lacks layer-shell v4, keyboard input is unavailable");
		return;
	}
	state_->is_keyboard_focusable     = is_focusable;
	state_->is_grabbing_keyboard      = is_focusable;
	state_->has_interactivity_pending = true;
	state_->has_pending_redraw        = true;
}

void Surface::set_text_caret(float x, float y, float width, float height) {
	const float scale{state_->scale};
	state_->text_caret = {static_cast<int32_t>(floor(x * scale)),
	                      static_cast<int32_t>(floor(y * scale)),
	                      static_cast<int32_t>(ceil(width * scale)),
	                      static_cast<int32_t>(ceil(height * scale))};
	if(text_focus != state_.get() || is_text_stale || state_->text_caret == sent_text_caret)
		return;
	send_text_caret();
	commit_text_input();
}

void handle_events(short revents) {
	if(revents & (POLLERR | POLLHUP | POLLNVAL)) {
		wl_display_cancel_read(display.get());
		Log::fatal("Wayland fd poll error: {}", revents);
	}

	if(revents & POLLIN) {
		if(wl_display_read_events(display.get()) == -1) {
			Log::fatal("wl_display_read_events failed: {}", strerror(errno));
		}
	} else {
		wl_display_cancel_read(display.get());
	}

	if(revents & POLLOUT) {
		if(wl_display_flush(display.get()) == -1 && errno != EAGAIN) {
			Log::fatal("wl_display_flush failed: {}", strerror(errno));
		}
	}

	if(wl_display_dispatch_pending(display.get()) == -1) {
		Log::fatal("wl_display_dispatch_pending failed");
	}
}

short prepare_events() {
	while(wl_display_prepare_read(display.get()) == -1) {
		if(wl_display_dispatch_pending(display.get()) == -1) {
			Log::fatal("wl_display_dispatch_pending failed");
		}
	}
	short events{POLLIN};

	if(wl_display_flush(display.get()) == -1) {
		if(errno == EAGAIN) {
			events |= POLLOUT;
		} else {
			wl_display_cancel_read(display.get());
			Log::fatal("wl_display_flush failed: {}", strerror(errno));
		}
	}

	return events;
}

int get_wayland_fd() {
	return wayland_fd;
}

wl_display* get_display() {
	return display.get();
}

void cancel_events() {
	wl_display_cancel_read(display.get());
}

void shutdown() {
	assert(!first_surface);
	GpuSurface::shutdown();

	for(const OutputEntry& entry : outputs)
		destroy_output(entry.proxy);
	outputs.clear();
}

bool Surface::sync() {
	const bool has_changed{state_->has_pending || !state_->window};
	// Apply in the frame that is about to be drawn: every EGL driver seen so far
	// (Mesa, NVIDIA egl-wayland2) reallocates the color buffer on the first draw
	// after wl_egl_window_resize, and Vulkan acquires at the applied size, so this
	// frame already renders into the new size.
	// Note: eglQuerySurface cannot be used to wait for that, NVIDIA still reports
	// the old size until the first draw.
	apply_pending(*state_);
	if(state_->is_configured && !state_->is_closed)
		ensure_window(*state_);
	return has_changed;
}

bool Surface::is_resize_pending() const {
	return state_->has_pending;
}

bool Surface::is_frame_ready() const {
	if(!state_->is_configured || state_->is_closed)
		return false;
	// Hidden surfaces get no frame callbacks; don't freeze animations.
	constexpr auto k_frame_timeout{chrono::milliseconds{250}};
	return !state_->frame_callback || (state_->should_draw_hidden &&
		chrono::steady_clock::now() - state_->frame_requested > k_frame_timeout);
}

bool Surface::take_redraw() {
	return exchange(state_->has_pending_redraw, false);
}

}
