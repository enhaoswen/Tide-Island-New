// Tide Island Wayland backend

//
// This translation unit owns the native Wayland and layer-shell state; the
// graphics-API surface lives in GpuSurface.
//

#include "backend/wayland.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include <linux/input-event-codes.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <unistd.h>
#include <wayland-client-core.h>
#include <wayland-client-protocol.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "backend/timer.hpp"
#include "ext-background-effect-v1-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "gpu/gpu_surface.hpp"
#include "utils/log.hpp"
#include "viewporter-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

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
unique_ptr<wl_surface, DeleteWayland<wl_surface_destroy> > surface{nullptr};
unique_ptr<wp_fractional_scale_v1, DeleteWayland<wp_fractional_scale_v1_destroy> > fractional_scale{nullptr};
unique_ptr<wp_viewport, DeleteWayland<wp_viewport_destroy> > viewport{nullptr};
unique_ptr<zwlr_layer_surface_v1, DeleteWayland<zwlr_layer_surface_v1_destroy> > layer_surface{nullptr};
unique_ptr<wl_seat, DeleteWayland<wl_seat_release> > seat{nullptr};
unique_ptr<wl_pointer, DeleteWayland<wl_pointer_release> > pointer{nullptr};
unique_ptr<wl_keyboard, DeleteWayland<wl_keyboard_release> > keyboard{nullptr};
// Declared context → keymap → state so static destruction releases them in reverse.
unique_ptr<xkb_context, DeleteWayland<xkb_context_unref> > xkb_ctx{nullptr};
unique_ptr<xkb_keymap, DeleteWayland<xkb_keymap_unref> > xkb_map{nullptr};
unique_ptr<xkb_state, DeleteWayland<xkb_state_unref> > xkb_kb_state{nullptr};
unique_ptr<ext_background_effect_manager_v1, DeleteWayland<ext_background_effect_manager_v1_destroy> > effect_manager{
	nullptr};
unique_ptr<ext_background_effect_surface_v1, DeleteWayland<ext_background_effect_surface_v1_destroy> > background_effect
{
	nullptr};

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
bool     is_surface_configured{false};
float    surface_scale{1.0f};
float    island_scale{1.0f}; // logical pixels per island unit

float pointer_x{};
float pointer_y{};
float pointer_center_x{};
float last_rel_x{};
bool  is_pointer_inside{};
bool  is_pointer_motion_pending{};
float pending_scroll{};
bool  has_pointer_frames{}; // wl_pointer >= v5 groups events with wl_pointer.frame
bool  has_pending_redraw{false};

wl_callback*                          frame_callback{};
std::chrono::steady_clock::time_point frame_requested{};

uint32_t to_logical(uint32_t extent) {
	// The tolerance keeps float error, as in 140 * 1.1f, from adding a pixel.
	return static_cast<uint32_t>(ceil(static_cast<float>(extent) * island_scale - 1e-3f));
}

void frame_done(void*, wl_callback* callback, uint32_t) {
	wl_callback_destroy(callback);
	if(callback == frame_callback)
		frame_callback = nullptr;
}

constexpr wl_callback_listener k_frame_listener{.done = frame_done};

int wayland_fd{-1};

Wayland::PointerCallbacks pointer_callbacks{};

Wayland::KeyboardCallbacks keyboard_callbacks{};
bool                       is_keyboard_focused{};
bool                       is_keyboard_focusable{};
bool                       has_interactivity_pending{};
// ON_DEMAND only gets focus on hover or click, so focus is taken with EXCLUSIVE and
// handed back to ON_DEMAND once it arrives; other windows can take it again from there.
bool                       is_grabbing_keyboard{};
int32_t                    repeat_rate{};  // keys per second; 0 disables repeat
int32_t                    repeat_delay{}; // ms
uint32_t                   repeat_key{};   // XKB keycode
Timer::EventHandle         repeat_timer{};

struct BlurShape {
	float x_{}, y_{}, width_{}, height_{}, radius_{};
};

bool                       is_blur_capable{false};
bool                       is_blur_enabled{false};
bool                       has_blur_warned{false};
bool                       is_blur_shaped{false};
BlurShape                  blur_shape{};
vector<array<int32_t, 4> > blur_sent{};
vector<array<int32_t, 4> > blur_scratch{};

void effect_capabilities(void*, ext_background_effect_manager_v1*, uint32_t flags) {
	const bool is_capable{(flags & EXT_BACKGROUND_EFFECT_MANAGER_V1_CAPABILITY_BLUR) != 0};
	if(is_capable != is_blur_capable) {
		is_blur_capable = is_capable;
		blur_sent.clear();
		has_pending_redraw = true;
	}
	Log::logger(Log::LogLevel::Debug, "Background effect capabilities: 0x{:x}", flags);
}

constexpr ext_background_effect_manager_v1_listener k_effect_manager_listener{
	.capabilities = effect_capabilities,
};

void build_blur_rects(const BlurShape& shape, vector<array<int32_t, 4> >& out) {
	out.clear();
	if(!(shape.width_ > 0.f) || !(shape.height_ > 0.f))
		return;
	if(is_blur_shaped) {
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

void flush_blur() {
	if(!background_effect || !is_blur_capable)
		return;

	if(is_blur_enabled)
		build_blur_rects(blur_shape, blur_scratch);
	else
		blur_scratch.clear();

	if(blur_scratch == blur_sent)
		return;

	if(blur_scratch.empty()) {
		ext_background_effect_surface_v1_set_blur_region(background_effect.get(), nullptr);
	} else {
		wl_region* region{wl_compositor_create_region(compositor.get())};
		if(!region) {
			Log::logger(Log::LogLevel::Error, "Failed to create blur region");
			return;
		}
		for(const auto& [x, y, w, h] : blur_scratch)
			wl_region_add(region, x, y, w, h);
		ext_background_effect_surface_v1_set_blur_region(background_effect.get(), region);
		wl_region_destroy(region);
	}
	blur_sent.swap(blur_scratch);
}

void flush_pointer_motion() {
	if(exchange(is_pointer_motion_pending, false) && pointer_callbacks.motion_) {
		pointer_callbacks.motion_(pointer_x / island_scale, pointer_y / island_scale, pointer_center_x / island_scale);
	}
}

void flush_pointer_scroll() {
	if(const float dy{exchange(pending_scroll, 0.f)}; dy != 0.f && pointer_callbacks.scroll_)
		pointer_callbacks.scroll_(dy / island_scale);
}

void queue_pointer_motion(wl_fixed_t surface_x, wl_fixed_t surface_y) {
	pointer_x = static_cast<float>(wl_fixed_to_double(surface_x));
	pointer_y = static_cast<float>(wl_fixed_to_double(surface_y));

	// An in-flight motion event may still use the pre-configure surface width.
	float center_x{static_cast<float>(configured_width) * .5f};
	if(prev_configured_width != 0) {
		const float old_center{static_cast<float>(prev_configured_width) * .5f};
		if(abs((pointer_x - old_center) - last_rel_x) < abs((pointer_x - center_x) - last_rel_x)) {
			center_x = old_center;
		} else {
			prev_configured_width = 0;
		}
	}
	pointer_center_x          = center_x;
	last_rel_x                = pointer_x - center_x;
	is_pointer_motion_pending = true;
	if(!has_pointer_frames) {
		flush_pointer_motion();
	}
}

void release_pointer_focus() {
	if(!exchange(is_pointer_inside, false)) {
		return;
	}
	prev_configured_width     = 0;
	is_pointer_motion_pending = false;
	pending_scroll            = 0.f;
	if(pointer_callbacks.leave_) {
		pointer_callbacks.leave_();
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
	if(entered_surface != surface.get()) {
		return;
	}

	is_pointer_inside     = true;
	prev_configured_width = 0;
	queue_pointer_motion(surface_x, surface_y);
}

void pointer_leave(void*, wl_pointer*, uint32_t, wl_surface* left_surface) {
	if(left_surface == surface.get()) {
		release_pointer_focus();
	}
}

void pointer_motion(void*, wl_pointer*, uint32_t, wl_fixed_t surface_x, wl_fixed_t surface_y) {
	if(is_pointer_inside) {
		queue_pointer_motion(surface_x, surface_y);
	}
}

void pointer_button(void*, wl_pointer*, uint32_t, uint32_t, uint32_t button, uint32_t state) {
	if(!is_pointer_inside) {
		return;
	}

	// The press must be hit-tested at the position it happened at.
	flush_pointer_motion();

	if(pointer_callbacks.button_) {
		pointer_callbacks.button_(to_pointer_button(button), state == WL_POINTER_BUTTON_STATE_PRESSED);
	}
}

void pointer_axis(void*, wl_pointer*, uint32_t, uint32_t axis, wl_fixed_t value) {
	if(!is_pointer_inside || axis != WL_POINTER_AXIS_VERTICAL_SCROLL)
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

void emit_key(uint32_t code, bool is_repeat) {
	if(!keyboard_callbacks.key)
		return;
	array<char, 64> utf8{};
	const int       length{xkb_state_key_get_utf8(xkb_kb_state.get(), code, utf8.data(), utf8.size())};
	string_view     text{utf8.data(), static_cast<size_t>(clamp(length, 0, static_cast<int>(utf8.size()) - 1))};
	// Enter, Backspace, Escape, Ctrl+letter etc. come out as C0 controls; consumers match their keysym instead.
	if(text.size() == 1 && (static_cast<unsigned char>(text[0]) < 0x20 || text[0] == 0x7f))
		text = {};
	keyboard_callbacks.key({
		.keysym    = xkb_state_key_get_one_sym(xkb_kb_state.get(), code),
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
	if(!is_keyboard_focused || !xkb_kb_state || repeat_key == 0 || repeat_rate <= 0)
		return;
	repeat_timer = Timer::push(chrono::microseconds{1'000'000 / repeat_rate}, on_repeat, 0.f);
	emit_key(repeat_key, true);
}

void release_keyboard_focus() {
	stop_repeat();
	if(exchange(is_keyboard_focused, false) && keyboard_callbacks.leave)
		keyboard_callbacks.leave();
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
	if(entered_surface != surface.get())
		return;
	is_keyboard_focused = true;
	if(exchange(is_grabbing_keyboard, false)) {
		has_interactivity_pending = true;
		has_pending_redraw        = true;
	}
}

void keyboard_leave(void*, wl_keyboard*, uint32_t, wl_surface* left_surface) {
	if(left_surface == surface.get())
		release_keyboard_focus();
}

void keyboard_key(void*, wl_keyboard*, uint32_t, uint32_t, uint32_t key, uint32_t state) {
	if(!is_keyboard_focused || !xkb_kb_state)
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

void flush_interactivity() {
	if(!exchange(has_interactivity_pending, false) || !layer_surface)
		return;
	auto mode{ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE};
	if(is_keyboard_focusable) {
		mode = is_grabbing_keyboard
			? ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE
			: ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND;
	}
	zwlr_layer_surface_v1_set_keyboard_interactivity(layer_surface.get(), mode);
}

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
	} else if(interface_name == wl_seat_interface.name) {
		seat.reset(static_cast<wl_seat*>(wl_registry_bind(registry, name, &wl_seat_interface, min(version, 7u))));

		if(!seat) {
			Log::fatal("Failed to bind Wayland seat");
		}

		if(wl_seat_add_listener(seat.get(), &k_seat_listener, nullptr) == -1) {
			Log::fatal("Failed to add Wayland seat listener");
		}
	}
}

void registry_remove(void*, wl_registry*, uint32_t id) {
	Log::logger(Log::LogLevel::Error, "Wayland global resource removed (id: {})", id);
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
// So the GPU surface is told right away, and the logical size, viewport and
// layer size are switched together (in Wayland::sync_surface) right before the
// next frame is drawn, so all of them land in the same commit as that buffer.
uint32_t pending_width{};
uint32_t pending_height{};
uint32_t pending_buffer_width{};
uint32_t pending_buffer_height{};
bool     has_pending{false};

void apply_pending() {
	if(!has_pending) {
		return;
	}
	if(layer_surface && (pending_width != current_width || pending_height != current_height)) {
		zwlr_layer_surface_v1_set_size(layer_surface.get(), pending_width, pending_height);
	}
	if(viewport) {
		wl_surface_set_buffer_scale(surface.get(), 1);
		wp_viewport_set_destination(viewport.get(), static_cast<int>(pending_width), static_cast<int>(pending_height));
	}
	current_width  = pending_width;
	current_height = pending_height;

	if(!GpuSurface::is_created())
		configured_width = current_width;

	buffer_width       = pending_buffer_width;
	buffer_height      = pending_buffer_height;
	has_pending        = false;
	has_pending_redraw = true;
	Log::logger(Log::LogLevel::Debug, "Surface scale: {:.3f}", surface_scale);
	Log::logger(Log::LogLevel::Debug, "GPU buffer: {}*{}", buffer_width, buffer_height);
}

void stage_size(uint32_t width, uint32_t height) {
	if(width == 0 || height == 0 || width > static_cast<uint32_t>(numeric_limits<int32_t>::max()) ||
		height > static_cast<uint32_t>(numeric_limits<int32_t>::max())) {
		Log::fatal("Invalid logical surface size: {}*{}", width, height);
	}
	// A viewport maps the pixel buffer back to the logical surface size.
	const float scale{viewport && fractional_scale ? surface_scale : 1.0f};
	const float buf_w{round(static_cast<float>(width) * scale)};
	const float buf_h{round(static_cast<float>(height) * scale)};
	if(buf_w < 1 || buf_h < 1 || buf_w >= static_cast<float>(numeric_limits<int>::max()) ||
		buf_h >= static_cast<float>(numeric_limits<int>::max())) {
		Log::fatal("Invalid GPU buffer size: {}*{}", buf_w, buf_h);
	}
	pending_width         = width;
	pending_height        = height;
	pending_buffer_width  = static_cast<uint32_t>(buf_w);
	pending_buffer_height = static_cast<uint32_t>(buf_h);
	has_pending           = true;

	if(GpuSurface::is_created()) {
		GpuSurface::resize(pending_buffer_width, pending_buffer_height);
	} else {
		// Nothing renders yet: there is no driver state to wait for.
		apply_pending();
	}
	has_pending_redraw = true;
}

// The size the surface is heading to: staged if a change is in flight.
array<uint32_t, 2> get_target_size() {
	return has_pending ? array{pending_width, pending_height} : array{current_width, current_height};
}

uint32_t fit_extent(uint32_t v, bool is_even) {
	const float scale{viewport && fractional_scale ? surface_scale : 1.0f};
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

void apply_size() {
	const uint32_t width{fit_extent(asked_width + 2 * to_logical(padding_side), true)};
	const uint32_t height{fit_extent(asked_height + to_logical(padding_below), false)};
	if(width == requested_width && height == requested_height) {
		return;
	}
	requested_width  = width;
	requested_height = height;
	stage_size(width, height);
}

void preferred_scale(void*, wp_fractional_scale_v1*, uint32_t scale) {
	surface_scale      = static_cast<float>(scale) / 120.0f;
	has_pending_redraw = true;
	if(is_surface_configured) {
		if(asked_width != 0 && asked_height != 0) {
			// Re-fit to the new scale; force restaging even if the fit is unchanged.
			requested_width = requested_height = 0;
			apply_size();
		} else {
			const auto [width, height] = get_target_size();
			stage_size(width, height);
		}
	}
}

constexpr wp_fractional_scale_v1_listener k_fractional_scale_listener{
	.preferred_scale = preferred_scale,
};

void layer_surface_configure(void*, zwlr_layer_surface_v1* layer, uint32_t serial, uint32_t width, uint32_t height) {
	zwlr_layer_surface_v1_ack_configure(layer, serial);

	if(width != 0 && width != configured_width) {
		prev_configured_width = configured_width;
		configured_width      = width;
	}

	if(is_surface_configured) {
		const uint32_t effective_width{width != 0 ? width : current_width};
		if(effective_width != configured_width) {
			prev_configured_width = configured_width;
			configured_width      = effective_width;
		}
		return;
	}

	current_width         = width != 0 ? width : requested_width;
	current_height        = height != 0 ? height : requested_height;
	configured_width      = current_width;
	prev_configured_width = 0;
	is_surface_configured = true;
	stage_size(current_width, current_height);
}

void layer_surface_closed(void*, zwlr_layer_surface_v1*) {
	Log::fatal("Layer surface was closed by compositor. Exiting...");
}

constexpr zwlr_layer_surface_v1_listener k_layer_surface_listener{
	.configure = layer_surface_configure,
	.closed    = layer_surface_closed,
};

}

namespace Wayland {

void init(uint16_t island_width,
	uint16_t       island_height,
	int32_t        exclusive_zone,
	int32_t        margin_top,
	float          arg_island_scale) {
	if(island_width == 0 || island_height == 0) {
		Log::fatal("Invalid island size: {}*{}", island_width, island_height);
	}
	if(!isfinite(arg_island_scale) || arg_island_scale <= 0.f) {
		Log::fatal("Invalid island scale: {}", arg_island_scale);
	}
	island_scale = arg_island_scale;

	// Hyprland Error
	// see more info in Hyprland Discussion #12878
	// we add 1 pixel to avoid the issue
	// Widen before adding so a configured size of 65535 does not wrap to zero.
	const uint32_t width{to_logical(island_width) + 1};
	const uint32_t height{to_logical(island_height) + 1};

	requested_width       = width;
	requested_height      = height;
	asked_width           = width;
	asked_height          = height;
	is_surface_configured = false;

	// 1. Establish Wayland Connection & Registry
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

	// 2. Setup Wayland Surface & Layer Shell
	surface.reset(wl_compositor_create_surface(compositor.get()));

	if(!surface) {
		Log::fatal("Failed to create surface");
	}

	if(fractional_scale_manager) {
		fractional_scale.reset(
			wp_fractional_scale_manager_v1_get_fractional_scale(fractional_scale_manager.get(), surface.get()));
		if(!fractional_scale) {
			Log::fatal("Failed to create fractional scale object");
		}
		if(wp_fractional_scale_v1_add_listener(fractional_scale.get(), &k_fractional_scale_listener, nullptr) == -1) {
			Log::fatal("Failed to add fractional scale listener");
		}
	}

	if(viewporter) {
		viewport.reset(wp_viewporter_get_viewport(viewporter.get(), surface.get()));
		if(!viewport) {
			Log::fatal("Failed to create viewport");
		}
	}

	if(effect_manager) {
		background_effect.reset(
			ext_background_effect_manager_v1_get_background_effect(effect_manager.get(), surface.get()));
		if(!background_effect) {
			Log::logger(Log::LogLevel::Error, "Failed to create background effect object, blur disabled");
		}
	}

	layer_surface.reset(zwlr_layer_shell_v1_get_layer_surface(layer_shell.get(),
		surface.get(),
		nullptr,
		ZWLR_LAYER_SHELL_V1_LAYER_TOP,
		k_layer_namespace.data()));

	if(!layer_surface) {
		Log::fatal("Failed to create layer surface");
	}

	zwlr_layer_surface_v1_set_anchor(layer_surface.get(), ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP);
	zwlr_layer_surface_v1_set_size(layer_surface.get(), width, height);
	zwlr_layer_surface_v1_set_exclusive_zone(layer_surface.get(), exclusive_zone);
	zwlr_layer_surface_v1_set_margin(layer_surface.get(), margin_top, 0, 0, 0);

	if(zwlr_layer_surface_v1_add_listener(layer_surface.get(), &k_layer_surface_listener, nullptr) == -1) {
		Log::fatal("Failed to add layer surface listener");
	}
	wl_surface_commit(surface.get());

	if(wl_display_roundtrip(display.get()) == -1) {
		Log::fatal("Wayland roundtrip failed");
	}

	// clangd says infinity loop, but actually not.
	while(!is_surface_configured) {
		if(wl_display_dispatch(display.get()) == -1) {
			Log::fatal("Failed to wait for initial layer surface configure");
		}
	}

	// 3. Create the GPU surface
	GpuSurface::init(display.get(), surface.get(), buffer_width, buffer_height);

	wayland_fd = wl_display_get_fd(display.get());
}

void swap_buffer() {
	flush_blur();
	flush_interactivity();
	// Must precede the swap to be part of its commit.
	if(frame_callback)
		wl_callback_destroy(frame_callback);
	frame_callback = wl_surface_frame(surface.get());
	wl_callback_add_listener(frame_callback, &k_frame_listener, nullptr);
	frame_requested = chrono::steady_clock::now();
	if(!GpuSurface::present()) {
		// Nothing was committed, so the callback would never fire; draw again instead.
		wl_callback_destroy(frame_callback);
		frame_callback     = nullptr;
		has_pending_redraw = true;
	} else if(current_width != configured_width) {
		prev_configured_width = configured_width;
		configured_width      = current_width;
	}
}

void request_resize(uint16_t width, uint16_t height) {
	if(!layer_surface) {
		Log::fatal("request_resize called before layer_surface creation");
	}

	if(width == 0 || height == 0) {
		Log::fatal("Island width and height must be positive");
	}

	if(!GpuSurface::is_created()) {
		Log::fatal("GPU surface is not initialized");
	}

	// Hyprland Error
	// see more info in Hyprland Discussion #12878
	// we add 1 pixel to avoid the issue
	// Widen before adding so a configured size of 65535 does not wrap to zero.

	// plus another 1 for the sake of safety
	asked_width  = to_logical(width) + 1;
	asked_height = to_logical(height) + 1;
	apply_size();
}

void set_surface_padding(uint16_t side, uint16_t below) {
	if(side == padding_side && below == padding_below)
		return;
	padding_side  = side;
	padding_below = below;
	if(is_surface_configured && GpuSurface::is_created())
		apply_size();
}

array<float, 2> get_surface_size() {
	return {static_cast<float>(current_width) / island_scale, static_cast<float>(current_height) / island_scale};
}

array<uint32_t, 2> get_buffer_size() {
	return {buffer_width, buffer_height};
}

float get_scale() {
	return (viewport && fractional_scale ? surface_scale : 1.0f) * island_scale;
}

void apply_config(uint16_t width, uint16_t height, int32_t exclusive_zone, int32_t margin_top) {
	if(width == 0 || height == 0) {
		Log::fatal("Island width and height must be positive");
	}
	requested_width  = to_logical(width);
	requested_height = to_logical(height);

	zwlr_layer_surface_v1_set_exclusive_zone(layer_surface.get(), exclusive_zone);

	zwlr_layer_surface_v1_set_margin(layer_surface.get(), margin_top, 0, 0, 0);

	// The layer size is set together with the buffer once the driver catches up.
	stage_size(requested_width, requested_height);

	Log::logger(Log::LogLevel::Debug, "Applyed config: {}*{}", width, height);
}

void set_blur(bool is_enabled) {
	if(is_enabled && !has_blur_warned && (!background_effect || !is_blur_capable)) {
		has_blur_warned = true;
		Log::logger(Log::LogLevel::Warning,
			"Compositor does not support blur via ext-background-effect-v1; background blur is disabled");
	}
	is_blur_enabled = is_enabled;
}

void set_blur_shaped(bool is_shaped) {
	if(exchange(is_blur_shaped, is_shaped) != is_shaped)
		has_pending_redraw = true;
}

void set_blur_shape(float x, float y, float width, float height, float radius) {
	blur_shape = {
		.x_      = x * island_scale,
		.y_      = y * island_scale,
		.width_  = width * island_scale,
		.height_ = height * island_scale,
		.radius_ = radius * island_scale,
	};
}

void set_pointer_callbacks(const PointerCallbacks& callbacks) {
	pointer_callbacks = callbacks;
}

void set_keyboard_callbacks(const KeyboardCallbacks& callbacks) {
	keyboard_callbacks = callbacks;
}

void set_keyboard_focusable(bool is_focusable) {
	if(is_focusable == is_keyboard_focusable)
		return;
	if(is_focusable && layer_surface &&
		zwlr_layer_surface_v1_get_version(layer_surface.get()) <
		ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND_SINCE_VERSION) {
		Log::logger(Log::LogLevel::Warning, "Compositor lacks layer-shell v4, keyboard input is unavailable");
		return;
	}
	is_keyboard_focusable     = is_focusable;
	is_grabbing_keyboard      = is_focusable;
	has_interactivity_pending = true;
	has_pending_redraw        = true;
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
	if(!display) {
		return;
	}

	if(frame_callback) {
		wl_callback_destroy(frame_callback);
		frame_callback = nullptr;
	}

	GpuSurface::shutdown();
}

bool sync_surface() {
	if(!has_pending) {
		return false;
	}
	// Apply in the frame that is about to be drawn: every EGL driver seen so far
	// (Mesa, NVIDIA egl-wayland2) reallocates the color buffer on the first draw
	// after wl_egl_window_resize, and Vulkan acquires at the applied size, so this
	// frame already renders into the new size.
	// Note: eglQuerySurface cannot be used to wait for that, NVIDIA still reports
	// the old size until the first draw.
	apply_pending();
	return true;
}

bool is_resize_pending() {
	return has_pending;
}

bool is_frame_ready() {
	// Hidden surfaces get no frame callbacks; don't freeze animations.
	constexpr auto k_frame_timeout{chrono::milliseconds{250}};
	return !frame_callback || chrono::steady_clock::now() - frame_requested > k_frame_timeout;
}

bool get_wayland_redraw() {
	return exchange(has_pending_redraw, false);
}

}
