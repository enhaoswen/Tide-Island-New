#include "backend/wminfo/wminfo.hpp"

#include <array>

#include "backend/wminfo/detect.hpp"
#include "backend/wminfo/hyprland.hpp"
#include "backend/wminfo/niri.hpp"
#include "utils/log.hpp"

using namespace std;

namespace WmInfo {

namespace {

enum class Backend : uint8_t {
	Hyprland,
	Niri,
	None,
};

Backend backend{Backend::None};
void (*listener)(Update){};

void apply_listener() {
	switch(backend) {
		case Backend::Hyprland:
			Hyprland::set_listener(listener);
			break;
		case Backend::Niri:
			Niri::set_listener(listener);
			break;
		case Backend::None:
			break;
	}
}

// Workspaces 1 to k_workspace_count with is_present false, the state every backend reports when stopped.
constexpr auto absent_workspaces() {
	array<Workspace, k_workspace_count> out{};
	for(int32_t i{}; i < k_workspace_count; ++i)
		out[static_cast<size_t>(i)].id = i + 1;
	return out;
}

constexpr auto k_absent_workspaces{absent_workspaces()};

bool try_start(Backend b) {
	bool is_started{};
	switch(b) {
		case Backend::Hyprland:
			is_started = Hyprland::start();
			break;
		case Backend::Niri:
			is_started = Niri::start();
			break;
		case Backend::None:
			break;
	}
	if(is_started) {
		backend = b;
		apply_listener();
	}
	return is_started;
}

}

void start() {
	switch(backend) {
		case Backend::Hyprland:
			Hyprland::start();
			return;
		case Backend::Niri:
			Niri::start();
			return;
		case Backend::None:
			break;
	}

	const Detection detection{detect_compositor()};
	Log::logger(Log::LogLevel::Debug,
		"WmInfo: detected compositor {} by {}",
		get_name(detection.compositor),
		get_name(detection.source));

	// Add new backends here. An unknown compositor tries every backend; the first one that answers wins.
	switch(detection.compositor) {
		case Compositor::Hyprland:
			if(try_start(Backend::Hyprland))
				return;
			break;
		case Compositor::Niri:
			if(try_start(Backend::Niri))
				return;
			break;
		case Compositor::Unknown:
			if(try_start(Backend::Hyprland) || try_start(Backend::Niri))
				return;
			break;
		default:
			Log::logger(Log::LogLevel::Error,
				"WmInfo: compositor {} is not supported yet",
				get_name(detection.compositor));
			return;
	}
	Log::logger(Log::LogLevel::Error, "WmInfo: no supported window manager found");
}

void stop() {
	switch(backend) {
		case Backend::Hyprland:
			Hyprland::stop();
			break;
		case Backend::Niri:
			Niri::stop();
			break;
		case Backend::None:
			break;
	}
	backend = Backend::None;
}

bool is_active() {
	switch(backend) {
		case Backend::Hyprland:
			return Hyprland::is_active();
		case Backend::Niri:
			return Niri::is_active();
		case Backend::None:
			break;
	}
	return false;
}

int get_fd() {
	switch(backend) {
		case Backend::Hyprland:
			return Hyprland::get_fd();
		case Backend::Niri:
			return Niri::get_fd();
		case Backend::None:
			break;
	}
	return -1;
}

void process() {
	switch(backend) {
		case Backend::Hyprland:
			Hyprland::process();
			break;
		case Backend::Niri:
			Niri::process();
			break;
		case Backend::None:
			break;
	}
}

void set_listener(void (*l)(Update)) {
	listener = l;
	apply_listener();
}

span<const Monitor> get_monitors() {
	switch(backend) {
		case Backend::Hyprland:
			return Hyprland::get_monitors();
		case Backend::Niri:
			return Niri::get_monitors();
		case Backend::None:
			break;
	}
	return {};
}

const array<Workspace, k_workspace_count>& get_workspaces() {
	switch(backend) {
		case Backend::Hyprland:
			return Hyprland::get_workspaces();
		case Backend::Niri:
			return Niri::get_workspaces();
		case Backend::None:
			break;
	}
	return k_absent_workspaces;
}

int32_t get_active_workspace() {
	switch(backend) {
		case Backend::Hyprland:
			return Hyprland::get_active_workspace();
		case Backend::Niri:
			return Niri::get_active_workspace();
		case Backend::None:
			break;
	}
	return 0;
}

namespace Windows {

void start(const Options& options) {
	switch(backend) {
		case Backend::Hyprland:
			Hyprland::Windows::start(options);
			return;
		case Backend::Niri:
			Log::logger(Log::LogLevel::Error, "WmInfo: window tracking is not supported on niri");
			return;
		case Backend::None:
			break;
	}

	Log::logger(Log::LogLevel::Error, "WmInfo: no window manager is active; call WmInfo::start() first");
}

void stop() {
	switch(backend) {
		case Backend::Hyprland:
			Hyprland::Windows::stop();
			break;
		case Backend::Niri:
		case Backend::None:
			break;
	}
}

bool is_active() {
	switch(backend) {
		case Backend::Hyprland:
			return Hyprland::Windows::is_active();
		case Backend::Niri:
		case Backend::None:
			break;
	}
	return false;
}

span<const Window> get_windows() {
	switch(backend) {
		case Backend::Hyprland:
			return Hyprland::Windows::get_windows();
		case Backend::Niri:
		case Backend::None:
			break;
	}
	return {};
}

bool watch(uint64_t address) {
	switch(backend) {
		case Backend::Hyprland:
			return Hyprland::Windows::watch(address);
		case Backend::Niri:
		case Backend::None:
			break;
	}
	return false;
}

void unwatch(uint64_t address) {
	switch(backend) {
		case Backend::Hyprland:
			Hyprland::Windows::unwatch(address);
			break;
		case Backend::Niri:
		case Backend::None:
			break;
	}
}

void unwatch_all() {
	switch(backend) {
		case Backend::Hyprland:
			Hyprland::Windows::unwatch_all();
			break;
		case Backend::Niri:
		case Backend::None:
			break;
	}
}

const Image* get_image(uint64_t address) {
	switch(backend) {
		case Backend::Hyprland:
			return Hyprland::Windows::get_image(address);
		case Backend::Niri:
		case Backend::None:
			break;
	}
	return nullptr;
}

}

}
