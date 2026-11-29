#include <array>
#include <cstdlib>
#include <memory>
#include <string_view>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <wayland-client.h>
#include <wayland-egl.h>

#include "backend/egl_vendor.hpp"
#include "backend/gpu_surface.hpp"
#include "utils/log.hpp"

using namespace std;

namespace {

struct DeleteEglWindow {
	void operator()(wl_egl_window* window) const {
		if(window) {
			wl_egl_window_destroy(window);
		}
	}
};

unique_ptr<wl_egl_window, DeleteEglWindow> egl_window{nullptr};

EGLDisplay egl_display{EGL_NO_DISPLAY};
EGLConfig  egl_config{};
EGLContext egl_context{EGL_NO_CONTEXT};
EGLSurface egl_surface{EGL_NO_SURFACE};

}

namespace GpuSurface {

Backend get_backend() {
	return Backend::Gles;
}

void select_driver() {
	EglVendor::select_for_wayland();
}

void init(wl_display* display, wl_surface* surface, uint32_t buffer_width, uint32_t buffer_height) {
	egl_window.reset(wl_egl_window_create(surface, static_cast<int>(buffer_width), static_cast<int>(buffer_height)));
	if(!egl_window) {
		Log::fatal("Failed to create wl_egl_window");
	}

	// Name the platform explicitly: legacy eglGetDisplay makes libglvnd guess what
	// the native pointer is, which some vendors (NVIDIA) refuse.
	egl_display = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, display, nullptr);
	if(egl_display == EGL_NO_DISPLAY) {
		Log::logger(Log::LogLevel::Warning,
			"eglGetPlatformDisplay failed (0x{:x}), falling back to eglGetDisplay",
			eglGetError());
		egl_display = eglGetDisplay(reinterpret_cast<EGLNativeDisplayType>(display));
	}
	if(egl_display == EGL_NO_DISPLAY) {
		Log::fatal("eglGetDisplay failed (0x{:x})", eglGetError());
	}

	EGLint major{};
	EGLint minor{};
	if(!eglInitialize(egl_display, &major, &minor)) {
		Log::fatal("eglInitialize failed");
	}
	Log::logger(Log::LogLevel::Debug, "Using EGL {}.{}", major, minor);

	if(!eglBindAPI(EGL_OPENGL_ES_API)) {
		Log::fatal("eglBindAPI failed");
	}

	constexpr array<EGLint, 13> k_attribs{
		EGL_SURFACE_TYPE,
		EGL_WINDOW_BIT,
		EGL_RED_SIZE,
		8,
		EGL_GREEN_SIZE,
		8,
		EGL_BLUE_SIZE,
		8,
		EGL_ALPHA_SIZE,
		8,
		EGL_RENDERABLE_TYPE,
		EGL_OPENGL_ES3_BIT,
		EGL_NONE,
	};

	EGLint count{};
	if(!eglChooseConfig(egl_display, k_attribs.data(), &egl_config, 1, &count) || count == 0) {
		Log::fatal("eglChooseConfig failed");
	}

	constexpr array<EGLint, 3> k_ctx_attribs{EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};

	egl_context = eglCreateContext(egl_display, egl_config, EGL_NO_CONTEXT, k_ctx_attribs.data());
	if(egl_context == EGL_NO_CONTEXT) {
		Log::fatal("eglCreateContext failed");
	}

	egl_surface = eglCreateWindowSurface(egl_display,
		egl_config,
		reinterpret_cast<EGLNativeWindowType>(egl_window.get()),
		nullptr);

	if(egl_surface == EGL_NO_SURFACE) {
		Log::fatal("eglCreateWindowSurface failed");
	}

	if(!eglMakeCurrent(egl_display, egl_surface, egl_surface, egl_context)) {
		Log::fatal("eglMakeCurrent failed");
	}

	// Swap interval 0: the main loop paces frames itself (MainLoop::wait), so the
	// driver must not. With interval >= 1 NVIDIA's egl-wayland2 attaches
	// wp_fifo_v1 / wp_commit_timing_v1 to every commit; on Hyprland that lets the
	// layer size / viewport of a resize take effect a frame before the matching
	// buffer, so the island flashes at the wrong scale on every expand/collapse.
	// TIDE_SWAP_INTERVAL overrides it for testing.
	int swap_interval{0};
	if(const char* value{getenv("TIDE_SWAP_INTERVAL")}; value && *value != '\0') {
		swap_interval = atoi(value);
	}
	if(!eglSwapInterval(egl_display, swap_interval)) {
		Log::logger(Log::LogLevel::Warning, "eglSwapInterval({}) failed (0x{:x})", swap_interval, eglGetError());
	}

	const auto* renderer{reinterpret_cast<const char*>(glGetString(GL_RENDERER))};
	Log::logger(Log::LogLevel::Debug,
		"EGL vendor=\"{}\", GL renderer=\"{}\"",
		eglQueryString(egl_display, EGL_VENDOR),
		renderer ? renderer : "unknown");
	if(renderer &&
		(string_view(renderer).contains("llvmpipe") || string_view(renderer).contains("softpipe") ||
			string_view(renderer).contains("Software Rasterizer"))) {
		Log::logger(Log::LogLevel::Warning,
			"Using software rendering; check the GPU driver if CPU or RAM usage is high");
	}
}

bool is_created() {
	return egl_surface != EGL_NO_SURFACE;
}

void resize(uint32_t buffer_width, uint32_t buffer_height) {
	// Only tells the driver the size of the *next* buffer; see the staging notes in wayland.cpp.
	if(egl_window) {
		wl_egl_window_resize(egl_window.get(), static_cast<int>(buffer_width), static_cast<int>(buffer_height), 0, 0);
	}
}

sg_environment get_environment() {
	sg_environment result{};
	result.defaults.color_format = SG_PIXELFORMAT_RGBA8;
	result.defaults.depth_format = SG_PIXELFORMAT_NONE;
	result.defaults.sample_count = 1;
	return result;
}

sg_swapchain acquire(uint32_t buffer_width, uint32_t buffer_height) {
	sg_swapchain result{};
	result.width          = static_cast<int>(buffer_width);
	result.height         = static_cast<int>(buffer_height);
	result.sample_count   = 1;
	result.color_format   = SG_PIXELFORMAT_RGBA8;
	result.depth_format   = SG_PIXELFORMAT_NONE;
	result.gl.framebuffer = 0;
	return result;
}

bool present() {
	if(!eglSwapBuffers(egl_display, egl_surface)) {
		Log::fatal("eglSwapBuffers failed");
	}
	return true;
}

void finish() {
	glFinish();
	glReleaseShaderCompiler();
}

bool is_nvidia() {
	const auto* vendor{reinterpret_cast<const char*>(glGetString(GL_VENDOR))};
	return vendor && string_view(vendor) == "NVIDIA Corporation";
}

void shutdown() {
	if(egl_display != EGL_NO_DISPLAY) {
		eglMakeCurrent(egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);

		if(egl_surface != EGL_NO_SURFACE) {
			eglDestroySurface(egl_display, egl_surface);
			egl_surface = EGL_NO_SURFACE;
		}

		if(egl_context != EGL_NO_CONTEXT) {
			eglDestroyContext(egl_display, egl_context);
			egl_context = EGL_NO_CONTEXT;
		}

		eglTerminate(egl_display);
		egl_display = EGL_NO_DISPLAY;
		egl_config  = nullptr;
	}
	egl_window.reset();
}

}
