#include "gpu/egl_vendor.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <fcntl.h>
#include <GLES3/gl3.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-egl.h>

#include "gpu/driver_probe.hpp"
#include "gpu/egl_config.hpp"
#include "utils/log.hpp"

using namespace std;

namespace {

constexpr auto        k_probe_timeout{chrono::milliseconds(1200)};
constexpr auto        k_selection_timeout{chrono::milliseconds(3000)};
constexpr const char* k_vendor_files_env{"__EGL_VENDOR_LIBRARY_FILENAMES"};

struct Identity {
	array<char, 256> egl_vendor_{};
	array<char, 256> gl_vendor_{};
	array<char, 256> renderer_{};
	array<char, 256> version_{};

	bool operator==(const Identity&) const = default;
};

bool copy_string(array<char, 256>& destination, const char* source) {
	if(!source || strlen(source) >= destination.size()) {
		return false;
	}
	strcpy(destination.data(), source);
	return true;
}

optional<Identity> query_renderer() {
	auto* const display{wl_display_connect(nullptr)};
	if(!display) {
		return nullopt;
	}
	auto* const compositor{DriverProbe::bind_compositor(display)};
	auto* const surface{compositor ? wl_compositor_create_surface(compositor) : nullptr};
	if(!surface) {
		return nullopt;
	}
	auto* const window{wl_egl_window_create(surface, 1, 1)};
	if(!window) {
		return nullopt;
	}

	auto egl_display{eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, display, nullptr)};
	if(egl_display == EGL_NO_DISPLAY) {
		egl_display = eglGetDisplay(reinterpret_cast<EGLNativeDisplayType>(display));
	}
	if(egl_display == EGL_NO_DISPLAY || !eglInitialize(egl_display, nullptr, nullptr) ||
		!eglBindAPI(EGL_OPENGL_ES_API)) {
		return nullopt;
	}
	EGLConfig config{};
	EGLint    count{};
	if(!eglChooseConfig(egl_display, EglConfig::k_config_attributes.data(), &config, 1, &count) || count == 0) {
		return nullopt;
	}
	const auto context{
		eglCreateContext(egl_display, config, EGL_NO_CONTEXT, EglConfig::k_context_attributes.data())};
	if(context == EGL_NO_CONTEXT) {
		return nullopt;
	}
	auto* const egl_surface{
		eglCreateWindowSurface(egl_display, config, reinterpret_cast<EGLNativeWindowType>(window), nullptr)};
	if(egl_surface == EGL_NO_SURFACE || !eglMakeCurrent(egl_display, egl_surface, egl_surface, context)) {
		return nullopt;
	}

	Identity result{};
	if(!copy_string(result.egl_vendor_, eglQueryString(egl_display, EGL_VENDOR)) ||
		!copy_string(result.gl_vendor_, reinterpret_cast<const char*>(glGetString(GL_VENDOR))) ||
		!copy_string(result.renderer_, reinterpret_cast<const char*>(glGetString(GL_RENDERER))) ||
		!copy_string(result.version_, reinterpret_cast<const char*>(glGetString(GL_VERSION)))) {
		return nullopt;
	}
	return result;
}

bool query(span<byte> out) {
	const auto identity{query_renderer()};
	if(identity)
		memcpy(out.data(), &*identity, sizeof(Identity));
	return identity.has_value();
}

}

namespace EglVendor {

void select_for_wayland() {
	// An empty override makes libglvnd load no vendor at all (eglGetDisplay then
	// fails with EGL_BAD_PARAMETER); treat it as unset.
	for(const char* name : {k_vendor_files_env, "__EGL_VENDOR_LIBRARY_DIRS"}) {
		if(const char* value{getenv(name)}; value && *value == '\0') {
			unsetenv(name);
		}
	}
	const auto* auto_select{getenv("TIDE_EGL_AUTO_VENDOR")};
	if((auto_select && string_view(auto_select) == "0") || getenv(k_vendor_files_env) ||
		getenv("__EGL_VENDOR_LIBRARY_DIRS") || !getenv("WAYLAND_DISPLAY") || getuid() != geteuid() ||
		getgid() != getegid()) {
		return;
	}
	// Probing EGL in the parent would retain every enumerated vendor and its
	// compiler dependencies. Fork before threads/EGL exist, keeping those
	// allocations in short-lived children instead.
	const auto file{DriverProbe::select({
		.env               = k_vendor_files_env,
		.directories       = {"/etc/glvnd/egl_vendor.d", "/usr/share/glvnd/egl_vendor.d"},
		.probe_timeout     = k_probe_timeout,
		.selection_timeout = k_selection_timeout,
		.query             = query,
		.result_size       = sizeof(Identity),
	})};
	if(file && setenv(k_vendor_files_env, file->c_str(), 0) == 0)
		Log::logger(Log::LogLevel::Debug, R"_(Selected EGL vendor file="{}")_", *file);
	// An unavailable or unrecognized setup retains EGL's normal selection.
}

}
