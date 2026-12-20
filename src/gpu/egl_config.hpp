#pragma once

#include <array>

#include <EGL/egl.h>

// The window config and context the GLES backend draws with; EglVendor probes drivers with the same ones.

namespace EglConfig {

inline constexpr std::array<EGLint, 13> k_config_attributes{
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

inline constexpr std::array<EGLint, 3> k_context_attributes{EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};

}
