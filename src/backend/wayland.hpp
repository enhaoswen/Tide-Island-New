#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

struct wl_display;

namespace GpuSurface {
struct Window;
}

// The Wayland backend owns the connection, input and layer-shell surfaces; GpuSurface owns the graphics-API side.
// Surfaces are independent: each has its own size, scale, blur, frame pacing and callbacks, and destroying one
// returns all of its memory. Everything here runs on one thread.

namespace Wayland {

/// @brief Layer-shell namespace of the island surface, which compositor rules match on.
inline constexpr std::string_view k_layer_namespace{"tide-island"};

/// @brief A connected monitor.
struct Output {
	uint32_t    id{}; // valid until the monitor is removed
	std::string name; // connector such as "DP-1"; empty if the compositor does not tell
	int32_t     width{}; // current mode in physical pixels, before any rotation
	int32_t     height{};
};

/// @brief Callbacks for monitors coming and going after init; null members are ignored.
struct OutputCallbacks {
	void (*added)(const Output& output){};
	// The compositor also closes the surfaces on it; see SurfaceDesc::closed.
	void (*removed)(uint32_t id){};
};

/// @brief Stacking layer of a surface, back to front.
enum class Layer : uint8_t {
	Background,
	Bottom,
	Top,
	Overlay,
};

/// @brief Screen edges a surface is attached to, combined as flags.
enum class Anchor : uint8_t {
	None   = 0,
	Top    = 1 << 0,
	Bottom = 1 << 1,
	Left   = 1 << 2,
	Right  = 1 << 3,
	All    = Top | Bottom | Left | Right,
};

/// @brief Combines anchor flags.
[[nodiscard]] constexpr Anchor operator|(Anchor a, Anchor b) {
	return static_cast<Anchor>(std::to_underlying(a) | std::to_underlying(b));
}

/// @brief Distance from the anchored edges in logical pixels.
struct Margin {
	int32_t top{};
	int32_t right{};
	int32_t bottom{};
	int32_t left{};
};

/// @brief Button reported to pointer callbacks.
enum class PointerButton : uint8_t {
	Left,
	Right,
	Middle,
	Other,
};

// Pointer input in surface units. Motion is coalesced per wl_pointer.frame and always
// flushed before a button, so `button` sees the position it happened at. Scrolling is summed per frame;
// dy is in surface units, positive towards the end of the content.
/// @brief Callbacks for pointer input; null members are ignored.
struct PointerCallbacks {
	void (*motion_)(void* user_data, float x, float y, float center_x){};
	void (*button_)(void* user_data, PointerButton button, bool is_pressed){};
	void (*scroll_)(void* user_data, float dy){};
	void (*leave_)(void* user_data){};
};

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

/// @brief Text from an input method such as fcitx, which takes the keys it uses before they become KeyEvents.
struct TextEvent {
	std::string_view commit;  // finished UTF-8 to insert at the caret; may be empty
	std::string_view preedit; // text still being composed, replacing the previous one; empty if there is none
	size_t           caret{}; // byte offset in `preedit`
};

/// @brief Callbacks for keyboard input while the surface has keyboard focus; null members are ignored.
struct KeyboardCallbacks {
	void (*key)(void* user_data, const KeyEvent& event){};
	void (*text)(void* user_data, const TextEvent& event){}; // input methods stay off without it
	void (*leave)(void* user_data){};
};

// Sizes and positions are in surface units, which `scale` maps to the compositor's logical pixels.
// Only the exclusive zone and the margin are logical pixels already.
/// @brief Description of a surface to create.
struct SurfaceDesc {
	std::string_view  layer_namespace{k_layer_namespace};
	Layer             layer{Layer::Top};
	Anchor            anchor{Anchor::Top};
	uint32_t          output{}; // Output::id; 0 lets the compositor choose
	uint16_t          width{};  // 0 fills the axis, which needs both of its edges anchored
	uint16_t          height{};
	int32_t           exclusive_zone{}; // -1 also covers the zones other surfaces reserved
	Margin            margin{};
	float             scale{1.f};
	bool              accepts_input{true};      // false lets the pointer through to what is below
	bool              is_opaque{};              // promises to draw every pixel with full alpha
	bool              should_hold_keyboard{};   // while focusable, keep others from taking keyboard focus
	bool              should_draw_hidden{true}; // keep animating, slowly, while the compositor shows no frames
	PointerCallbacks  pointer{};
	KeyboardCallbacks keyboard{};
	// The compositor took the surface away, e.g. with its monitor. It never draws again; destroy it, here or later.
	void (*closed)(void* user_data){};
	void* user_data{}; // passed to every callback
};

/// @brief Connects to the compositor and collects the monitors.
void init();

/// @brief Returns the connected monitors.
[[nodiscard]] std::vector<Output> get_outputs();

/// @brief Registers callbacks for monitors coming and going.
void set_output_callbacks(const OutputCallbacks& callbacks);

/// @brief State behind a Surface, private to the backend.
struct SurfaceState;

// Movable: whoever keeps a pointer to a Surface needs it to stay where it is. A moved-from one may only be
// assigned to or destroyed.
/// @brief One layer-shell surface. Destroying it frees everything it held; that is allowed in any of its own
/// callbacks, but not between Renderer::begin_frame() and end_frame(). Its callbacks no longer run then, `leave_`
/// included.
class Surface {
public:
	/// @brief Creates a surface; it can draw once is_frame_ready(). Returns nullopt, after logging, if the
	/// description is invalid or the monitor is gone.
	[[nodiscard]] static std::optional<Surface> create(const SurfaceDesc& desc);

	/// @brief Blocks until the surface can draw and creates its GPU window; returns false if it was closed instead.
	[[nodiscard]] bool wait_until_ready();

	/// @brief Requests a new size in surface units; axes that fill the screen keep doing so.
	void request_resize(uint16_t width, uint16_t height);

	// The surface keeps its anchor; the padding is transparent but still takes pointer input.
	/// @brief Grows the surface beyond the requested size by `side` on each side and `below` underneath.
	void set_padding(uint16_t side, uint16_t below);

	// Call once per frame right before drawing. Applies a staged resize once the GPU
	// driver hands out buffers of the new size.
	/// @brief Applies a staged resize for this frame; returns true if the size changed.
	bool sync();

	/// @brief Returns true while a resize is staged but not yet applied.
	[[nodiscard]] bool is_resize_pending() const;

	/// @brief Returns the current size in surface units.
	[[nodiscard]] std::array<float, 2> get_size() const;

	/// @brief Returns the current GPU buffer size in pixels.
	[[nodiscard]] std::array<uint32_t, 2> get_buffer_size() const;

	/// @brief Returns the buffer pixels per surface unit: the output's scale times the surface's.
	[[nodiscard]] float get_scale() const;

	/// @brief Returns the GPU window to draw into, or nullptr before the first sync().
	[[nodiscard]] GpuSurface::Window* get_window() const;

	/// @brief Presents the drawn frame, submitting it with any pending surface state.
	void swap_buffer();

	/// @brief Returns true if a frame may be drawn: the compositor is ready for one, or was silent for too long.
	[[nodiscard]] bool is_frame_ready() const;

	/// @brief Returns and clears the pending redraw flag.
	[[nodiscard]] bool take_redraw();

	/// @brief Enables or disables background blur, warning once if unsupported.
	void set_blur(bool is_enabled);

	/// @brief Clips blur to the shape's bounding box only, for a compositor that already follows the surface's alpha.
	void set_blur_shaped(bool is_shaped);

	/// @brief Sets the rectangular blur region in surface units.
	void set_blur_shape(float x, float y, float width, float height, float radius);

	/// @brief Takes keyboard focus now and lets the user move it away, or gives it up; applied with the next frame.
	void set_keyboard_focusable(bool is_focusable);

	/// @brief Tells the input method where the text caret is, in surface units, to place its candidates next to it.
	void set_text_caret(float x, float y, float width, float height);

private:
	struct Destroy {
		void operator()(SurfaceState* state) const;
	};

	explicit Surface(std::unique_ptr<SurfaceState, Destroy> state) : state_{std::move(state)} {}

	std::unique_ptr<SurfaceState, Destroy> state_;
};

/// @brief Returns the Wayland connection fd to poll.
int get_wayland_fd();

/// @brief Returns the Wayland connection, or nullptr before init.
wl_display* get_display();

/// @brief Destroys the GPU device; every Surface must be destroyed before. Wayland globals are released at exit.
void shutdown();

/// @brief Prepares event dispatch; returns poll events to wait for.
short prepare_events();

/// @brief Handles poll results for the Wayland fd.
void handle_events(short revents);

/// @brief Cancels a pending read after poll error.
void cancel_events();

}
