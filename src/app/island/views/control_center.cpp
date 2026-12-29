#include "control_center.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "widgets.hpp"
#include "app/API.hpp"
#include "app/island/island.hpp"
#include "backend/timer.hpp"
#include "backend/bluetooth/bluetooth.hpp"
#include "backend/sysinfo/sysinfo.hpp"
#include "backend/wifi/wifi.hpp"
#include "graphics/image.hpp"
#include "graphics/renderer.hpp"
#include "scene/animation.hpp"
#include "utils/memory.hpp"

using namespace std;
using namespace std::chrono;
using Object::Handle;

namespace {

constexpr float k_padding{16.f};
constexpr float k_gap{10.f};
constexpr float k_icon{28.f};
constexpr Color k_dim{1.f, 1.f, 1.f, .6f};

constexpr float k_card_radius{22.f};
constexpr Color k_card{1.f, 1.f, 1.f, .1f};

constexpr float k_switch_padding{12.f};
constexpr float k_switch_size{36.f};
constexpr float k_switch_icon{22.f};
constexpr float k_chevron{14.f};

constexpr float k_grid_width{ControlCenter::k_width - 2.f * k_padding - k_gap};
constexpr float k_cell_weight{3.f};
constexpr float k_toggle_weight{2.f};
constexpr float k_switch_text_inset{2.f * k_switch_padding + k_switch_size + 10.f};
constexpr float k_cell_text_max{
	k_grid_width * k_cell_weight / (k_cell_weight + k_toggle_weight) - k_switch_text_inset - k_chevron - 8.f,};
constexpr float k_toggle_text_max{
	k_grid_width * k_toggle_weight / (k_cell_weight + k_toggle_weight) - k_switch_text_inset,};
constexpr Color k_switch_on{.04f, .5f, 1.f, 1.f};
constexpr Color k_switch_off{1.f, 1.f, 1.f, .16f};

constexpr float k_full_height{338.f};
constexpr float k_slider_card_height{66.f};
constexpr float k_slider_height{22.f};
constexpr float k_slider_width{ControlCenter::k_width - 2.f * k_padding - 2.f * k_switch_padding};
constexpr float k_slider_travel{k_slider_width - k_slider_height};
constexpr float k_slider_icon{20.f};
constexpr float k_scroll_range{300.f}; // scroll distance that covers the whole slider
constexpr float k_min_brightness{.01f};
constexpr Color k_slider_fill{.82f, .82f, .82f, 1.f};
constexpr Color k_slider_glyph{.3f, .3f, .3f, 1.f};

constexpr int  k_frames{30};
constexpr auto k_frame_time{16667us};
constexpr auto k_settle_time{300ms};

enum class Id : uint8_t {
	Wifi,
	Bluetooth,
	Mute,
	Night,
};

constexpr size_t k_switch_count{4};

struct Switch {
	Handle      bg{}, icon{}, minor{};
	string_view glyph;
	bool        is_on{};
	bool        is_glyph_on{}; // what the glyph shows; a muted bell is the slashed one
	int         frame{-1};     // -1 at rest
};

enum class SliderId : uint8_t {
	Display,
	Sound,
};

constexpr size_t k_slider_count{2};

enum class Glyph : uint8_t {
	L25,
	L50,
	L75,
	L100,
	Muted,
};

struct Slider {
	Handle          track{}, fill{}, knob{}, icon{}, value{};
	float           level{};
	float           grab{}; // pointer offset from the knob's center
	optional<int>   percent{};
	optional<Glyph> glyph{};
	bool            is_dragging{};
};

struct Nodes {
	Handle content_{};
	Handle header_{};
	Handle time_{},         date_{};
	Handle battery_icon_{}, battery_num_{};

	array<Switch, k_switch_count> switches_{};
	array<Slider, k_slider_count> sliders_{};
};

optional<ControlCenter::Fonts> fonts{}; // loaded while the page is open
optional<Text::Font>           minor_font{};
Object::Context*               context{};
Handle                         root{};
Nodes                          n{};
string                         last_time{}, last_date{}, last_battery{}, last_ssid{}, last_bt{};
optional<bool>                 shown_plugged{};
optional<Wifi::Status>         shown_wifi{};
optional<Bluetooth::Status>    shown_bt{};
Timer::EventHandle             next_tick{}, frame_timer{}, settle_timer{};

void (*on_wifi_clicked)(){};

void (*on_bt_clicked)(){};

Switch& get(Id id) {
	return n.switches_[to_underlying(id)];
}

Slider& get(SliderId id) {
	return n.sliders_[to_underlying(id)];
}

string format_date() {
	const auto local{current_zone()->to_local(system_clock::now())};
	return format("{:%a, %b %d}", local);
}

void set_cached(Handle h, string& cache, string s) {
	if(s == cache)
		return;
	cache = std::move(s);
	context->text(h).set_text(cache);
}

using Utils::release;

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
	context->set_size_mode(h, Object::Axis::Vertical, Object::SizeMode::Grow);
	// The page grows open around its content, so text would spill past the card meanwhile.
	context->set_clip(h, true);
	return h;
}

bool upload(Handle image, string_view file, int frames, float size) {
	const float scale{Renderer::get_text_scale()};
	const int   side{max(1, static_cast<int>(lround(size * scale)))};
	const auto  path{format("{}/{}.png", TIDE_RESOURCE_DIR, file)};
	const auto  px{Image::load_strip(path.c_str(), frames, side)};
	if(!px)
		return false;
	context->image(image).set_pixels(px->width_, px->height_, px->format_, px->data_, scale);
	return true;
}

bool load_glyph(const Switch& s, string_view state, int frames) {
	return upload(s.icon, format("glyph-icons/{}_{}", s.glyph, state), frames, k_switch_icon);
}

Handle make_icon(Handle parent, float size) {
	const Handle h{context->create_image(parent, Object::ImageDesc{.frame_ = {.width_ = size, .height_ = size}})};
	context->set_size_mode(h, Object::Axis::Horizontal, Object::SizeMode::Fixed);
	context->set_size_mode(h, Object::Axis::Vertical, Object::SizeMode::Fixed);
	return h;
}

void rest_glyph(Switch& s) {
	s.frame = -1;
	if(load_glyph(s, s.is_glyph_on ? "on" : "off", 1))
		context->image(s.icon).set_uv({});
}

void show_frame(const Switch& s) {
	constexpr float k_width{1.f / k_frames};
	context->image(s.icon).set_uv({.u0_ = static_cast<float>(s.frame) * k_width,
	                               .v0_ = 0.f,
	                               .u1_ = static_cast<float>(s.frame + 1) * k_width,
	                               .v1_ = 1.f,});
}

void on_frame() {
	frame_timer = {};
	bool is_playing{};
	for(Switch& s : n.switches_) {
		if(s.frame < 0)
			continue;
		if(++s.frame < k_frames) {
			show_frame(s);
			is_playing = true;
		} else {
			rest_glyph(s);
		}
	}
	if(is_playing)
		frame_timer = Api::push_event(k_frame_time, on_frame, 0.f);
	Island::request_redraw(true);
}

void play_glyph(Switch& s, bool is_glyph_on) {
	if(s.is_glyph_on == is_glyph_on)
		return;
	s.is_glyph_on = is_glyph_on;
	if(!load_glyph(s, is_glyph_on ? "turn_on" : "turn_off", k_frames)) {
		rest_glyph(s);
		return;
	}
	s.frame = 0;
	show_frame(s);
	if(!Timer::is_pending(frame_timer))
		frame_timer = Api::push_event(k_frame_time, on_frame, 0.f);
}

void set_switch(Id id, bool is_on, bool should_animate) {
	Switch& s{get(id)};
	s.is_on = is_on;
	context->rect(s.bg).set_color(is_on ? k_switch_on : k_switch_off);
	const bool is_glyph_on{id == Id::Mute ? !is_on : is_on};
	if(should_animate) {
		play_glyph(s, is_glyph_on);
	} else {
		s.is_glyph_on = is_glyph_on;
		rest_glyph(s);
	}
}

void set_toggle(Id id, bool is_on, bool should_animate) {
	set_switch(id, is_on, should_animate);
	context->text(get(id).minor).set_text(is_on ? "On" : "Off");
}

void update_wifi(bool should_animate) {
	const Wifi::State st{Wifi::get_state()};
	if(shown_wifi != st.status) {
		shown_wifi = st.status;
		set_switch(Id::Wifi, st.status != Wifi::Status::Unavailable && st.status != Wifi::Status::Off, should_animate);
	}
	string_view text{};
	switch(st.status) {
		case Wifi::Status::Unavailable:
			text = "Unavailable";
			break;
		case Wifi::Status::Off:
			text = "Off";
			break;
		case Wifi::Status::Disconnected:
			text = "Not Connected";
			break;
		case Wifi::Status::Connecting:
		case Wifi::Status::Connected:
			text = st.ssid;
			break;
	}
	if(text != last_ssid) {
		last_ssid = text;
		context->text(get(Id::Wifi).minor).set_text(Widgets::elide(text, fonts->caption_font, k_cell_text_max));
	}
}

void on_wifi(Wifi::Update u) {
	if(!n.content_ || !Wifi::has_flag(u, Wifi::Update::State))
		return;
	update_wifi(true);
	Island::request_redraw(true);
}

void update_bt(bool should_animate) {
	const Bluetooth::State st{Bluetooth::get_state()};
	if(shown_bt != st.status) {
		shown_bt = st.status;
		set_switch(Id::Bluetooth, st.status == Bluetooth::Status::On, should_animate);
	}
	string_view text{};
	switch(st.status) {
		case Bluetooth::Status::Unavailable:
			text = "Unavailable";
			break;
		case Bluetooth::Status::Off:
			text = "Off";
			break;
		case Bluetooth::Status::On: {
			const span<const Bluetooth::Device> devices{Bluetooth::get_devices()};
			text = !devices.empty() && devices.front().is_connected ? devices.front().name : "Not Connected";
			break;
		}
	}
	if(text != last_bt) {
		last_bt = text;
		context->text(get(Id::Bluetooth).minor).set_text(Widgets::elide(text, fonts->caption_font, k_cell_text_max));
	}
}

void on_bt(Bluetooth::Update u) {
	if(!n.content_ || !Bluetooth::has_flag(u, Bluetooth::Update::State | Bluetooth::Update::Devices))
		return;
	update_bt(true);
	Island::request_redraw(true);
}

void on_switch_click(const Object::Event& e) {
	const auto    id{static_cast<Id>(e.tag_)};
	Switch const& s{get(id)};
	switch(id) {
		case Id::Wifi:
			// The radio answers through on_wifi; nothing to show until it does.
			if(shown_wifi != Wifi::Status::Unavailable)
				Wifi::set_enabled(!s.is_on);
			return;
		case Id::Bluetooth:
			if(shown_bt != Bluetooth::Status::Unavailable)
				Bluetooth::set_enabled(!s.is_on);
			return;
		case Id::Mute:
		case Id::Night:
			set_toggle(id, !s.is_on, true);
			break;
	}
	Island::request_redraw(true);
}

void on_row_click(const Object::Event& e) {
	const auto cb{static_cast<Id>(e.tag_) == Id::Wifi ? on_wifi_clicked : on_bt_clicked};
	if(cb)
		cb();
}

void make_switch(Handle parent, Id id, string_view glyph, string_view title, float text_max) {
	Switch& s{get(id)};
	s.glyph = glyph;

	const Handle row{make_box(parent, {.spacing_ = 10.f, .align_ = Object::Alignment::Center})};

	s.bg = context->create_rect(row,
		Object::RectDesc{
			.frame_  = {.width_ = k_switch_size, .height_ = k_switch_size},
			.color_  = k_switch_off,
			.radius_ = k_switch_size / 2.f,
		});
	context->set_layout(s.bg, {.align_ = Object::Alignment::Center, .justify_ = Object::Justify::Center});
	context->set_tag(s.bg, to_underlying(id));
	context->on_click(s.bg, on_switch_click);

	s.icon = make_icon(s.bg, k_switch_icon);

	const Handle text{make_box(row, {.spacing_ = 2.f, .dir_ = Object::Direction::Column})};
	context->text(Widgets::make_text(*context, text, fonts->label_font, Color::k_white))
		.set_text(Widgets::elide(title, fonts->label_font, text_max));
	s.minor = Widgets::make_text(*context, text, fonts->caption_font, k_dim);
}

void make_cell(Handle card, Id id, string_view glyph, string_view title) {
	const Handle row{make_box(card, {.align_ = Object::Alignment::Center, .justify_ = Object::Justify::SpaceBetween})};
	context->set_size_mode(row, Object::Axis::Horizontal, Object::SizeMode::Grow);
	context->set_tag(row, to_underlying(id));
	context->on_click(row, on_row_click);
	make_switch(row, id, glyph, title, k_cell_text_max);
	const Handle chevron{make_icon(row, k_chevron)};
	context->image(chevron).set_tint(k_dim);
	upload(chevron, "glyph-icons/chevron", 1, k_chevron);
}

void make_toggle(Handle parent, Id id, string_view glyph, string_view title) {
	const Handle card{make_card(parent,
		{.padding_ = Object::Insets::xy(k_switch_padding, 0.f), .align_ = Object::Alignment::Center}),};
	make_switch(card, id, glyph, title, k_toggle_text_max);
	set_toggle(id, false, false);
}

int to_percent(float level) {
	return static_cast<int>(lround(level * 100.f));
}

Glyph glyph_of(SliderId id, float level, bool is_muted) {
	if(id == SliderId::Sound && (is_muted || to_percent(level) == 0))
		return Glyph::Muted;
	return static_cast<Glyph>(clamp(static_cast<int>(ceil(level * 4.f - 1e-3f)), 1, 4) - 1);
}

void show_glyph(SliderId id, Glyph glyph) {
	Slider& s{get(id)};
	if(s.glyph == glyph)
		return;
	s.glyph = glyph;
	if(glyph == Glyph::Muted) {
		constexpr float k_last{static_cast<float>(k_frames - 1) / k_frames};
		if(upload(s.icon, "volume-icons/mute/volume-mute", k_frames, k_slider_icon))
			context->image(s.icon).set_uv({.u0_ = k_last, .v0_ = 0.f, .u1_ = 1.f, .v1_ = 1.f});
		return;
	}
	const string_view name{id == SliderId::Sound ? "volume" : "brightness"};
	const int         step{(to_underlying(glyph) + 1) * 25};
	if(upload(s.icon, format("{0}-icons/static/{0}-{1}", name, step), 1, k_slider_icon))
		context->image(s.icon).set_uv({});
}

void slide_to(Handle h, Prop p, float value, bool should_animate) {
	if(should_animate) {
		context->animate(
			Object::TAnimDesc{.h_ = h, .to_ = value, .t_ = Timings::k_quick, .delay_ = 0.f, .p_ = p, .on_done_ = {}});
		return;
	}
	context->cancel_animation(h, p);
	context->set_prop(h, p, value);
}

void show_level(SliderId id, float level, bool is_muted, bool should_animate) {
	Slider& s{get(id)};
	s.level = clamp(level, 0.f, 1.f);
	const float x{s.level * k_slider_travel};
	slide_to(s.knob, Prop::X, x, should_animate);
	slide_to(s.fill, Prop::W, x + k_slider_height, should_animate);
	show_glyph(id, glyph_of(id, level, is_muted));
	if(const int percent{to_percent(level)}; s.percent != percent) {
		s.percent = percent;
		context->text(s.value).set_text(format("{}%", percent));
	}
}

void sync_slider(SliderId id, bool should_animate) {
	if(!get(id).knob || get(id).is_dragging || Timer::is_pending(settle_timer))
		return;
	if(id == SliderId::Sound) {
		if(const auto v{SysInfo::get_volume()})
			show_level(id, v->level_, v->is_muted_, should_animate);
	} else if(const auto b{SysInfo::get_brightness()}) {
		show_level(id, *b, false, should_animate);
	}
}

void on_settled() {
	settle_timer = {};
	sync_slider(SliderId::Display, true);
	sync_slider(SliderId::Sound, true);
	Island::request_redraw(true);
}

void restart_settle() {
	Api::cancel_event(settle_timer);
	settle_timer = Api::push_event(k_settle_time, on_settled, 0.f);
}

void change_level(SliderId id, float level, bool should_animate) {
	const bool is_sound{id == SliderId::Sound};
	if(is_sound ? !SysInfo::get_volume() : !SysInfo::get_brightness())
		return;
	const auto before{get(id).percent};
	level = clamp(level, is_sound ? 0.f : k_min_brightness, 1.f);
	show_level(id, level, false, should_animate);
	Island::request_redraw(true);
	const int percent{to_percent(level)};
	if(before == percent)
		return;
	const float rounded{static_cast<float>(percent) / 100.f};
	if(is_sound)
		SysInfo::set_volume(rounded);
	else
		SysInfo::set_brightness(rounded);
}

void on_slider(const Object::Event& e) {
	const auto  id{static_cast<SliderId>(e.tag_)};
	Slider&     s{get(id)};
	const float at{e.x_ - context->get_absolute_frame(s.track).x_ - k_slider_height * .5f};
	switch(e.type_) {
		case Object::EventType::Press:
			if(e.button_ != Object::Button::Left)
				return;
			s.is_dragging = true;
			s.grab        = at - s.level * k_slider_travel;
			if(abs(s.grab) <= k_slider_height * .5f)
				return;
			s.grab = 0.f;
			change_level(id, at / k_slider_travel, true);
			return;
		case Object::EventType::DragStart:
		case Object::EventType::Drag:
			if(s.is_dragging)
				change_level(id, (at - s.grab) / k_slider_travel, false);
			return;
		case Object::EventType::Release:
		case Object::EventType::DragEnd:
		case Object::EventType::HoverLeave: // all a cancelled press leaves behind
			if(exchange(s.is_dragging, false))
				restart_settle();
			return;
		default:
			return;
	}
}

void on_slider_scroll(const Object::Event& e) {
	const auto id{static_cast<SliderId>(e.tag_)};
	if(get(id).is_dragging)
		return;
	restart_settle();
	change_level(id, get(id).level - e.dy_ / k_scroll_range, false);
}

void on_sysinfo(SysInfo::Update u) {
	if(!n.content_)
		return;
	if(SysInfo::has_flag(u, SysInfo::Update::Brightness))
		sync_slider(SliderId::Display, true);
	if(SysInfo::has_flag(u, SysInfo::Update::Volume))
		sync_slider(SliderId::Sound, true);
	Island::request_redraw(true);
}

void make_slider(Handle parent, SliderId id, string_view title) {
	Slider&      s{get(id)};
	const Handle card{make_card(parent,
		{.padding_ = Object::Insets::xy(k_switch_padding, 10.f),
		 .dir_     = Object::Direction::Column,
		 .justify_ = Object::Justify::SpaceBetween,}),};
	context->set_size_mode(card, Object::Axis::Vertical, Object::SizeMode::Fixed);
	context->set_size(card, 0.f, k_slider_card_height);
	// Clickable so that a near miss does not reach the island and close the page.
	context->set_clickable(card, true);
	context->set_tag(card, to_underlying(id));
	context->on(card, Object::EventType::Scroll, on_slider_scroll);

	const Handle header{
		make_box(card, {.align_ = Object::Alignment::Baseline, .justify_ = Object::Justify::SpaceBetween}),};
	context->set_size_mode(header, Object::Axis::Horizontal, Object::SizeMode::Grow);
	context->text(Widgets::make_text(*context, header, fonts->label_font, Color::k_white)).set_text(title);
	s.value = Widgets::make_text(*context, header, *minor_font, k_dim);

	constexpr float k_radius{k_slider_height * .5f};
	const Frame     frame{.x_ = 0.f, .y_ = 0.f, .width_ = k_slider_width, .height_ = k_slider_height};
	const Frame     square{.x_ = 0.f, .y_ = 0.f, .width_ = k_slider_height, .height_ = k_slider_height};
	s.track = context->create_rect(card, Object::RectDesc{.frame_ = frame, .color_ = k_switch_off, .radius_ = k_radius});
	context->set_tag(s.track, to_underlying(id));
	context->on(s.track,
		Object::EventType::Press | Object::EventType::Release | Object::EventType::DragStart | Object::EventType::Drag |
			Object::EventType::DragEnd | Object::EventType::HoverLeave,
		on_slider);
	s.fill = context->create_rect(s.track,
		Object::RectDesc{.frame_ = square, .color_ = k_slider_fill, .radius_ = k_radius});
	s.knob = context->create_rect(s.track,
		Object::RectDesc{.frame_ = square, .color_ = Color::k_white, .radius_ = k_radius});
	s.icon = make_icon(s.track, k_slider_icon);
	// The drawings sit below the middle of their 64px cells.
	const float art_center{id == SliderId::Sound ? 35.5f / 64.f : 38.f / 64.f};
	context->set_pos(s.icon, 3.f, k_slider_height * .5f - k_slider_icon * art_center);
	context->image(s.icon).set_tint(k_slider_glyph);
	sync_slider(id, false);
}

void update_header() {
	set_cached(n.time_, last_time, Widgets::format_time());
	set_cached(n.date_, last_date, format_date());
	const auto p{SysInfo::get_power()};
	if(!p || !p->battery_)
		return;
	set_cached(n.battery_num_, last_battery, format("{}%", *p->battery_));
	if(shown_plugged == p->is_plugged_)
		return;
	shown_plugged = p->is_plugged_;
	context->image(n.battery_icon_)
		.set_image(p->is_plugged_
			? TIDE_RESOURCE_DIR "/charging-icons/static/battery-charging.png"
			: TIDE_RESOURCE_DIR "/charging-icons/static/battery.png");
}

void on_tick() {
	next_tick = {};
	if(!n.header_)
		return;
	update_header();
	const auto now{system_clock::now()};
	next_tick = Api::push_event(duration_cast<microseconds>(floor<minutes>(now) + minutes{1} - now), on_tick, 0);
}

void build_header() {
	n.header_ = make_box(n.content_,
	{.dir_     = Object::Direction::Row, .align_ = Object::Alignment::Center,
	 .justify_ = Object::Justify::SpaceBetween,});
	context->set_size_mode(n.header_, Object::Axis::Horizontal, Object::SizeMode::Grow);

	const Handle left{make_box(n.header_, {.spacing_ = 6.f, .align_ = Object::Alignment::Baseline})};
	n.time_ = Widgets::make_text(*context, left, fonts->major_font, Color::k_white);
	n.date_ = Widgets::make_text(*context, left, *minor_font, k_dim);

	const Handle right{
		make_box(n.header_, {.spacing_ = 2.f, .align_ = Object::Alignment::Center, .justify_ = Object::Justify::End}),};
	n.battery_num_  = Widgets::make_text(*context, right, fonts->major_font, Color::k_white);
	n.battery_icon_ = context->create_image(right,
		Object::ImageDesc{.frame_ = {.x_ = 0.f, .y_ = 0.f, .width_ = k_icon, .height_ = k_icon}});
	context->set_size_mode(n.battery_icon_, Object::Axis::Horizontal, Object::SizeMode::Fixed);
	context->set_size_mode(n.battery_icon_, Object::Axis::Vertical, Object::SizeMode::Fixed);
}

void build_switches() {
	const Handle grid{make_box(n.content_, {.spacing_ = k_gap})};
	context->set_size_mode(grid, Object::Axis::Horizontal, Object::SizeMode::Grow);

	const Handle card{make_card(grid,
		{.padding_ = Object::Insets::all(k_switch_padding), .spacing_ = 16.f, .dir_ = Object::Direction::Column}),};
	context->set_size_mode(card, Object::Axis::Vertical, Object::SizeMode::Fit);
	context->set_grow(card, Object::Axis::Horizontal, {.weight_ = k_cell_weight});
	make_cell(card, Id::Wifi, "wifi", "Wi-Fi");
	make_cell(card, Id::Bluetooth, "bt", "Bluetooth");
	update_wifi(false);
	update_bt(false);

	const Handle toggles{make_box(grid, {.spacing_ = k_gap, .dir_ = Object::Direction::Column})};
	context->set_size_mode(toggles, Object::Axis::Horizontal, Object::SizeMode::Grow);
	context->set_size_mode(toggles, Object::Axis::Vertical, Object::SizeMode::Grow);
	context->set_grow(toggles, Object::Axis::Horizontal, {.weight_ = k_toggle_weight});
	make_toggle(toggles, Id::Mute, "bell", "Silent");
	make_toggle(toggles, Id::Night, "moon", "Night Mode");
}

void build_sliders() {
	const Handle column{make_box(n.content_, {.spacing_ = k_gap, .dir_ = Object::Direction::Column})};
	context->set_size_mode(column, Object::Axis::Horizontal, Object::SizeMode::Grow);
	if(SysInfo::get_brightness())
		make_slider(column, SliderId::Display, "Display");
	make_slider(column, SliderId::Sound, "Sound");
}

}

float ControlCenter::get_height() {
	return SysInfo::get_brightness() ? k_full_height : k_full_height - k_slider_card_height - k_gap;
}

void ControlCenter::start(Object::Context& ctx, Handle page, Callbacks callbacks) {
	context         = &ctx;
	root            = page;
	on_wifi_clicked = callbacks.on_wifi_clicked;
	on_bt_clicked   = callbacks.on_bt_clicked;
	fonts.emplace();
	minor_font.emplace(Widgets::k_font_family, 14, Text::Weight::Medium);

	Wifi::start();
	Wifi::set_listener(on_wifi);
	Bluetooth::start();
	Bluetooth::set_listener(on_bt);
	SysInfo::add_listener(on_sysinfo);

	n.content_ = ctx.create_group(page);
	ctx.set_layout(page, {});
	ctx.set_clip(page, true);
	ctx.set_layout(n.content_,
		{.padding_ = Object::Insets::all(k_padding), .spacing_ = 12.f, .dir_ = Object::Direction::Column});
	ctx.set_size_mode(n.content_, Object::Axis::Horizontal, Object::SizeMode::Grow);
	ctx.set_size_mode(n.content_, Object::Axis::Vertical, Object::SizeMode::Grow);

	build_header();
	build_switches();
	build_sliders();

	on_tick();
}

void ControlCenter::stop() {
	if(!n.content_)
		return;
	Wifi::set_listener(nullptr);
	Wifi::stop();
	Bluetooth::set_listener(nullptr);
	Bluetooth::stop();
	SysInfo::remove_listener(on_sysinfo);
	SysInfo::release_controls();
	Api::cancel_event(next_tick);
	Api::cancel_event(frame_timer);
	Api::cancel_event(settle_timer);
	next_tick    = {};
	frame_timer  = {};
	settle_timer = {};
	context->destroy(n.content_);
	context->clear_layout(root);
	context->set_clip(root, false);
	fonts.reset();
	minor_font.reset();
	n = {};
	release(last_time);
	release(last_date);
	release(last_battery);
	release(last_ssid);
	release(last_bt);
	shown_plugged.reset();
	shown_wifi.reset();
	shown_bt.reset();
}
