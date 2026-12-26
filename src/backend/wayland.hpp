#pragma once

#include <array>
#include <cstdint>
#include <string_view>

struct wl_display;

// The Wayland backend owns the layer-shell surface; GpuSurface owns the graphics-API side.

namespace Wayland {

/// @brief Layer-shell namespace of the island surface, which compositor rules match on.
inline constexpr std::string_view k_layer_namespace{"tide-island"};

// Sizes and positions are in island units, which `island_scale` maps to the compositor's logical pixels.
// Only the exclusive zone and the top margin are logical pixels already.
/// @brief Connects Wayland, creates the layer-shell surface and GPU surface, and configures blur.
void init(uint16_t width, uint16_t height, int32_t exclusive_zone, int32_t margin_top, float island_scale);

/// @brief Requests a new surface size in island units.
void request_resize(uint16_t width, uint16_t height);

// The island stays centered at the top; the padding is transparent but still takes pointer input.
/// @brief Grows the surface beyond the requested size by `side` on each side and `below` underneath.
void set_surface_padding(uint16_t side, uint16_t below);

// Call once per frame right before drawing. Applies a staged resize once the GPU
// driver hands out buffers of the new size.
/// @brief Applies a staged resize for this frame; returns true if the surface size changed.
bool sync_surface();

/// @brief Returns true while a resize is staged but not yet applied.
bool is_resize_pending();

/// @brief Returns the current surface size in island units.
std::array<float, 2> get_surface_size();

/// @brief Returns the current GPU buffer size in pixels.
std::array<uint32_t, 2> get_buffer_size();

/// @brief Returns the buffer pixels per island unit: the output's scale times the island's.
float get_scale();

/// @brief Presents the drawn frame, submitting it with any pending surface state.
void swap_buffer();

/// @brief Returns true if a frame may be drawn, or a frame callback timed out.
bool is_frame_ready();

/// @brief Applies size, exclusive zone and top margin to the layer surface.
void apply_config(uint16_t width, uint16_t height, int32_t exclusive_zone, int32_t margin_top);

/// @brief Enables or disables background blur, warning once if unsupported.
void set_blur(bool is_enabled);

/// @brief Clips blur to the shape's bounding box only, for a compositor that already follows the surface's alpha.
void set_blur_shaped(bool is_shaped);

/// @brief Sets the rectangular blur region in island units.
void set_blur_shape(float x, float y, float width, float height, float radius);

/// @brief Button reported to pointer callbacks.
enum class PointerButton : uint8_t {
	Left,
	Right,
	Middle,
	Other,
};

// Pointer input in island units. Motion is coalesced per wl_pointer.frame and always
// flushed before a button, so `button` sees the position it happened at. Scrolling is summed per frame;
// dy is in island units, positive towards the end of the content.
/// @brief Callbacks for pointer input; null members are ignored.
struct PointerCallbacks {
	void (*motion_)(float x, float y, float center_x){};
	void (*button_)(PointerButton button, bool is_pressed){};
	void (*scroll_)(float dy){};
	void (*leave_)(){};
};

/// @brief Registers pointer input callbacks.
void set_pointer_callbacks(const PointerCallbacks& callbacks);

/// @brief Modifier flags held during a key event.
enum class KeyModifier : uint8_t {
	None  = 0,
	Shift = 1 << 0,
	Ctrl  = 1 << 1,
	Alt   = 1 << 2,
	Super = 1 << 3,
};

/// @brief A key press or auto-repeat, translated with the active keymap.
struct KeyEvent {
	uint32_t         keysym{};
	uint8_t          modifiers{}; // KeyModifier flags
	std::string_view text;        // printable UTF-8 the key types; empty for control keys
	bool             is_repeat{};
};

/// @brief Callbacks for keyboard input while the island has keyboard focus; null members are ignored.
struct KeyboardCallbacks {
	void (*key)(const KeyEvent& event){};
	void (*leave)(){};
};

/// @brief Registers keyboard input callbacks.
void set_keyboard_callbacks(const KeyboardCallbacks& callbacks);

/// @brief Takes keyboard focus now and lets the user move it away, or gives it up; applied with the next frame.
void set_keyboard_focusable(bool is_focusable);

/// @brief Returns and clears the pending redraw flag.
bool get_wayland_redraw();

/// @brief Returns the Wayland connection fd to poll.
int get_wayland_fd();

/// @brief Returns the Wayland connection, or nullptr before init.
wl_display* get_display();

/// @brief Tears down the GPU surface; Wayland objects are released at exit.
void shutdown();

/// @brief Prepares event dispatch; returns poll events to wait for.
short prepare_events();

/// @brief Handles poll results for the Wayland fd.
void handle_events(short revents);

/// @brief Cancels a pending read after poll error.
void cancel_events();

}
