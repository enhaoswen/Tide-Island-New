#include "app/API.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string_view>
#include <utility>

#include "app/island.hpp"
#include "app/main_loop.hpp"
#include "app/overview_window.hpp"
#include "app/settings.hpp"
#include "app/state_manager.hpp"
#include "app/views/clock_view.hpp"
#include "app/views/sysinfo.hpp"
#include "backend/timer.hpp"
#include "backend/wayland.hpp"
#include "backend/worker.hpp"
#include "backend/effects/compositor_effects.hpp"
#include "backend/shortcuts/shortcuts.hpp"
#include "backend/sysinfo/sysinfo.hpp"
#include "backend/wminfo/wminfo.hpp"
#include "config/config.hpp"
#include "gpu/driver_memory.hpp"
#include "gpu/gpu_select.hpp"
#include "gpu/gpu_surface.hpp"
#include "graphics/renderer.hpp"
#include "graphics/text.hpp"
#include "music/media.hpp"
#include "music/spotify_bridge.hpp"
#include "scene/render.hpp"
#include "utils/log.hpp"
#include "utils/struct.hpp"

using namespace std;
using namespace chrono;

namespace {

const Island::IslandState* island{};

// Leaving the surface ends a drag, so the surface grows while one runs. Not on press: growing
// shifts the pointer's x, which would count towards the drag threshold.
constexpr uint16_t k_drag_padding_side{320};
constexpr uint16_t k_drag_padding_below{150};

// The configured zone is meant for the unscaled island: it changes by as much as the resting island does.
int32_t get_exclusive_zone(int32_t zone, float scale) {
	if(zone <= 0)
		return zone;
	return max(0, zone + static_cast<int32_t>(lround(static_cast<float>(Island::k_rest_height) * (scale - 1.f))));
}

// A frame that is due waits for the compositor, whose event ends the wait earlier.
nanoseconds to_wait(nanoseconds frame_delay) {
	return frame_delay > 0ns ? frame_delay : 16ms;
}

void sync_drag_padding() {
	const bool is_dragging{StateManager::get_context().is_dragging()};
	Island::get_surface().set_padding(is_dragging ? k_drag_padding_side : 0, is_dragging ? k_drag_padding_below : 0);
}

// Wayland input only feeds the scene's state machine and queues events; callbacks run later
// from Api::run via dispatch_events(), outside Wayland dispatch.
void on_pointer_motion(void*, float x, float y, float center_x) {
	StateManager::get_context().pointer_move(x, y, center_x);
	StateManager::on_pointer_moved(y);
	sync_drag_padding();
}

void on_pointer_button(void*, Wayland::PointerButton button, bool is_pressed) {
	Object::Button b{};
	switch(button) {
		case Wayland::PointerButton::Left:
			b = Object::Button::Left;
			break;
		case Wayland::PointerButton::Right:
			b = Object::Button::Right;
			break;
		case Wayland::PointerButton::Middle:
			b = Object::Button::Middle;
			break;
		case Wayland::PointerButton::Other:
			return;
	}
	StateManager::get_context().pointer_button(b, is_pressed);
	sync_drag_padding();
}

void on_pointer_scroll(void*, float dy) {
	StateManager::get_context().pointer_scroll(dy);
}

void on_pointer_leave(void*) {
	StateManager::get_context().pointer_cancel();
	StateManager::on_pointer_left();
	sync_drag_padding();
}

void on_surface_closed(void*) {
	Log::fatal("The island's surface was closed by the compositor. Exiting...");
}

}

namespace Api {
void init() {
	Config::init();
	Log::logger(Log::LogLevel::Debug, "Config initialized successfully");

	const Config::TideConfig& config{Config::get_config()};
	island = &Island::get_island();

	Settings::init();
	Log::logger(Log::LogLevel::Debug, "Settings initialized successfully");

	const float scale{Settings::get_settings().scale_};
	// With auto-hide the surface touches the screen edge, or the pointer could not reach it there; StateManager
	// keeps the top gap inside the surface instead.
	const bool is_auto_hide{Settings::get_settings().is_auto_hide_};
	Wayland::init();
	auto surface{Wayland::Surface::create({
		.width          = Island::k_rest_width,
		.height         = Island::k_rest_height,
		.exclusive_zone = is_auto_hide ? min<int32_t>(config.zone, 0) : get_exclusive_zone(config.zone, scale),
		.margin         = {.top = is_auto_hide ? 0 : config.anchor_top},
		.scale          = scale,
		.pointer        = {
			.motion_ = on_pointer_motion,
			.button_ = on_pointer_button,
			.scroll_ = on_pointer_scroll,
			.leave_  = on_pointer_leave,
		},
		.keyboard       = {.key = StateManager::handle_key},
		.closed         = on_surface_closed,
	})};
	if(!surface || !surface->wait_until_ready())
		Log::fatal("Failed to create the island's surface");
	Island::set_surface(std::move(*surface));
	Renderer::set_target(&Island::get_surface());
	Log::logger(Log::LogLevel::Debug, "Wayland initialized successfully");

	Text::init();
	Log::logger(Log::LogLevel::Debug, "Text initialized successfully");

	Renderer::init();
	Log::logger(Log::LogLevel::Debug, "Renderer initialized successfully");

	Timer::init();
	Log::logger(Log::LogLevel::Debug, "Timer initialized successfully");

	Media::init();
	SpotifyBridge::init();
	Log::logger(Log::LogLevel::Debug, "Media initialized successfully");

	SysInfo::init();
	Log::logger(Log::LogLevel::Debug, "Sysinfo initialized successfully");

	if(Settings::get_settings().is_blur_)
		CompositorEffects::start(Island::get_surface(), config.color.get_rgba()[3]);

	Log::logger(Log::LogLevel::Debug, "Initialization completed successfully");
}

FontHandle load_font(string_view family, unsigned pixel_size, Text::Weight weight) {
	return Text::load_font(family, pixel_size, weight);
}

void unload_font(FontHandle font) {
	Text::unload_font(font);
}

void release_font_fallbacks() {
	Text::release_fallbacks();
}

const Island::IslandState& get_island() {
	return *island;
}

Timer::EventHandle push_event(microseconds duration, void (*callback)(), float priority) {
	return Timer::push(duration, callback, priority);
}

bool cancel_event(Timer::EventHandle event) {
	return Timer::cancel(event);
}

void clear_status() {
	ClockView::stop();
	StateManager::get_context().clear();
}

void run() {
	auto        last{steady_clock::now()};
	auto&       ctx{StateManager::get_context()};
	auto&       surface{Island::get_surface()};
	const auto& settings{Settings::get_settings()};

	while(island->is_running_) {

		const nanoseconds frame_interval{settings.fps_ == 0 ? 0ns : nanoseconds{1s} / settings.fps_};
		const nanoseconds frame_delay{frame_interval - (steady_clock::now() - last)};

		if(island->should_redraw_ && surface.is_frame_ready() && frame_delay <= 0ns) {
			Island::request_redraw(false);

			const float max_dt_ms{max(33.f, 2.f * duration<float, milli>{frame_interval}.count())};
			const auto  now{steady_clock::now()};
			const float dt_ms{
				min(static_cast<float>(duration_cast<microseconds>(now - last).count()) / 1000.0f, max_dt_ms),
			};
			last = now;

			ctx.update(dt_ms * island->animation_scale_);
			// Animation / layout can move nodes under a still pointer (hover changes). Lay out
			// again if callbacks ran so their changes make it into this frame.
			if(ctx.dispatch_events())
				ctx.layout();
			StateManager::sync_surface();

			Renderer::begin_frame(surface);
			Object::draw(ctx);
			Renderer::end_frame();

			// Opt-in test hook: reclaim NVIDIA compiler pages once the first frame is out.
			static bool has_reclaimed{false};
			if(const char* value{getenv("TIDE_NVIDIA_RECLAIM_COMPILER")};
				!has_reclaimed && value && string_view(value) == "1") {
				has_reclaimed = true;
				DriverMemory::release_idle_compiler_pages();
			}
		}

		OverviewWindow::draw_if_ready(frame_interval);

		const bool is_island_waiting{ctx.is_animating() || island->should_redraw_};
		const bool is_overview_waiting{OverviewWindow::is_frame_wanted()};
		const bool has_timer_run{
			MainLoop::wait(is_island_waiting || is_overview_waiting,
				min(is_island_waiting ? to_wait(frame_interval - (steady_clock::now() - last)) : nanoseconds::max(),
					is_overview_waiting ? to_wait(OverviewWindow::get_frame_delay(frame_interval)) : nanoseconds::max())),
		};
		OverviewWindow::dispatch_events();
		// Pointer input gathered during the wait; callbacks usually change something visible.
		const bool is_handled{ctx.dispatch_events()};
		const bool is_surface_dirty{surface.take_redraw()};
		Island::request_redraw(is_island_waiting || has_timer_run || is_surface_dirty || is_handled ||
			island->should_redraw_);
	}
}

void shutdown() {
	OverviewWindow::shutdown();
	SysInfoView::shutdown();
	ClockView::shutdown();
	StateManager::stop();
	SpotifyBridge::shutdown();
	Media::shutdown();
	SysInfo::shutdown();
	WmInfo::shutdown();
	Worker::stop();
	Shortcuts::stop();
	CompositorEffects::stop();
	Timer::shutdown();
	Text::shutdown();
	Renderer::set_target(nullptr);
	Renderer::shutdown();
	Island::destroy_surface();
	Wayland::shutdown();
}

void select_backend(char** argv) {
	GpuSelect::exec_preferred(GpuSurface::get_backend(), argv);
}

void select_for_wayland() {
	GpuSurface::select_driver();
}

}
