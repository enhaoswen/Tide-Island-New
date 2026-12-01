#pragma once

#include <string_view>

#include "backend/gpu_surface.hpp"

// sokol_gfx compiles a single graphics API into a binary, so each backend ships as its own
// executable. GpuSelect picks the one that suits the GPU and re-executes it when needed.

namespace GpuSelect {

/// @brief Execs the sibling executable if the GPU or TIDE_GFX_BACKEND prefers its backend; returns otherwise.
void exec_preferred(GpuSurface::Backend current, char** argv);

/// @brief Re-executes the GLES executable after the Vulkan backend failed to start; exits if that fails.
[[noreturn]] void fall_back_to_gles(std::string_view reason);

}
