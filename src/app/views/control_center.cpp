#include "control_center.hpp"

#include <chrono>
#include <format>
#include <optional>
#include <string>

#include "widgets.hpp"
#include "app/API.hpp"
#include "backend/timer.hpp"
#include "backend/sysinfo/sysinfo.hpp"

using namespace std;
using namespace std::chrono;
using Object::Handle;

namespace {

constexpr float k_padding{16.f};
constexpr float k_icon{28.f}; // the battery is wide and flat, so it needs a larger cell to read
constexpr Color k_dim{1.f, 1.f, 1.f, .6f};

constexpr float k_toggle_padding{10.f};
constexpr float k_toggle_size{40.f};
constexpr float k_toggle_icon{24.f};
constexpr Color k_toggle_color{.04f, .5f, 1.f, 1.f};

struct Cell {
	Handle cell{};
	Handle icon{}, icon_bg{}, button{};
	Handle major_text{}, minor_text{};
};

struct Nodes {
	Handle content_{};
	Handle header_{};
	Handle time_{},         date_{};
	Handle battery_icon_{}, battery_num_{};
	Cell   wifi_{},         bt{};

};

ControlCenter::Fonts fonts{};
Object::Context*     context{};
Handle               root{};
Nodes                n{};
string               last_time{}, last_date{}, last_battery{};
optional<bool>       shown_plugged{};
Timer::EventHandle   next_tick{};

void (*on_wifi_clicked)(){};

void (*on_bt_clicked)(){};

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

Handle make_box(Handle parent, const Object::LayoutData& layout) {
	const Handle h{context->create_group(parent)};
	context->set_layout(h, layout);
	context->set_size_mode(h, Object::Axis::Horizontal, Object::SizeMode::Fit);
	context->set_size_mode(h, Object::Axis::Vertical, Object::SizeMode::Fit);
	return h;
}

Cell make_cell(const Handle parent, const string_view icon, const string_view major_text, const string_view minor_text) {
	Cell cell{};

	cell.cell = make_box(parent,
	{
		.padding_ = {.left_ = k_toggle_padding, .right_ = k_toggle_padding},
		.dir_     = Object::Direction::Column,
		.align_   = Object::Alignment::Center,
		.justify_ = Object::Justify::Center,
	});

	cell.icon_bg = {context->create_rect(cell.cell,
		Object::RectDesc{
			.frame_  = {.width_ = k_toggle_size, .height_ = k_toggle_size},
			.color_  = k_toggle_color,
			.radius_ = k_toggle_size / 2.f,
		}),};
	context->set_layout(cell.icon_bg, {.align_ = Object::Alignment::Center, .justify_ = Object::Justify::Center});

	cell.icon = {context->create_image(cell.icon_bg,
		Object::ImageDesc{.frame_ = {.width_ = k_toggle_icon, .height_ = k_toggle_icon}}),};
	context->set_size_mode(cell.icon, Object::Axis::Horizontal, Object::SizeMode::Fixed);
	context->set_size_mode(cell.icon, Object::Axis::Vertical, Object::SizeMode::Fixed);
	context->image(cell.icon).set_image(icon);

	cell.major_text = context->create_text(cell.cell, {})

	return cell;
}

[[maybe_unused]] Handle make_toggle(Handle parent) {
	const Handle h{context->create_group(parent)};

	return h;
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
	n.time_ = Widgets::make_text(*context, left, fonts.major_font, Color::k_white);
	n.date_ = Widgets::make_text(*context, left, fonts.minor_font, k_dim);

	const Handle right{
		make_box(n.header_, {.spacing_ = 2.f, .align_ = Object::Alignment::Center, .justify_ = Object::Justify::End}),};
	n.battery_num_  = Widgets::make_text(*context, right, fonts.major_font, Color::k_white);
	n.battery_icon_ = context->create_image(right,
		Object::ImageDesc{.frame_ = {.x_ = 0.f, .y_ = 0.f, .width_ = k_icon, .height_ = k_icon}});
	context->set_size_mode(n.battery_icon_, Object::Axis::Horizontal, Object::SizeMode::Fixed);
	context->set_size_mode(n.battery_icon_, Object::Axis::Vertical, Object::SizeMode::Fixed);
}

void build_wifi_bt() {
	n.wifi_ = make_cell(n.content_, TIDE_RESOURCE_DIR "/charging-icons/static/battery-charging.png", "Wifi", "");
}

}

void ControlCenter::start(Object::Context& ctx, Handle page, Fonts arg_fonts, Callbacks callbacks) {
	context         = &ctx;
	root            = page;
	fonts           = arg_fonts;
	on_wifi_clicked = callbacks.on_wifi_clicked;
	on_bt_clicked   = callbacks.on_bt_clicked;

	n.content_ = ctx.create_group(page);
	ctx.set_layout(page, {});
	ctx.set_layout(n.content_,
		{.padding_ = Object::Insets::all(k_padding), .spacing_ = 12.f, .dir_ = Object::Direction::Column});
	ctx.set_size_mode(n.content_, Object::Axis::Horizontal, Object::SizeMode::Grow);
	ctx.set_size_mode(n.content_, Object::Axis::Vertical, Object::SizeMode::Grow);

	build_header();
	build_wifi_bt();

	on_tick();
}

void ControlCenter::stop() {
	if(!n.content_)
		return;
	Api::cancel_event(next_tick);
	next_tick = {};
	context->destroy(n.content_);
	context->clear_layout(root);
	n = {};
	last_time.clear();
	last_date.clear();
	last_battery.clear();
	shown_plugged.reset();
}
