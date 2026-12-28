#include "app/island/island.hpp"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <optional>
#include <utility>

#include "backend/wayland.hpp"
#include "utils/log.hpp"
#include "utils/struct.hpp"

using namespace std;

namespace {

Island::IslandState        island{};
optional<Wayland::Surface> surface{};

}

namespace Island {
const Island::IslandState& get_island() {
	return island;
}

Wayland::Surface& get_surface() {
	assert(surface);
	return *surface;
}

void set_surface(Wayland::Surface arg_surface) {
	surface = std::move(arg_surface);
}

void destroy_surface() {
	surface.reset();
}

void set_priority(float priority) {
	if(!isfinite(priority)) {
		Log::logger(Log::LogLevel::Error, "Priority must be finite, value={}", priority);
		return;
	}
	island.current_priority_ = priority;
}

void request_redraw(bool should_redraw) {
	island.should_redraw_ = should_redraw;
}

void set_animation_scale(float scale) {
	if(!isfinite(scale) || scale <= 0) {
		Log::logger(Log::LogLevel::Error, "Animation scale must be finite and positive, value={}", scale);
		return;
	}

#if defined(_DEBUG) || !defined(NDEBUG)
	island.animation_scale_ = scale;
#endif
}

StateType get_state() {
	return island.state_;
}

void set_state(StateType state) {
	island.state_ = state;
}

}
