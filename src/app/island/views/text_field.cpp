#include "text_field.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>

#include <xkbcommon/xkbcommon-keysyms.h>

#include "widgets.hpp"
#include "app/API.hpp"
#include "graphics/text.hpp"
#include "utils/memory.hpp"

using namespace std;
using Object::Handle;

namespace {

constexpr Color k_placeholder{1.f, 1.f, 1.f, .35f};

constexpr float k_inset{14.f};
constexpr float k_dot{7.f};
constexpr float k_dot_step{11.f};
constexpr float k_caret_width{1.5f};
constexpr float k_caret_height{18.f};
constexpr float k_underline_y{29.f};

constexpr chrono::milliseconds k_blink_time{600};
constexpr Timing               k_blink_fade{200.f, Ease::InOutQuad}; // the caret rests for the remaining time

// Timer callbacks carry no data. One caret blinks at a time, that of the field used last.
TextField*         blinking{};
Timer::EventHandle blink_timer{};

bool is_continuation(char c) {
	return (static_cast<unsigned char>(c) & 0xC0) == 0x80;
}

size_t next_char(string_view s, size_t at) {
	if(at < s.size())
		++at;
	while(at < s.size() && is_continuation(s[at]))
		++at;
	return at;
}

size_t previous_char(string_view s, size_t at) {
	if(at > 0)
		--at;
	while(at > 0 && is_continuation(s[at]))
		--at;
	return at;
}

size_t count_chars(string_view s) {
	return static_cast<size_t>(ranges::count_if(s, [](char c) { return !is_continuation(c); }));
}

}

TextField::~TextField() {
	// The timer may already be gone at exit; a pending one finds no field and ends.
	if(blinking == this)
		blinking = nullptr;
	wipe();
}

void TextField::start(Object::Context& ctx, Handle parent, const Desc& desc) {
	stop();
	ctx_  = &ctx;
	desc_ = desc;
	// Never reallocates while typing, which would leave unwiped copies of a password behind.
	text_.reserve(desc.max_length_);

	const Frame frame{.width_ = desc.width_, .height_ = k_height};
	if(const auto& background{desc.background_})
		box_ = ctx.create_rect(parent,
			Object::RectDesc{.frame_ = frame, .color_ = background->color_, .radius_ = background->radius_});
	else
		box_ = ctx.create_group(parent, frame);
	ctx.on_click(box_, Object::EventCallback::bind<&TextField::on_click>(*this));
	ctx.on_key(box_, Object::KeyCallback::bind<&TextField::on_key>(*this));

	view_ = ctx.create_group(box_,
		{.x_ = k_inset, .y_ = 0.f, .width_ = desc.width_ - 2.f * k_inset, .height_ = k_height});
	ctx.set_clip(view_, true);
	line_ = ctx.create_group(view_, {.width_ = desc.width_, .height_ = k_height});

	const auto make_label = [&](const Color& color) {
		const Text::Metrics m{Text::get_metrics(desc.font_)};
		const Handle        h{Widgets::make_text(ctx, line_, desc.font_, color)};
		ctx.set_pos(h, 0.f, (k_height - m.ascender_ - m.descender_) / 2.f);
		return h;
	};
	placeholder_ = make_label(k_placeholder);
	ctx.text(placeholder_).set_text(desc.placeholder_);
	if(!desc.is_password_) {
		label_     = make_label(Color::k_white);
		underline_ = ctx.create_rect(line_, {.frame_ = {.y_ = k_underline_y, .height_ = 1.f}, .color_ = Color::k_white});
	}

	caret_node_ = ctx.create_rect(line_,
		Object::RectDesc{
			.frame_  = {.y_ = (k_height - k_caret_height) / 2.f, .width_ = k_caret_width, .height_ = k_caret_height},
			.color_  = desc.caret_color_,
			.radius_ = k_caret_width / 2.f,
		});

	ctx.set_focus(box_);
	refresh();
}

void TextField::stop() {
	if(!ctx_)
		return;
	if(blinking == this) {
		Api::cancel_event(blink_timer);
		blinking = nullptr;
	}
	ctx_->destroy(box_);
	wipe();
	Utils::release(text_);
	Utils::release(preedit_);
	Utils::release(dots_);
	caret_ = preedit_caret_ = 0;
	desc_  = {};
	box_ = view_ = line_ = label_ = placeholder_ = underline_ = caret_node_ = {};
	ctx_ = nullptr;
}

void TextField::wipe() {
	// Erased characters linger past the end, so the whole buffer is cleared.
	text_.resize(text_.capacity());
	explicit_bzero(text_.data(), text_.size());
	text_.clear();
}

void TextField::on_click([[maybe_unused]] const Object::Event& e) {
	ctx_->set_focus(box_);
	restart_blink();
}

void TextField::show_caret(bool is_shown, bool should_fade) {
	is_caret_shown_ = is_shown;
	const float opacity{is_shown ? 1.f : 0.f};
	if(should_fade) {
		ctx_->animate(Object::TAnimDesc{.h_ = caret_node_, .to_ = opacity, .t_ = k_blink_fade, .p_ = Prop::Opacity});
		return;
	}
	ctx_->cancel_animation(caret_node_, Prop::Opacity);
	ctx_->set_opacity(caret_node_, opacity);
}

void TextField::restart_blink() {
	if(blinking && blinking != this)
		blinking->show_caret(true, false);
	Api::cancel_event(blink_timer);
	show_caret(true, false);
	blinking = desc_.should_blink_ ? this : nullptr;
	if(blinking)
		blink_timer = Api::push_event(k_blink_time, on_blink_timer, 0.f);
}

void TextField::on_blink_timer() {
	if(!blinking)
		return;
	blink_timer = Api::push_event(k_blink_time, on_blink_timer, 0.f);
	blinking->show_caret(!blinking->is_caret_shown_, true);
}

bool TextField::on_key(const Object::KeyEvent& e) {
	switch(e.keysym_) {
		case XKB_KEY_Escape:
			if(!desc_.on_cancel_)
				return false;
			if(!e.is_repeat_)
				desc_.on_cancel_();
			return true;
		case XKB_KEY_Return:
		case XKB_KEY_KP_Enter:
			if(!e.is_repeat_ && desc_.on_submit_)
				desc_.on_submit_(text_);
			return true;
		case XKB_KEY_BackSpace:
			erase(previous_char(text_, caret_), caret_);
			return true;
		case XKB_KEY_Delete:
		case XKB_KEY_KP_Delete:
			erase(caret_, next_char(text_, caret_));
			return true;
		case XKB_KEY_Left:
		case XKB_KEY_KP_Left:
			caret_ = previous_char(text_, caret_);
			break;
		case XKB_KEY_Right:
		case XKB_KEY_KP_Right:
			caret_ = next_char(text_, caret_);
			break;
		case XKB_KEY_Home:
		case XKB_KEY_KP_Home:
			caret_ = 0;
			break;
		case XKB_KEY_End:
		case XKB_KEY_KP_End:
			caret_ = text_.size();
			break;
		default:
			if(e.text_.empty() || e.is_ctrl_ || e.is_alt_ || e.is_super_)
				return false;
			insert(e.text_);
			return true;
	}
	refresh();
	return true;
}

void TextField::compose(string_view commit, string_view preedit, size_t caret) {
	if(!ctx_ || (commit.empty() && preedit.empty() && preedit_.empty()))
		return;
	size_t length{min(preedit.size(), desc_.max_length_ - text_.size())};
	while(length > 0 && length < preedit.size() && is_continuation(preedit[length]))
		--length;
	preedit_       = preedit.substr(0, length);
	preedit_caret_ = min(caret, length);
	refresh();
	insert(commit); // last, as its callback may stop the field
}

Frame TextField::get_caret_frame() const {
	if(!ctx_)
		return {};
	const Frame caret{ctx_->get_absolute_frame(caret_node_)};
	const Frame box{ctx_->get_absolute_frame(box_)};
	return {.x_ = caret.x_, .y_ = box.y_, .width_ = caret.width_, .height_ = box.height_};
}

void TextField::insert(string_view s) {
	if(s.empty() || text_.size() + s.size() > desc_.max_length_)
		return;
	text_.insert(caret_, s);
	caret_ += s.size();
	refresh();
	if(desc_.on_change_)
		desc_.on_change_(text_);
}

void TextField::erase(size_t from, size_t to) {
	if(from == to)
		return;
	text_.erase(from, to - from);
	caret_ = from;
	refresh();
	if(desc_.on_change_)
		desc_.on_change_(text_);
}

pair<float, float> TextField::refresh_dots() {
	const size_t count{count_chars(text_)};
	while(dots_.size() > count) {
		ctx_->destroy(dots_.back());
		dots_.pop_back();
	}
	while(dots_.size() < count)
		dots_.push_back(ctx_->create_rect(line_,
			Object::RectDesc{
				.frame_ =
					{
						.x_      = static_cast<float>(dots_.size()) * k_dot_step + (k_dot_step - k_dot) / 2.f,
						.y_      = (k_height - k_dot) / 2.f,
						.width_  = k_dot,
						.height_ = k_dot,
					},
				.color_  = Color::k_white,
				.radius_ = k_dot / 2.f,
			}));
	return {static_cast<float>(count_chars(string_view{text_}.substr(0, caret_))) * k_dot_step,
	        static_cast<float>(count) * k_dot_step};
}

pair<float, float> TextField::refresh_text() {
	ctx_->set_visible(underline_, !preedit_.empty());
	if(preedit_.empty()) {
		ctx_->text(label_).set_text(text_);
		return {Text::measure(string_view{text_}.substr(0, caret_), desc_.font_), Text::measure(text_, desc_.font_)};
	}

	const string      shown{string{text_}.insert(caret_, preedit_)};
	const string_view view{shown};
	const float       left{Text::measure(view.substr(0, caret_), desc_.font_)};
	const float       right{Text::measure(view.substr(0, caret_ + preedit_.size()), desc_.font_)};
	ctx_->text(label_).set_text(shown);
	ctx_->set_pos(underline_, left, k_underline_y);
	ctx_->set_size(underline_, right - left, 1.f);
	return {Text::measure(view.substr(0, caret_ + preedit_caret_), desc_.font_), Text::measure(view, desc_.font_)};
}

void TextField::refresh() {
	const auto [x, width]{desc_.is_password_ ? refresh_dots() : refresh_text()};
	ctx_->set_visible(placeholder_, text_.empty() && preedit_.empty());
	ctx_->set_pos(caret_node_, x, (k_height - k_caret_height) / 2.f);
	// Scrolls just enough to keep the caret in view, and back once the line got shorter.
	const float room{desc_.width_ - 2.f * k_inset - k_caret_width};
	const float offset{min(-ctx_->get_frame(line_).x_, max(0.f, width - room))};
	ctx_->set_pos(line_, -clamp(offset, max(0.f, x - room), x), 0.f);
	restart_blink();
}
