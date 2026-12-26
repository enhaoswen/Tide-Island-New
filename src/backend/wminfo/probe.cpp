#include "backend/wminfo/probe.hpp"

#include <cstdint>
#include <cstdlib>
#include <format>
#include <string>
#include <string_view>
#include <wayland-client.h>
#include <sys/stat.h>

#include "backend/wminfo/detect.hpp"

using namespace std;

namespace WmInfo {

namespace {

bool is_socket(const string& path) {
	struct stat st{};
	return !path.empty() && stat(path.c_str(), &st) == 0 && S_ISSOCK(st.st_mode);
}

string get_env(const char* name) {
	const char* value{getenv(name)};
	return value ? value : "";
}

// An IPC variable can be inherited from another session, so its socket must exist too.
bool has_hyprland_socket() {
	const string runtime{get_env("XDG_RUNTIME_DIR")};
	const string signature{get_env("HYPRLAND_INSTANCE_SIGNATURE")};
	return !runtime.empty() && !signature.empty() && is_socket(format("{}/hypr/{}/.socket2.sock", runtime, signature));
}

void on_global(void* data, wl_registry* /*registry*/, uint32_t /*name*/, const char* interface, uint32_t /*version*/) {
	if(string_view{interface} == "ext_workspace_manager_v1")
		*static_cast<bool*>(data) = true;
}

void on_global_remove(void* /*data*/, wl_registry* /*registry*/, uint32_t /*name*/) {
}

constexpr wl_registry_listener k_registry_listener{
	.global        = on_global,
	.global_remove = on_global_remove,
};

// Lists the globals without binding any.
bool offers_ext_workspace() {
	wl_display* display{wl_display_connect(nullptr)};
	if(!display)
		return false;
	wl_registry* registry{wl_display_get_registry(display)};
	bool         is_offered{};
	wl_registry_add_listener(registry, &k_registry_listener, &is_offered);
	const bool is_answered{wl_display_roundtrip(display) >= 0};
	wl_registry_destroy(registry);
	wl_display_disconnect(display);
	return is_answered && is_offered;
}

// The compositor whose own IPC WmInfo::start would use, or Unknown when none is reachable.
Compositor reachable_ipc() {
	const bool has_hyprland{has_hyprland_socket()};
	const bool has_niri{is_socket(get_env("NIRI_SOCKET"))};
	const bool has_sway{is_socket(get_env("SWAYSOCK"))};
#ifdef TIDE_HAS_KWIN
	constexpr bool k_has_kwin{true};
#else
	constexpr bool k_has_kwin{false};
#endif

	switch(const Compositor compositor{detect_compositor().compositor}) {
		case Compositor::Hyprland:
			return has_hyprland ? compositor : Compositor::Unknown;
		case Compositor::Niri:
			return has_niri ? compositor : Compositor::Unknown;
		case Compositor::Sway:
			return has_sway ? compositor : Compositor::Unknown;
		case Compositor::KWin:
			return k_has_kwin ? compositor : Compositor::Unknown;
		case Compositor::Unknown:
			if(has_hyprland)
				return Compositor::Hyprland;
			if(has_niri)
				return Compositor::Niri;
			return has_sway ? Compositor::Sway : Compositor::Unknown;
		default:
			return Compositor::Unknown;
	}
}

}

// Mirrors the backend order of WmInfo::start: the compositor's own IPC first, then ext-workspace-v1.
Support probe_support() {
	if(reachable_ipc() != Compositor::Unknown)
		return Support::WindowCounts;
	return offers_ext_workspace() ? Support::Workspaces : Support::None;
}

bool probe_focused_window() {
	const Compositor compositor{reachable_ipc()};
	return compositor == Compositor::Hyprland || compositor == Compositor::Niri || compositor == Compositor::Sway ||
		compositor == Compositor::KWin;
}

bool probe_overview() {
	const Compositor compositor{reachable_ipc()};
	return compositor == Compositor::Hyprland || compositor == Compositor::Sway || compositor == Compositor::KWin;
}

}
