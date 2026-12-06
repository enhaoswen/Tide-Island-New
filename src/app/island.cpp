#include "app/island.hpp"

#include <algorithm>
#include <cmath>

#include "utils/log.hpp"
#include "utils/struct.hpp"

using namespace std;

namespace {

Island::IslandState island{};

}

namespace Island {
const Island::IslandState& get_island() {
	return island;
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
