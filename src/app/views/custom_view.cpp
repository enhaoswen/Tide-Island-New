#include "app/views/custom_view.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "app/API.hpp"
#include "app/island.hpp"
#include "app/settings.hpp"
#include "app/views/widgets.hpp"
#include "backend/sysinfo/sysinfo.hpp"
#include "backend/sysinfo/usage.hpp"
#include "backend/wminfo/wminfo.hpp"
#include "graphics/image.hpp"
#include "graphics/renderer.hpp"

using namespace std;
using namespace std::chrono;
using Object::Handle;

namespace {

constexpr float k_icon{22.f};
constexpr float k_icon_gap{5.f};
constexpr float k_item_gap{14.f};

constexpr uint8_t k_busy_warning{80};
constexpr uint8_t k_busy_error{95};
constexpr uint8_t k_battery_warning{20};
constexpr uint8_t k_battery_error{10};

// CPU needs a second sample, so the first refresh comes early instead of a whole interval later.
constexpr milliseconds k_first_refresh{250};

enum class Level : uint8_t {
	Normal,
	Warning,
	Error,
};

struct Item {
	string_view sprite_{};
	Handle      group_{}, icon_{}, value_{};
	Level       level_{};
};

Object::Context* context{};
FontHandle       font{};
Handle           row{};
Item             cpu{}, memory{}, battery{};

Timer::EventHandle ticker{};

Color color_of(Level l) {
	switch(l) {
		case Level::Normal:
			return Color::k_white;
		case Level::Warning:
			return {1.f, .62f, .04f, 1.f};
		case Level::Error:
			return {1.f, .27f, .23f, 1.f};
	}
	unreachable();
}

Level busy_level(optional<uint8_t> v) {
	if(!v || *v < k_busy_warning)
		return Level::Normal;
	return *v < k_busy_error ? Level::Warning : Level::Error;
}

Level battery_level(uint8_t v, bool is_plugged) {
	if(is_plugged || v > k_battery_warning)
		return Level::Normal;
	return v > k_battery_error ? Level::Warning : Level::Error;
}

void load_icon(const Item& item) {
	const float scale{Renderer::get_text_scale()};
	const int   side{max(1, static_cast<int>(lround(k_icon * scale)))};
	const auto  path{format("{}/{}", TIDE_RESOURCE_DIR, item.sprite_)};
	const auto  px{Image::load_strip(path.c_str(), 1, side)};
	if(!px)
		return;

	int left{px->width_}, right{-1};
	for(int y{}; y < px->height_; ++y)
		for(int x{}; x < px->width_; ++x)
			if(px->rgba_[static_cast<size_t>(y * px->width_ + x) * 4 + 3] > 8) {
				left  = min(left, x);
				right = max(right, x);
			}
	if(right < left)
		return;

	const float w{static_cast<float>(px->width_)};
	context->image(item.icon_)
		.set_pixels(px->width_, px->height_, Texture::Format::RGBA8, px->rgba_, scale)
		.set_tint(color_of(item.level_))
		.set_uv({
			.u0_ = static_cast<float>(left) / w,
			.v0_ = 0.f,
			.u1_ = static_cast<float>(right + 1) / w,
			.v1_ = 1.f,
		});
	context->set_size(item.icon_, static_cast<float>(right + 1 - left) / w * k_icon, k_icon);
}

Item make_item(string_view sprite) {
	Item item{.sprite_ = sprite};
	item.group_ = context->create_group(row, Frame{.x_ = 0.f, .y_ = 0.f, .width_ = 0.f, .height_ = 0.f});
	context->set_size_mode(item.group_, Object::Axis::Horizontal, Object::SizeMode::Fit);
	context->set_size_mode(item.group_, Object::Axis::Vertical, Object::SizeMode::Fit);
	context->set_layout(item.group_, Widgets::row(k_icon_gap));

	item.icon_ = context->create_image(item.group_,
		Object::ImageDesc{.frame_ = {.x_ = 0.f, .y_ = 0.f, .width_ = k_icon, .height_ = k_icon}});
	context->set_size_mode(item.icon_, Object::Axis::Horizontal, Object::SizeMode::Fixed);
	context->set_size_mode(item.icon_, Object::Axis::Vertical, Object::SizeMode::Fixed);
	item.value_ = Widgets::make_text(*context, item.group_, font, Color::k_white);
	load_icon(item);
	return item;
}

void show(Item& item, string_view text, Level level) {
	if(!item.group_)
		return;
	context->text(item.value_).set_text(text.empty() ? "--" : text);
	if(item.level_ == level)
		return;
	item.level_ = level;
	context->text(item.value_).set_color(color_of(level));
	context->image(item.icon_).set_tint(color_of(level));
}

void show_battery() {
	const auto p{SysInfo::get_power()};
	if(!battery.group_ || !p || !p->battery_)
		return;
	const string_view sprite{
		p->is_plugged_ ? "charging-icons/static/battery-charging.png" : "charging-icons/static/battery.png"};
	if(battery.sprite_ != sprite) {
		battery.sprite_ = sprite;
		load_icon(battery);
	}
	show(battery, format("{}%", *p->battery_), battery_level(static_cast<uint8_t>(*p->battery_), p->is_plugged_));
}

void show_all() {
	show(cpu, SysInfo::Usage::get_cpu_text(), busy_level(SysInfo::Usage::get_cpu()));
	show(memory, SysInfo::Usage::get_memory_text(), busy_level(SysInfo::Usage::get_memory()));
	show_battery();
}

void on_tick();

void schedule_tick(microseconds after) {
	ticker = Api::push_event(after, on_tick, 0);
}

void on_tick() {
	ticker = {};
	if(!row)
		return;
	SysInfo::Usage::sample();
	show_all();
	Island::request_redraw(true);
	schedule_tick(duration_cast<microseconds>(seconds{Settings::get_settings().custom_interval_}));
}

}

namespace CustomView {

void start(Object::Context& ctx, Handle page, FontHandle arg_font) {
	stop();
	context = &ctx;
	font    = arg_font;

	row = ctx.create_group(page,
		Frame{.x_ = -k_width * .5f, .y_ = 0.f, .width_ = k_width, .height_ = Widgets::k_page_height});
	ctx.set_layout(row, Widgets::row(k_item_gap));

	// Children are laid out in creation order, so the config order is the on-screen order.
	for(const Settings::CustomItem item : Settings::get_settings().custom_items_) {
		switch(item) {
			case Settings::CustomItem::Cpu:
				SysInfo::Usage::start();
				cpu = make_item("custom-icons/cpu.png");
				break;
			case Settings::CustomItem::Ram:
				SysInfo::Usage::start();
				memory = make_item("custom-icons/ram.png");
				break;

			case Settings::CustomItem::Workspaces:
				
				break;

			case Settings::CustomItem::Battery:
				if(const auto p{SysInfo::get_power()}; p && p->battery_)
					battery = make_item("charging-icons/static/battery.png");
				break;
		}
	}

	show_all(); // Usage::start already took a sample
	schedule_tick(duration_cast<microseconds>(k_first_refresh));
}

void stop() {
	if(!row)
		return;
	Api::cancel_event(ticker);
	ticker = {};
	SysInfo::Usage::stop();
	context->destroy(row);
	row     = {};
	cpu     = {};
	memory  = {};
	battery = {};
}

bool is_alive() {
	return static_cast<bool>(row);
}

}
