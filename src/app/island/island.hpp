#pragma once

#include <cstdint>

#include "utils/struct.hpp"

namespace Wayland {
class Surface;
}

namespace Island {

/// @brief Process-wide runtime state of the island.
struct IslandState {
	float     animation_scale_{1.f};
	float     current_priority_{};
	bool      should_redraw_{true};
	bool      is_running_{true};
	StateType state_{StateType::None};
};

/// @brief Size of the island at rest (the clock page), before anything resizes it.
inline constexpr uint16_t k_rest_width{140};
/// @brief Height of the island at rest.
inline constexpr uint16_t k_rest_height{38};
/// @brief Corner radius of the island at rest.
inline constexpr float k_rest_radius{19.f};

inline constexpr float k_priority_normal{0.f};
inline constexpr float k_priority_hover{1.f};
inline constexpr float k_priority_transition{2.f};
inline constexpr float k_priority_sys_info{3.f};
inline constexpr float k_priority_expended{5.f};

/// @brief Returns the process-wide island state.
[[nodiscard]] const IslandState& get_island();

/// @brief Returns the island's surface; set_surface must have run.
[[nodiscard]] Wayland::Surface& get_surface();

/// @brief Hands over the surface the island is drawn on.
void set_surface(Wayland::Surface surface);

/// @brief Destroys the island's surface.
void destroy_surface();

/// @brief Requests whether the next frame should be drawn.
void request_redraw(bool should_redraw);

/// @brief Sets the current animation priority.
void set_priority(float priority);


/// @brief Sets the multiplier applied to animation durations.
void set_animation_scale(float scale);

/// @brief Returns the active island state.
[[nodiscard]] StateType get_state();

/// @brief Switches the active island state.
void set_state(StateType state);

}
