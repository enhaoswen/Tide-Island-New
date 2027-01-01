#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "scene/context.hpp"

/// @brief Single-line text input built from scene nodes; takes keyboard focus when started or clicked.
class TextField {
public:
	/// @brief Look and behavior of a field.
	struct Desc {
		FontHandle                      font_{};
		std::string_view                placeholder_; // shown while the field is empty
		float                           width_{};
		bool                            is_password_{};   // shows dots, and never hands the text to the renderer
		size_t                          max_length_{128}; // bytes
		std::optional<Object::RectData> background_{};    // nothing is drawn behind the text without one
		Color                           caret_color_{Color::k_white};
		bool                            should_blink_{true};
		void (*                         on_change_)(std::string_view text){}; // after the user edits the text
		void (*                         on_submit_)(std::string_view text){}; // Enter; may stop the field
		void (*                         on_cancel_)(){};                      // Escape; may stop the field
	};

	static constexpr float k_height{40.f};

	TextField() = default;

	/// @brief Fields are pinned; their nodes hold callbacks bound to them.
	TextField(const TextField&) = delete;

	/// @brief Fields are pinned; their nodes hold callbacks bound to them.
	TextField& operator=(const TextField&) = delete;

	/// @brief Wipes the text; destroys no nodes, as the scene may already be gone.
	~TextField();

	/// @brief Appends an empty field to `parent` and focuses it, replacing the one started before.
	void start(Object::Context& ctx, Object::Handle parent, const Desc& desc);

	/// @brief Destroys the nodes, then wipes and frees the text. Does nothing if not started.
	void stop();

	/// @brief Takes text from an input method: inserts `commit`, then shows `preedit`, which is still being composed,
	/// underlined at the caret. `caret` is a byte offset in `preedit`. Not for passwords.
	void compose(std::string_view commit, std::string_view preedit, size_t caret);

	/// @brief Returns where the caret is in the scene, as tall as the field so that candidates do not cover the text.
	[[nodiscard]] Frame get_caret_frame() const;

	/// @brief Returns the current text, without any that is still being composed; valid until the next key or stop().
	[[nodiscard]] std::string_view get_text() const { return text_; }

private:
	bool on_key(const Object::KeyEvent& e);

	void on_click(const Object::Event& e);

	void insert(std::string_view s);

	void erase(size_t from, size_t to);

	void refresh();

	// Both return where the caret goes and how wide the whole line is.
	std::pair<float, float> refresh_dots();

	std::pair<float, float> refresh_text();

	void wipe();

	void show_caret(bool is_shown, bool should_fade);

	void restart_blink();

	static void on_blink_timer();

	Object::Context*            ctx_{};
	Desc                        desc_{};
	std::string                 text_{};
	size_t                      caret_{}; // byte offset, always at the start of a character
	std::string                 preedit_{}; // shown at the caret but not part of the text
	size_t                      preedit_caret_{};
	bool                        is_caret_shown_{true};
	Object::Handle              box_{}, view_{}, line_{}, label_{}, placeholder_{}, underline_{}, caret_node_{};
	std::vector<Object::Handle> dots_{};
};
