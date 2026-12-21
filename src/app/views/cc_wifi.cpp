#include "cc_wifi.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <optional>
#include <string>
#include <string_view>

#include "text_field.hpp"
#include "widgets.hpp"
#include "app/island.hpp"
#include "backend/wifi/wifi.hpp"
#include "graphics/image.hpp"
#include "graphics/renderer.hpp"
#include "utils/memory.hpp"

using namespace std;
using Object::Handle;

namespace {

constexpr float k_width{440.f};
constexpr float k_padding{16.f};
constexpr float k_card_radius{18.f};
constexpr Color k_card{1.f, 1.f, 1.f, .1f};
constexpr Color k_dim{1.f, 1.f, 1.f, .6f};
constexpr Color k_faint{1.f, 1.f, 1.f, .35f};
constexpr Color k_accent{.04f, .5f, 1.f, 1.f};
constexpr Color k_track_off{1.f, 1.f, 1.f, .16f};

constexpr float k_back{36.f};
constexpr float k_track_w{52.f};
constexpr float k_track_h{30.f};
constexpr float k_knob{26.f};
constexpr float k_badge{36.f};
constexpr float k_icon{20.f};
constexpr float k_mark{16.f};
constexpr float k_row_h{40.f};
constexpr float k_scan{24.f};

constexpr size_t k_rows{24};
constexpr size_t k_visible_rows{4};
constexpr float  k_list_pad{6.f};
constexpr float  k_list_width{k_width - 2.f * k_padding};
constexpr size_t k_max_password{64};
constexpr float  k_card_inner{k_width - 4.f * k_padding};
constexpr float  k_text_max{k_card_inner - k_badge - k_mark - 28.f};

struct Row {
	Handle box{}, icon{}, name{}, lock{};
	string ssid;
	int    level{-1};
	bool   needs_password{};
};

struct Nodes {
	Handle content_{};
	Handle track_{};
	Handle current_label_{}, current_card_{}, current_name_{}, current_status_{};
	Handle others_header_{}, others_card_{}, list_{}, scan_icon_{}, scan_text_{};

	Handle prompt_{}, prompt_label_{}, message_{};

	array<Row, k_rows> rows_{};
};

ControlCenter::Fonts fonts{};
Object::Context*     context{};
Handle               root{};
Nodes                n{};
optional<bool>       shown_on{};
TextField            password{};
string               prompt_ssid{}; // network the password prompt is for; empty while it is closed
string               joining{};     // network last asked to join
bool                 has_scanned{};
size_t               used_rows{};
float                scroll_y{};
void (*on_back)(){};

using Utils::release;

bool upload(Handle image, string_view file, float size) {
	const float scale{Renderer::get_text_scale()};
	const int   side{max(1, static_cast<int>(lround(size * scale)))};
	const auto  path{format("{}/glyph-icons/{}.png", TIDE_RESOURCE_DIR, file)};
	const auto  px{Image::load_strip(path.c_str(), 1, side)};
	if(!px)
		return false;
	context->image(image).set_pixels(px->width_, px->height_, px->format_, px->data_, scale);
	return true;
}

Handle make_icon(Handle parent, string_view file, float size, const Color& tint) {
	const Handle h{context->create_image(parent, Object::ImageDesc{.frame_ = {.width_ = size, .height_ = size}})};
	context->set_size_mode(h, Object::Axis::Horizontal, Object::SizeMode::Fixed);
	context->set_size_mode(h, Object::Axis::Vertical, Object::SizeMode::Fixed);
	context->image(h).set_tint(tint);
	upload(h, file, size);
	return h;
}

Handle make_box(Handle parent, const Object::LayoutData& layout) {
	const Handle h{context->create_group(parent)};
	context->set_layout(h, layout);
	context->set_size_mode(h, Object::Axis::Horizontal, Object::SizeMode::Fit);
	context->set_size_mode(h, Object::Axis::Vertical, Object::SizeMode::Fit);
	return h;
}

Handle make_card(Handle parent, const Object::LayoutData& layout) {
	const Handle h{context->create_rect(parent, Object::RectDesc{.color_ = k_card, .radius_ = k_card_radius})};
	context->set_layout(h, layout);
	context->set_size_mode(h, Object::Axis::Horizontal, Object::SizeMode::Grow);
	context->set_size_mode(h, Object::Axis::Vertical, Object::SizeMode::Fit);
	context->set_clip(h, true);
	return h;
}

Handle make_label(Handle parent, string_view text) {
	const Handle h{Widgets::make_text(*context, parent, fonts.caption_font, k_dim)};
	context->text(h).set_text(text);
	return h;
}

string_view level_icon(int level) {
	switch(level) {
		case 3:
			return "wifi_3";
		case 2:
			return "wifi_2";
		default:
			return "wifi_1";
	}
}

int level_of(uint8_t strength) {
	if(strength >= 67)
		return 3;
	return strength >= 34 ? 2 : 1;
}

bool is_usable(Wifi::Status s) {
	return s != Wifi::Status::Unavailable && s != Wifi::Status::Off;
}

void set_track(bool is_on) {
	if(shown_on == is_on)
		return;
	shown_on = is_on;
	context->rect(n.track_).set_color(is_on ? k_accent : k_track_off);
	context->set_layout(n.track_,
		{.padding_ = Object::Insets::all((k_track_h - k_knob) / 2.f),
		 .align_   = Object::Alignment::Center,
		 .justify_ = is_on ? Object::Justify::End : Object::Justify::Start,});
}

void update_current(const Wifi::State& st) {
	const bool has_current{!st.ssid.empty()
		&& (st.status == Wifi::Status::Connected || st.status == Wifi::Status::Connecting)};
	context->set_visible(n.current_label_, has_current);
	context->set_visible(n.current_card_, has_current);
	if(!has_current)
		return;
	context->text(n.current_name_).set_text(Widgets::elide(st.ssid, fonts.label_font, k_text_max));
	context->text(n.current_status_)
		.set_text(st.status == Wifi::Status::Connected ? "Connected" : "Connecting…");
}

string_view describe(Wifi::Error e) {
	switch(e) {
		case Wifi::Error::None:
			return {};
		case Wifi::Error::Denied:
			return "Permission denied";
		case Wifi::Error::WrongPassword:
			return "Incorrect password";
		case Wifi::Error::NotFound:
			return "Network is out of range";
		case Wifi::Error::Unsupported:
			return "This network needs a saved profile";
		case Wifi::Error::Failed:
			return "Could not connect";
	}
	return {};
}

void show_message(string_view text) {
	context->set_visible(n.message_, !text.empty());
	context->text(n.message_).set_text(text);
}

float list_height(size_t rows) {
	return static_cast<float>(rows) * k_row_h + 2.f * k_list_pad;
}

void apply_scroll() {
	const float view{list_height(min(used_rows, k_visible_rows))};
	scroll_y = clamp(scroll_y, 0.f, list_height(used_rows) - view);
	context->set_prop(n.others_card_, Prop::H, view);
	context->set_pos(n.list_, 0.f, -scroll_y);
}

void on_scroll(const Object::Event& e) {
	scroll_y += e.dy_;
	apply_scroll();
	Island::request_redraw(true);
}

void update_rows(bool is_on) {
	size_t used{};
	if(is_on) {
		for(const Wifi::Network& net : Wifi::get_networks()) {
			if(used == k_rows)
				break;
			if(net.is_active || net.ssid.empty())
				continue;
			Row& r{n.rows_[used++]};
			if(r.ssid != net.ssid) {
				r.ssid = net.ssid;
				context->text(r.name).set_text(Widgets::elide(r.ssid, fonts.label_font, k_text_max));
			}
			const int level{level_of(net.strength)};
			if(r.level != level) {
				r.level = level;
				upload(r.icon, level_icon(level), k_icon);
			}
			// Other secured networks need a saved profile; joining them reports that.
			r.needs_password = net.security == Wifi::Security::Personal && !net.is_saved;
			context->set_visible(r.lock, net.security != Wifi::Security::Open && !net.is_saved);
			context->set_visible(r.box, true);
		}
	}
	for(size_t i{used}; i < k_rows; ++i) {
		context->set_visible(n.rows_[i].box, false);
		release(n.rows_[i].ssid);
	}
	used_rows = used;
	apply_scroll();
	context->set_visible(n.others_header_, is_on && prompt_ssid.empty());
	context->set_visible(n.others_card_, used > 0 && prompt_ssid.empty());
}

void update_scan() {
	const bool is_scanning{Wifi::get_state().is_scanning};
	context->set_visible(n.scan_icon_, !is_scanning);
	context->set_visible(n.scan_text_, is_scanning);
}

void close_prompt() {
	password.stop();
	release(prompt_ssid);
	context->set_visible(n.prompt_, false);
	show_message({});
}

void cancel_prompt() {
	close_prompt();
	update_rows(shown_on.value_or(false));
}

void join(string_view ssid, string_view pass) {
	joining = ssid;
	show_message(Wifi::connect(ssid, pass) ? string_view{} : describe(Wifi::get_error()));
}

void on_password(string_view pass) {
	if(!pass.empty())
		join(prompt_ssid, pass);
}

void open_prompt(string_view ssid) {
	prompt_ssid = ssid;
	context->text(n.prompt_label_)
		.set_text(Widgets::elide(format("Password for {}", ssid), fonts.caption_font, k_width - 2.f * k_padding));
	context->set_visible(n.prompt_, true);
	password.start(*context,
		n.prompt_,
		{
			.font_        = fonts.label_font,
			.placeholder_ = "Password",
			.width_       = k_width - 2.f * k_padding,
			.is_password_ = true,
			.max_length_  = k_max_password,
			.on_submit_   = on_password,
			.on_cancel_   = cancel_prompt,
		});
	update_rows(true);
}

void refresh() {
	const Wifi::State st{Wifi::get_state()};
	const bool        is_on{is_usable(st.status)};
	const bool        has_joined{st.status == Wifi::Status::Connected && !joining.empty() && st.ssid == joining};
	if(!is_on || has_joined) {
		close_prompt();
		release(joining);
	}
	set_track(is_on);
	update_current(st);
	update_rows(is_on);
	update_scan();
}

void on_wifi(Wifi::Update u) {
	if(!n.content_)
		return;
	const Wifi::Error error{Wifi::get_error()};
	refresh();
	if(Wifi::has_flag(u, Wifi::Update::Error)) {
		// A saved password the network no longer accepts can only be replaced by asking for it.
		if(error == Wifi::Error::WrongPassword && prompt_ssid.empty() && !joining.empty())
			open_prompt(joining);
		show_message(describe(error));
	}
	// The daemon answers only after start(), so the first scan waits for a usable device.
	if(!has_scanned && is_usable(Wifi::get_state().status)) {
		has_scanned = Wifi::scan();
		update_scan();
	}
	Island::request_redraw(true);
}

void on_back_click([[maybe_unused]] const Object::Event& e) {
	if(!prompt_ssid.empty()) {
		cancel_prompt();
		Island::request_redraw(true);
		return;
	}
	if(on_back)
		on_back();
}

void on_toggle_click([[maybe_unused]] const Object::Event& e) {
	// The radio answers through on_wifi.
	if(Wifi::get_state().status != Wifi::Status::Unavailable)
		Wifi::set_enabled(!shown_on.value_or(false));
}

void on_scan_click([[maybe_unused]] const Object::Event& e) {
	if(Wifi::get_state().is_scanning || !Wifi::scan())
		return;
	update_scan();
	Island::request_redraw(true);
}

void on_row_click(const Object::Event& e) {
	const Row& r{n.rows_[e.tag_]};
	if(r.ssid.empty())
		return;
	// Copied: opening the prompt or joining may refresh the rows.
	const string ssid{r.ssid};
	if(r.needs_password) {
		show_message({});
		open_prompt(ssid);
	} else {
		join(ssid, {});
	}
	Island::request_redraw(true);
}

void build_header() {
	const Handle header{make_box(n.content_, {.align_ = Object::Alignment::Center, .justify_ = Object::Justify::SpaceBetween})};
	context->set_size_mode(header, Object::Axis::Horizontal, Object::SizeMode::Grow);

	const Handle left{make_box(header, {.spacing_ = 12.f, .align_ = Object::Alignment::Center})};
	const Handle back{context->create_rect(left,
		Object::RectDesc{.frame_ = {.width_ = k_back, .height_ = k_back}, .color_ = k_card, .radius_ = k_back / 2.f})};
	context->set_layout(back, {.align_ = Object::Alignment::Center, .justify_ = Object::Justify::Center});
	context->on_click(back, on_back_click);
	const Handle chevron{make_icon(back, "chevron", 14.f, Color::k_white)};
	context->image(chevron).set_uv({.u0_ = 1.f, .v0_ = 0.f, .u1_ = 0.f, .v1_ = 1.f});
	context->text(Widgets::make_text(*context, left, fonts.major_font, Color::k_white)).set_text("Wi-Fi");

	n.track_ = context->create_rect(header,
		Object::RectDesc{.frame_ = {.width_ = k_track_w, .height_ = k_track_h}, .color_ = k_track_off, .radius_ = k_track_h / 2.f});
	context->on_click(n.track_, on_toggle_click);
	context->create_rect(n.track_,
		Object::RectDesc{.frame_ = {.width_ = k_knob, .height_ = k_knob}, .color_ = Color::k_white, .radius_ = k_knob / 2.f});
}

void build_current() {
	n.current_label_ = make_label(n.content_, "Current Network");
	n.current_card_  = make_card(n.content_,
		{.padding_ = Object::Insets::all(12.f), .spacing_ = 12.f, .align_ = Object::Alignment::Center});

	const Handle badge{context->create_rect(n.current_card_,
		Object::RectDesc{.frame_ = {.width_ = k_badge, .height_ = k_badge}, .color_ = k_accent, .radius_ = k_badge / 2.f})};
	context->set_layout(badge, {.align_ = Object::Alignment::Center, .justify_ = Object::Justify::Center});
	make_icon(badge, "wifi_3", k_icon, Color::k_white);

	const Handle text{make_box(n.current_card_, {.spacing_ = 2.f, .dir_ = Object::Direction::Column})};
	context->set_size_mode(text, Object::Axis::Horizontal, Object::SizeMode::Grow);
	n.current_name_   = Widgets::make_text(*context, text, fonts.label_font, Color::k_white);
	n.current_status_ = Widgets::make_text(*context, text, fonts.caption_font, k_dim);

	make_icon(n.current_card_, "check", k_mark, k_accent);
}

void build_others() {
	n.others_header_ =
		make_box(n.content_, {.align_ = Object::Alignment::Center, .justify_ = Object::Justify::SpaceBetween});
	context->set_size_mode(n.others_header_, Object::Axis::Horizontal, Object::SizeMode::Grow);
	make_label(n.others_header_, "Other Networks");

	const Handle scan{context->create_group(n.others_header_, {.height_ = k_scan})};
	context->set_layout(scan, {.padding_ = Object::Insets::xy(6.f, 0.f), .align_ = Object::Alignment::Center});
	context->set_size_mode(scan, Object::Axis::Horizontal, Object::SizeMode::Fit);
	context->on_click(scan, on_scan_click);
	n.scan_icon_ = make_icon(scan, "refresh", k_mark, k_dim);
	n.scan_text_ = make_label(scan, "Scanning…");

	// No layout on the card: it would put the list back at the top each time it runs.
	n.others_card_ = context->create_rect(n.content_, Object::RectDesc{.color_ = k_card, .radius_ = k_card_radius});
	context->set_size_mode(n.others_card_, Object::Axis::Horizontal, Object::SizeMode::Grow);
	context->set_clip(n.others_card_, true);
	context->on(n.others_card_, Object::EventType::Scroll, on_scroll);

	n.list_ = context->create_group(n.others_card_, {.width_ = k_list_width});
	context->set_layout(n.list_,
		{.padding_ = Object::Insets::xy(12.f, k_list_pad), .dir_ = Object::Direction::Column});
	context->set_size_mode(n.list_, Object::Axis::Vertical, Object::SizeMode::Fit);

	for(size_t i{}; i < k_rows; ++i) {
		Row& r{n.rows_[i]};
		r.box = context->create_group(n.list_, {.height_ = k_row_h});
		context->set_layout(r.box, {.spacing_ = 12.f, .align_ = Object::Alignment::Center});
		context->set_size_mode(r.box, Object::Axis::Horizontal, Object::SizeMode::Grow);
		context->set_size_mode(r.box, Object::Axis::Vertical, Object::SizeMode::Fixed);
		context->set_tag(r.box, static_cast<uint32_t>(i));
		context->on_click(r.box, on_row_click);

		const Handle slot{context->create_group(r.box, {.width_ = k_badge, .height_ = k_badge})};
		context->set_layout(slot, {.align_ = Object::Alignment::Center, .justify_ = Object::Justify::Center});
		r.icon = make_icon(slot, "wifi_1", k_icon, Color::k_white);

		const Handle name_box{make_box(r.box, {})};
		context->set_size_mode(name_box, Object::Axis::Horizontal, Object::SizeMode::Grow);
		r.name = Widgets::make_text(*context, name_box, fonts.label_font, Color::k_white);
		r.lock = make_icon(r.box, "lock", k_mark, k_faint);
	}
}

void build_prompt() {
	n.prompt_ = make_box(n.content_, {.spacing_ = 8.f, .dir_ = Object::Direction::Column});
	n.prompt_label_ = make_label(n.prompt_, {});
	context->set_visible(n.prompt_, false);
	n.message_ = make_label(n.content_, {});
	context->text(n.message_).set_color(Color::k_white);
	context->set_visible(n.message_, false);
}

}

void CcWifi::start(Object::Context& ctx, Handle page, ControlCenter::Fonts arg_fonts, void (*arg_on_back)()) {
	context = &ctx;
	root    = page;
	fonts   = arg_fonts;
	on_back = arg_on_back;

	Wifi::start();
	Wifi::set_listener(on_wifi);

	n.content_ = ctx.create_group(page);
	ctx.set_layout(page, {});
	ctx.set_layout(n.content_,
		{.padding_ = Object::Insets::all(k_padding), .spacing_ = 8.f, .dir_ = Object::Direction::Column});
	ctx.set_size_mode(n.content_, Object::Axis::Horizontal, Object::SizeMode::Grow);
	ctx.set_size_mode(n.content_, Object::Axis::Vertical, Object::SizeMode::Grow);

	build_header();
	build_current();
	build_others();
	build_prompt();
	make_label(n.content_, "Network Settings…");

	refresh();
}

void CcWifi::stop() {
	if(!n.content_)
		return;
	Wifi::set_listener(nullptr);
	Wifi::stop();
	password.stop();
	release(prompt_ssid);
	release(joining);
	has_scanned = false;
	used_rows   = 0;
	scroll_y    = 0.f;
	context->destroy(n.content_);
	context->clear_layout(root);
	for(Row& r : n.rows_)
		release(r.ssid);
	n = {};
	shown_on.reset();
}
