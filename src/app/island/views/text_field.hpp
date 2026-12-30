#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "scene/context.hpp"

/// @brief Single-line text input built from scene nodes; takes keyboard focus when started or clicked.
class TextField {
public:
	/// @brief Look and behavior of a field.
	struct Desc {
		FontHandle       font_{};
		std::string_view placeholder_; // shown while the field is empty
		float            width_{};
		bool             is_password_{};                       // shows dots, and never hands the text to the renderer
		size_t           max_length_{128};                     // bytes
		Color            background_{0.f, 0.f, 0.f, 0.f};      // none by default
		void (*          on_submit_)(std::string_view text){}; // Enter; may stop the field
		void (*          on_cancel_)(){};                      // Escape; may stop the field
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

	/// @brief Returns the current text; valid until the next key or stop().
	[[nodiscard]] std::string_view get_text() const { return text_; }

private:
	bool on_key(const Object::KeyEvent& e);

	void on_click(const Object::Event& e);

	void insert(std::string_view s);

	void erase(size_t from, size_t to);

	void refresh();

	float refresh_dots();

	float refresh_text();

	void wipe();

	Object::Context*            ctx_{};
	Desc                        desc_{};
	std::string                 text_{};
	size_t                      caret_{}; // byte offset, always at the start of a character
	Object::Handle              box_{}, view_{}, line_{}, label_{}, placeholder_{}, caret_node_{};
	std::vector<Object::Handle> dots_{};
};
