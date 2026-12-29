#include "cc_bt.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "widgets.hpp"
#include "app/island/island.hpp"
#include "backend/bluetooth/bluetooth.hpp"
#include "graphics/image.hpp"
#include "graphics/renderer.hpp"
#include "utils/memory.hpp"

using namespace std;
using Object::Handle;

namespace {

constexpr float k_width{440.f};
constexpr float k_padding{16.f};
constexpr Color k_card{1.f, 1.f, 1.f, .1f};
constexpr Color k_dim{1.f, 1.f, 1.f, .6f};
constexpr Color k_accent{.04f, .5f, 1.f, 1.f};
constexpr Color k_track_off{1.f, 1.f, 1.f, .16f};

constexpr float k_back{36.f};
constexpr float k_track_w{44.f};
constexpr float k_track_h{26.f};
constexpr float k_knob{22.f};
constexpr float k_slot{36.f};
constexpr float k_icon{20.f};
constexpr float k_mark{16.f};
constexpr float k_row_h{40.f};
constexpr float k_scan{24.f};

constexpr size_t k_rows{24};
constexpr size_t k_connected_rows{3}; // further connected devices go to the list
constexpr float  k_content{k_width - 2.f * k_padding};
constexpr float  k_note_width{84.f};
constexpr float  k_button_width{88.f};
constexpr float  k_button_height{26.f};
constexpr float  k_connected_max{k_content - k_slot - k_button_width - 24.f};
constexpr float  k_name_max{k_content - k_slot - k_note_width - 24.f};

struct Row {
	Handle                    box{},   icon{},     name{}, note{}, button{};
	string                    address, shown_name, shown_note;
	optional<Bluetooth::Kind> kind{};
};

struct Nodes {
	Handle content_{};
	Handle track_{};
	Handle connected_label_{}, message_{};
	Handle others_header_{},   viewport_{}, list_{}, scan_icon_{}, scan_text_{};

	array<Row, k_connected_rows> connected_{};
	array<Row, k_rows>           rows_{};
};

optional<ControlCenter::Fonts> fonts{}; // loaded while the page is open
Object::Context*               context{};
Handle                         root{};
Nodes                          n{};
optional<bool>                 shown_on{};
bool                           has_scanned{};
size_t                         used_rows{};
float                          scroll_y{};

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

Handle make_label(Handle parent, string_view text) {
	const Handle h{Widgets::make_text(*context, parent, fonts->caption_font, k_dim)};
	context->text(h).set_text(text);
	return h;
}

string_view kind_icon(Bluetooth::Kind kind) {
	switch(kind) {
		case Bluetooth::Kind::Other:
			return "bt_on";
		case Bluetooth::Kind::Headphones:
			return "headphones";
		case Bluetooth::Kind::Speaker:
			return "speaker";
		case Bluetooth::Kind::Keyboard:
			return "keyboard";
		case Bluetooth::Kind::Mouse:
			return "mouse";
		case Bluetooth::Kind::Gamepad:
			return "gamepad";
		case Bluetooth::Kind::Phone:
			return "phone";
		case Bluetooth::Kind::Computer:
			return "computer";
	}
	return "bt_on";
}

string_view describe(Bluetooth::Error e) {
	switch(e) {
		case Bluetooth::Error::None:
			return {};
		case Bluetooth::Error::Denied:
			return "Permission denied";
		case Bluetooth::Error::Blocked:
			return "Turned off by a hardware switch";
		case Bluetooth::Error::AuthFailed:
			return "Pairing failed";
		case Bluetooth::Error::NotFound:
			return "Device is out of range";
		case Bluetooth::Error::Failed:
			return "Request failed";
	}
	return {};
}

string connected_note(const Bluetooth::Device& d) {
	if(d.is_busy)
		return "Disconnecting…";
	return d.battery >= 0 ? format("Connected · {}%", d.battery) : "Connected";
}

string_view list_note(const Bluetooth::Device& d) {
	if(d.is_connected)
		return d.is_busy ? "Disconnecting…" : "Disconnect";
	if(d.is_busy)
		return d.is_paired ? "Connecting…" : "Pairing…";
	return d.is_paired ? "Paired" : "";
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

void show_message(string_view text) {
	context->set_visible(n.message_, !text.empty());
	context->text(n.message_).set_text(text);
}

void apply_scroll() {
	// The viewport takes whatever height the page leaves, which only layout knows.
	context->layout();
	const float list{static_cast<float>(used_rows) * k_row_h + k_padding};
	scroll_y = clamp(scroll_y, 0.f, max(0.f, list - context->get_frame(n.viewport_).height_));
	context->set_pos(n.list_, 0.f, -scroll_y);
}

void on_scroll(const Object::Event& e) {
	scroll_y += e.dy_;
	apply_scroll();
	Island::request_redraw(true);
}

void show_device(Row& r, const Bluetooth::Device& d, string_view note, float name_max) {
	r.address = d.address;
	if(r.shown_name != d.name) {
		r.shown_name = d.name;
		context->text(r.name).set_text(Widgets::elide(d.name, fonts->label_font, name_max));
	}
	if(r.shown_note != note) {
		r.shown_note = note;
		context->text(r.note).set_text(note);
	}
	if(r.kind != d.kind) {
		r.kind = d.kind;
		upload(r.icon, kind_icon(d.kind), k_icon);
	}
	context->set_visible(r.box, true);
}

void hide_from(span<Row> rows, size_t first) {
	for(Row& r : rows.subspan(first)) {
		context->set_visible(r.box, false);
		release(r.address);
	}
}

void update_devices(bool is_on) {
	size_t connected{};
	size_t used{};
	if(is_on) {
		for(const Bluetooth::Device& d : Bluetooth::get_devices()) {
			if(d.is_connected && connected < k_connected_rows) {
				Row& r{n.connected_[connected++]};
				show_device(r, d, connected_note(d), k_connected_max);
				context->set_visible(r.button, !d.is_busy);
			} else if(used < k_rows) {
				show_device(n.rows_[used++], d, list_note(d), k_name_max);
			}
		}
	}
	hide_from(n.connected_, connected);
	hide_from(n.rows_, used);
	used_rows = used;
	context->set_visible(n.connected_label_, connected > 0);
	context->set_visible(n.others_header_, is_on);
	context->set_visible(n.viewport_, used > 0);
	apply_scroll();
}

void refresh() {
	const Bluetooth::State st{Bluetooth::get_state()};
	const bool             is_on{st.status == Bluetooth::Status::On};
	set_track(is_on);
	update_devices(is_on);
	context->set_visible(n.scan_icon_, !st.is_scanning);
	context->set_visible(n.scan_text_, st.is_scanning);
}

// The backend also calls this from within its actions, not only from process().
void on_bt(Bluetooth::Update u) {
	if(!n.content_)
		return;
	if(Bluetooth::has_flag(u, Bluetooth::Update::Error))
		show_message(describe(Bluetooth::get_error()));
	refresh();
	// BlueZ answers only after start(), so the first scan waits for a powered adapter.
	if(!has_scanned && Bluetooth::get_state().status == Bluetooth::Status::On) {
		has_scanned = true;
		Bluetooth::refresh();
	}
	Island::request_redraw(true);
}

void on_back_click([[maybe_unused]] const Object::Event& e) {
	if(on_back)
		on_back();
}

void on_toggle_click([[maybe_unused]] const Object::Event& e) {
	show_message({});
	// The adapter answers through on_bt.
	Bluetooth::set_enabled(!shown_on.value_or(false));
	Island::request_redraw(true);
}

void on_scan_click([[maybe_unused]] const Object::Event& e) {
	if(Bluetooth::get_state().is_scanning)
		return;
	show_message({});
	Bluetooth::refresh();
	Island::request_redraw(true);
}

void on_row_click(const Object::Event& e) {
	const Row&   r{e.tag_ < k_rows ? n.rows_[e.tag_] : n.connected_[e.tag_ - k_rows]};
	// Copied: the action refreshes the rows before it returns.
	const string address{r.address};
	const auto   devices{Bluetooth::get_devices()};
	const auto   it{ranges::find(devices, address, &Bluetooth::Device::address)};
	if(it == devices.end() || it->is_busy)
		return;
	show_message({});
	if(it->is_connected)
		Bluetooth::disconnect(address);
	else
		Bluetooth::connect(address);
	Island::request_redraw(true);
}

void build_header() {
	const Handle header{
		make_box(n.content_, {.align_ = Object::Alignment::Center, .justify_ = Object::Justify::SpaceBetween})};
	context->set_size_mode(header, Object::Axis::Horizontal, Object::SizeMode::Grow);

	const Handle left{make_box(header, {.spacing_ = 12.f, .align_ = Object::Alignment::Center})};
	const Handle back{context->create_rect(left,
		Object::RectDesc{.frame_ = {.width_ = k_back, .height_ = k_back}, .color_ = k_card, .radius_ = k_back / 2.f})};
	context->set_layout(back, {.align_ = Object::Alignment::Center, .justify_ = Object::Justify::Center});
	context->on_click(back, on_back_click);
	const Handle chevron{make_icon(back, "chevron", 14.f, Color::k_white)};
	context->image(chevron).set_uv({.u0_ = 1.f, .v0_ = 0.f, .u1_ = 0.f, .v1_ = 1.f});
	context->text(Widgets::make_text(*context, left, fonts->major_font, Color::k_white)).set_text("Bluetooth");

	n.track_ = context->create_rect(header,
		Object::RectDesc{.frame_  = {.width_ = k_track_w, .height_ = k_track_h}, .color_ = k_track_off,
		                 .radius_ = k_track_h / 2.f});
	context->on_click(n.track_, on_toggle_click);
	context->create_rect(n.track_,
		Object::RectDesc{.frame_  = {.width_ = k_knob, .height_ = k_knob}, .color_ = Color::k_white,
		                 .radius_ = k_knob / 2.f});
}

void build_connected() {
	n.connected_label_ = make_label(n.content_, "Connected");
	for(size_t i{}; i < k_connected_rows; ++i) {
		Row& r{n.connected_[i]};
		r.box = make_box(n.content_,
			{.padding_ = Object::Insets::xy(0.f, 4.f), .spacing_ = 12.f, .align_ = Object::Alignment::Center});
		context->set_size_mode(r.box, Object::Axis::Horizontal, Object::SizeMode::Grow);
		// Only the button disconnects; the row just keeps clicks from reaching the island behind it.
		context->set_clickable(r.box, true);

		const Handle slot{context->create_group(r.box, {.width_ = k_slot, .height_ = k_slot})};
		context->set_layout(slot, {.align_ = Object::Alignment::Center, .justify_ = Object::Justify::Center});
		r.icon = make_icon(slot, "bt_on", k_icon, Color::k_white);

		const Handle text{make_box(r.box, {.spacing_ = 2.f, .dir_ = Object::Direction::Column})};
		context->set_size_mode(text, Object::Axis::Horizontal, Object::SizeMode::Grow);
		r.name = Widgets::make_text(*context, text, fonts->label_font, Color::k_white);
		r.note = Widgets::make_text(*context, text, fonts->caption_font, k_dim);

		r.button = context->create_rect(r.box,
			Object::RectDesc{
				.frame_  = {.width_ = k_button_width, .height_ = k_button_height},
				.color_  = k_card,
				.radius_ = k_button_height / 2.f,
			});
		context->set_layout(r.button, {.align_ = Object::Alignment::Center, .justify_ = Object::Justify::Center});
		context->set_tag(r.button, static_cast<uint32_t>(k_rows + i));
		context->on_click(r.button, on_row_click);
		context->text(Widgets::make_text(*context, r.button, fonts->caption_font, Color::k_white)).set_text("Disconnect");
	}
}

void build_others() {
	n.others_header_ =
		make_box(n.content_, {.align_ = Object::Alignment::Center, .justify_ = Object::Justify::SpaceBetween});
	context->set_size_mode(n.others_header_, Object::Axis::Horizontal, Object::SizeMode::Grow);
	make_label(n.others_header_, "Other Devices");

	const Handle scan{context->create_group(n.others_header_, {.height_ = k_scan})};
	context->set_layout(scan, {.padding_ = {.left_ = 12.f}, .align_ = Object::Alignment::Center});
	context->set_size_mode(scan, Object::Axis::Horizontal, Object::SizeMode::Fit);
	context->on_click(scan, on_scan_click);
	n.scan_icon_ = make_icon(scan, "refresh", k_mark, k_dim);
	n.scan_text_ = make_label(scan, "Scanning…");

	n.message_ = make_label(n.content_, {});
	context->text(n.message_).set_color(Color::k_white);
	context->set_visible(n.message_, false);

	// No layout on the viewport: it would put the list back at the top each time it runs.
	n.viewport_ = context->create_group(n.content_);
	context->set_size_mode(n.viewport_, Object::Axis::Horizontal, Object::SizeMode::Grow);
	context->set_size_mode(n.viewport_, Object::Axis::Vertical, Object::SizeMode::Grow);
	context->set_clip(n.viewport_, true);
	context->on(n.viewport_, Object::EventType::Scroll, on_scroll);

	n.list_ = context->create_group(n.viewport_, {.width_ = k_content});
	context->set_layout(n.list_, {.padding_ = {.bottom_ = k_padding}, .dir_ = Object::Direction::Column});
	context->set_size_mode(n.list_, Object::Axis::Vertical, Object::SizeMode::Fit);

	for(size_t i{}; i < k_rows; ++i) {
		Row& r{n.rows_[i]};
		r.box = context->create_group(n.list_, {.height_ = k_row_h});
		context->set_layout(r.box, {.spacing_ = 12.f, .align_ = Object::Alignment::Center});
		context->set_size_mode(r.box, Object::Axis::Horizontal, Object::SizeMode::Grow);
		context->set_size_mode(r.box, Object::Axis::Vertical, Object::SizeMode::Fixed);
		context->set_tag(r.box, static_cast<uint32_t>(i));
		context->on_click(r.box, on_row_click);

		const Handle slot{context->create_group(r.box, {.width_ = k_slot, .height_ = k_slot})};
		context->set_layout(slot, {.align_ = Object::Alignment::Center, .justify_ = Object::Justify::Center});
		r.icon = make_icon(slot, "bt_on", k_icon, Color::k_white);

		const Handle name_box{make_box(r.box, {})};
		context->set_size_mode(name_box, Object::Axis::Horizontal, Object::SizeMode::Grow);
		r.name = Widgets::make_text(*context, name_box, fonts->label_font, Color::k_white);
		r.note = Widgets::make_text(*context, r.box, fonts->caption_font, k_dim);
	}
}

}

void CcBT::start(Object::Context& ctx, Handle page, void (*arg_on_back)()) {
	context = &ctx;
	root    = page;
	on_back = arg_on_back;
	fonts.emplace();

	Bluetooth::start();
	Bluetooth::set_listener(on_bt);

	n.content_ = ctx.create_group(page);
	ctx.set_layout(page, {});
	ctx.set_layout(n.content_,
	{
		.padding_ = {.left_ = k_padding, .top_ = k_padding, .right_ = k_padding, .bottom_ = 0.f},
		.spacing_ = 8.f,
		.dir_     = Object::Direction::Column,
	});
	ctx.set_size_mode(n.content_, Object::Axis::Horizontal, Object::SizeMode::Grow);
	ctx.set_size_mode(n.content_, Object::Axis::Vertical, Object::SizeMode::Grow);

	build_header();
	build_connected();
	build_others();

	refresh();
}

void CcBT::stop() {
	if(!n.content_)
		return;
	Bluetooth::set_listener(nullptr);
	Bluetooth::stop();
	context->destroy(n.content_);
	context->clear_layout(root);
	fonts.reset();
	n = {};
	shown_on.reset();
	has_scanned = false;
	used_rows   = 0;
	scroll_y    = 0.f;
}
