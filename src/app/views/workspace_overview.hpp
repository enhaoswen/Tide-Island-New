#pragma once
#include "scene/context.hpp"

#include <utility>

namespace WorkspaceOverview {

/// @brief Size of a workspace cell relative to the monitor's usable area.
inline constexpr float k_workspace_scale{0.18f};

void start(Object::Context& context, Object::Handle page, std::pair<float, float> workspace_size);
void stop();

}
