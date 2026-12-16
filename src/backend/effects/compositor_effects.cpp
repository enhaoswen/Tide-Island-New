#include "backend/effects/compositor_effects.hpp"

#include <algorithm>

#include "backend/effects/backend.hpp"
#include "backend/wayland.hpp"
#include "backend/wminfo/detect.hpp"
#include "utils/log.hpp"

using namespace std;
using CompositorEffects::Detail::Backend;
using CompositorEffects::Detail::Event;

namespace {

const Backend* backend{};
float          threshold{};

const Backend* find_backend() {
	switch(WmInfo::detect_compositor().compositor) {
		case WmInfo::Compositor::Hyprland: return &CompositorEffects::Detail::hyprland_backend();
		default: return nullptr;
	}
}

void apply() {
	const bool is_shaped{backend->apply_(threshold)};
	Wayland::set_blur_shaped(is_shaped);
	Log::logger(Log::LogLevel::Debug, "Compositor effects: alpha-shaped blur {}", is_shaped ? "on" : "off");
}

}

namespace CompositorEffects {

void start(float tint_alpha) {
	if(backend)
		return;
	const Backend* found{find_backend()};
	if(!found || !found->start_())
		return;
	backend = found;
	// Halfway into the antialiased edge, where the drawn shape's own coverage crosses one half.
	threshold = clamp(tint_alpha, 0.f, 1.f) * .5f;
	apply();
}

void stop() {
	if(!backend)
		return;
	backend->stop_();
	backend = nullptr;
	Wayland::set_blur_shaped(false);
}

int get_fd() {
	return backend ? backend->get_fd_() : -1;
}

void process() {
	if(!backend)
		return;
	switch(backend->process_()) {
		case Event::None: break;
		case Event::Reapply: apply(); break;
		case Event::Closed: stop(); break;
	}
}

}
