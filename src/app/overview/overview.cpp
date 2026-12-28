#include "app/overview/overview.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <xkbcommon/xkbcommon-keysyms.h>

#include "app/island/island.hpp"
#include "app/settings.hpp"
#include "backend/effects/compositor_effects.hpp"
#include "backend/wayland.hpp"
#include "backend/wminfo/detect.hpp"
#include "backend/wminfo/wminfo.hpp"
#include "backend/worker.hpp"
#include "config/config.hpp"
#include "graphics/cover_cache.hpp"
#include "graphics/image.hpp"
#include "graphics/renderer.hpp"
#include "scene/animation.hpp"
#include "scene/context.hpp"
#include "scene/render.hpp"

using namespace std;
using namespace std::chrono;
using Object::Handle;

namespace {

constexpr float k_card_radius{16.f};
constexpr float k_hidden_scale{.94f};
constexpr float k_drag_threshold{6.f};

constexpr int   k_max_columns      = 5;
constexpr float k_workspace_radius = 16.f;
constexpr float k_window_radius    = 16.f;
constexpr float k_workspace_gap    = 6.f;
constexpr float k_page_padding     = 14.f;

constexpr float k_workspace_scale      = .18f; // of the monitor's usable area
constexpr float k_workspace_min_width  = 180.f;
constexpr float k_workspace_min_height = 120.f;
constexpr float k_page_max_share       = .95f; // of the monitor's usable area, per axis

constexpr Color k_cell_color{"#202226"};
constexpr Color k_window_color{1.f, 1.f, 1.f, .12f}; // until the first frame arrives
constexpr Color k_hint_color{1.f, 1.f, 1.f, .16f};
constexpr Color k_transparent{0.f, 0.f, 0.f, 0.f};

struct Cell {
	float width{};
	float height{};
	float image_scale{k_workspace_scale};
};

struct Grid {
	int columns{};
	int rows{};
};

struct Placement {
	uint64_t address{};
	int32_t  workspace{};
	Frame    frame{};

	bool operator==(const Placement&) const = default;
};

struct WindowNode {
	Placement placement{};
	Handle    box{};
	Handle    image{};
	uint32_t  serial{}; // of the uploaded frame, 0 before the first
};

struct Node {
	Handle             grid{};
	vector<Handle>     cells{}; // index is the workspace id - 1
	vector<Handle>     wallpapers{};
	vector<WindowNode> windows{};     // bottom to top
	Handle             drop_hint{};   // covers the workspace a drop would move to
	Handle             lifted{};      // the box on the grid instead of in its cell
	bool               is_dragging{}; // the pointer still holds the lifted box
};

struct Instance {
	optional<Wayland::Surface> surface{}; // first, so that it is destroyed last
	Object::Context            ctx{};
	Object::Handle             root{}; // null before the first frame
	Object::Handle             card{};
	steady_clock::time_point   last_frame{};
	bool                       should_redraw{true};
	bool                       is_closing{};
	bool                       is_finished{}; // to be destroyed as soon as no callback runs
};

unique_ptr<Instance> overview{}; // null while closed

Node n{};

uint32_t current_visit{}; // tells a wallpaper of an earlier visit apart

float workspace_width{};
float workspace_height{};

void set_fixed(const Handle h) {
	overview->ctx.set_size_mode(h, Object::Axis::Horizontal, Object::SizeMode::Fixed);
	overview->ctx.set_size_mode(h, Object::Axis::Vertical, Object::SizeMode::Fixed);
}

// Five a row, as many as the compositor can have.
Grid get_grid() {
	const int count{WmInfo::get_workspace_limit()};
	return {.columns = min(count, k_max_columns), .rows = (count + k_max_columns - 1) / k_max_columns};
}

float get_span(float cell, int count) {
	return cell * static_cast<float>(count) + k_workspace_gap * static_cast<float>(count - 1);
}

Cell get_cell() {
	const auto monitors{WmInfo::get_monitors()};
	if(monitors.empty())
		return {.width = k_workspace_min_width, .height = k_workspace_min_height};

	const auto  focused{ranges::find_if(monitors, &WmInfo::Monitor::is_focused)};
	const auto& monitor{focused != monitors.end() ? *focused : monitors.front()};
	const auto  [left, top, right, bottom]{monitor.reserved};
	const float usable_width{static_cast<float>(monitor.width - left - right)};
	const float usable_height{static_cast<float>(monitor.height - top - bottom)};
	const float width{max(k_workspace_min_width, usable_width * k_workspace_scale)};
	const float height{max(k_workspace_min_height, usable_height * k_workspace_scale)};

	// The cells follow the monitor's size, so a scaled-up grid could outgrow it: shrink them until it fits.
	const auto  [columns, rows]{get_grid()};
	const float scale{Settings::get_settings().scale_};
	const auto  fit_of{[scale](float usable, float cell, int cells) {
		const float cells_span{cell * static_cast<float>(cells)};
		const float chrome{get_span(cell, cells) + k_page_padding * 2.f - cells_span};
		return (usable * k_page_max_share / scale - chrome) / cells_span;
	}};
	const float fit{min({1.f, fit_of(usable_width, width, columns), fit_of(usable_height, height, rows)})};
	if(fit <= 0.f)
		return {.width = width, .height = height};
	return {.width = width * fit, .height = height * fit, .image_scale = k_workspace_scale * fit};
}

// Reached only where no window covers the cell.
void on_cell_click(const Object::Event& e) {
	const auto cell{ranges::find(n.cells, e.target_)};
	if(e.button_ != Object::Button::Left || cell == n.cells.end())
		return;
	const auto workspace{static_cast<int32_t>(cell - n.cells.begin()) + 1};
	// Hyprland may take a switch to the active workspace as one back to the previous.
	if(workspace == WmInfo::get_active_workspace() || WmInfo::Windows::focus_workspace(workspace))
		Overview::close();
}

void build_cells() {
	for(int i{}; i < WmInfo::get_workspace_limit(); ++i) {
		const Handle h{overview->ctx.create_rect(n.grid,
		{
			.frame_ =
			{
				.x_      = static_cast<float>(i % k_max_columns) * (workspace_width + k_workspace_gap),
				.y_      = static_cast<float>(i / k_max_columns) * (workspace_height + k_workspace_gap),
				.width_  = workspace_width,
				.height_ = workspace_height,
			},
			.color_  = k_cell_color,
			.radius_ = k_workspace_radius,
		}),};
		set_fixed(h);
		overview->ctx.set_clip(h, true);
		overview->ctx.on_click(h, on_cell_click);
		n.cells.push_back(h);
	}
}

void show_wallpaper(const Image::Pixels& pixels) {
	Texture wallpaper{};
	wallpaper.upload(pixels.width_, pixels.height_, pixels.format_, pixels.data_);
	for(const Handle h : n.wallpapers)
		overview->ctx.image(h).set_texture(wallpaper.share());
}

struct WallpaperJob final : Worker::Job {
	string                  path;
	int                     width{};
	int                     height{};
	uint32_t                visit{};
	optional<Image::Pixels> pixels;

	void run() override { pixels = CoverCache::load(path, width, height); }

	void finish() override {
		if(!pixels || !n.grid || visit != current_visit)
			return;
		show_wallpaper(*pixels);
		Overview::request_redraw();
	}
};

// The nodes are made at once, to lie below the windows. Their texture follows from the worker unless it is cached.
void build_wallpapers() {
	for(const Handle cell : n.cells) {
		n.wallpapers.push_back(overview->ctx.create_image(cell,
			{.frame_ = {.width_ = workspace_width, .height_ = workspace_height}}));
		set_fixed(n.wallpapers.back());
	}

	const string& path{Settings::get_settings().wallpaper_path_};
	if(path.empty())
		return;

	++current_visit;
	const float scale{overview->surface->get_scale()};
	const int   width{static_cast<int>(lround(workspace_width * scale))};
	const int   height{static_cast<int>(lround(workspace_height * scale))};
	if(const auto pixels{CoverCache::find(path, width, height)}) {
		show_wallpaper(*pixels);
		return;
	}

	auto job{make_unique<WallpaperJob>()};
	job->path   = path;
	job->width  = width;
	job->height = height;
	job->visit  = current_visit;
	Worker::post(std::move(job));
}

optional<Frame> get_usable_area(int8_t monitor_id) {
	const auto monitors{WmInfo::get_monitors()};
	const auto monitor{ranges::find(monitors, monitor_id, &WmInfo::Monitor::id)};
	if(monitor == monitors.end())
		return nullopt;

	const auto [left, top, right, bottom]{monitor->reserved};
	const int  usable_w{monitor->width - left - right};
	const int  usable_h{monitor->height - top - bottom};
	if(usable_w <= 0 || usable_h <= 0)
		return nullopt;
	return Frame{
		.x_      = static_cast<float>(monitor->x + left),
		.y_      = static_cast<float>(monitor->y + top),
		.width_  = static_cast<float>(usable_w),
		.height_ = static_cast<float>(usable_h),
	};
}

// Where the window lies in its cell. The usable area of its own monitor fills the cell, so a window of another
// monitor fits as well.
optional<Frame> frame_in_cell(const WmInfo::Window& window) {
	const auto area{get_usable_area(window.monitor)};
	if(!area)
		return nullopt;

	const float scale_x{workspace_width / area->width_};
	const float scale_y{workspace_height / area->height_};
	return Frame{
		.x_      = (static_cast<float>(window.x) - area->x_) * scale_x,
		.y_      = (static_cast<float>(window.y) - area->y_) * scale_y,
		.width_  = static_cast<float>(window.width) * scale_x,
		.height_ = static_cast<float>(window.height) * scale_y,
	};
}

Handle cell_of(const WindowNode& w) {
	return n.cells[static_cast<size_t>(w.placement.workspace - 1)];
}

void on_window_click(const Object::Event& e);

void on_window_drag(const Object::Event& e);

WindowNode make_window(const Placement& p) {
	const Handle box{overview->ctx.create_rect(n.cells[static_cast<size_t>(p.workspace - 1)],
		{.frame_ = p.frame, .color_ = k_window_color, .radius_ = k_window_radius})};
	const Handle image{overview->ctx.create_image(box,
		{.frame_ = {.width_ = p.frame.width_, .height_ = p.frame.height_}, .radius_ = k_window_radius})};
	set_fixed(box);
	set_fixed(image);
	overview->ctx.on_click(box, on_window_click);
	overview->ctx.on(box,
		Object::EventType::DragStart | Object::EventType::Drag | Object::EventType::DragEnd,
		on_window_drag);
	return {.placement = p, .box = box, .image = image};
}

void sync_images() {
	for(WindowNode& w : n.windows) {
		const auto* const image{WmInfo::Windows::get_image(w.placement.address)};
		if(!image || image->serial == w.serial)
			continue;
		overview->ctx.image(w.image)
			.set_pixels(image->width, image->height, Texture::Format::RGBA8, image->rgba);
		// The placeholder would show through translucent windows.
		if(w.serial == 0)
			overview->ctx.rect(w.box).set_color(k_transparent);
		w.serial = image->serial;
	}
}

// Attaching puts a box on top of its cell, so doing it in order restores the stacking.
void restack() {
	for(const WindowNode& w : n.windows)
		if(w.box != n.lifted)
			overview->ctx.attach(w.box, cell_of(w));
}

void land() {
	const auto w{ranges::find(n.windows, exchange(n.lifted, {}), &WindowNode::box)};
	if(w == n.windows.end())
		return;
	overview->ctx.cancel_animation(w->box, Prop::X);
	overview->ctx.cancel_animation(w->box, Prop::Y);
	overview->ctx.set_pos(w->box, w->placement.frame.x_, w->placement.frame.y_);
	restack();
}

// Takes the box out of its cell, which would clip it, and above all others.
void lift(const WindowNode& w) {
	overview->ctx.cancel_animation(w.box, Prop::X);
	overview->ctx.cancel_animation(w.box, Prop::Y);
	if(w.box == n.lifted)
		return;
	land();
	const Frame cell{overview->ctx.get_frame(cell_of(w))};
	const Frame box{overview->ctx.get_frame(w.box)};
	overview->ctx.attach(w.box, n.grid);
	overview->ctx.set_pos(w.box, cell.x_ + box.x_, cell.y_ + box.y_);
	n.lifted = w.box;
}

// Moves the box to its placement. A lifted one stays above the cells on its way and lands at the end.
void glide(const WindowNode& w) {
	const bool   is_lifted{w.box == n.lifted};
	const Frame  origin{is_lifted ? overview->ctx.get_frame(cell_of(w)) : Frame{}};
	const Frame& f{w.placement.frame};
	const auto   animate{[](Handle h, Prop p, float to, void (*on_done)() = nullptr) {
		overview->ctx.animate(
			Object::TAnimDesc{.h_ = h, .to_ = to, .t_ = Timings::k_quick, .p_ = p, .on_done_ = on_done});
	}};
	animate(w.box, Prop::X, origin.x_ + f.x_, is_lifted ? land : nullptr);
	animate(w.box, Prop::Y, origin.y_ + f.y_);
	for(const Handle h : {w.box, w.image}) {
		animate(h, Prop::W, f.width_);
		animate(h, Prop::H, f.height_);
	}
}

vector<Placement> get_placements() {
	vector<WmInfo::Window> windows{};
	ranges::copy_if(WmInfo::Windows::get_windows(),
		back_inserter(windows),
		[](const WmInfo::Window& w) {
			return !w.is_hidden && w.workspace >= 1 && w.workspace <= static_cast<int32_t>(n.cells.size());
		});
	// Bottom to top: floating windows above tiled ones, recently focused ones on top.
	ranges::sort(windows, {}, [](const WmInfo::Window& w) { return tuple{w.is_floating, -int{w.focus_order}}; });

	vector<Placement> placements{};
	placements.reserve(windows.size());
	for(const WmInfo::Window& w : windows)
		if(const auto frame{frame_in_cell(w)})
			placements.push_back({.address = w.address, .workspace = w.workspace, .frame = *frame});
	return placements;
}

// Gives every placement a node, in the same order, and drops the nodes of windows that are gone.
void match_nodes(const vector<Placement>& placements) {
	const auto address_of{[](const WindowNode& w) { return w.placement.address; }};

	vector<WindowNode> windows{};
	windows.reserve(placements.size());
	for(const Placement& p : placements) {
		if(const auto known{ranges::find(n.windows, p.address, address_of)}; known != n.windows.end()) {
			windows.push_back(*known);
			continue;
		}
		windows.push_back(make_window(p));
		WmInfo::Windows::watch(p.address);
	}
	for(const WindowNode& w : n.windows) {
		if(ranges::contains(placements, w.placement.address, &Placement::address))
			continue;
		if(w.box == n.lifted)
			n.lifted = {};
		overview->ctx.destroy(w.box);
		WmInfo::Windows::unwatch(w.placement.address);
	}
	n.windows = std::move(windows);
}

void sync_windows() {
	if(n.is_dragging)
		return;

	const vector<Placement> placements{get_placements()};
	const auto              identity{[](const Placement& p) { return pair{p.address, p.workspace}; }};
	const auto              node_identity{[&identity](const WindowNode& w) { return identity(w.placement); }};
	const bool              is_restacked{!ranges::equal(placements, n.windows, {}, identity, node_identity)};

	if(is_restacked)
		match_nodes(placements);
	for(size_t i{}; i < placements.size(); ++i) {
		WindowNode& w{n.windows[i]};
		if(w.placement == placements[i])
			continue;
		w.placement = placements[i];
		glide(w);
	}
	if(is_restacked) {
		restack();
		sync_images();
	}
}

optional<int32_t> workspace_at(const Object::Event& e) {
	const Frame grid{overview->ctx.get_absolute_frame(n.grid)};
	const float x{e.x_ - grid.x_};
	const float y{e.y_ - grid.y_};
	const auto  is_hit{[x, y](Handle h) {
		const Frame f{overview->ctx.get_frame(h)};
		return x >= f.x_ && x < f.x_ + f.width_ && y >= f.y_ && y < f.y_ + f.height_;
	}};
	const auto cell{ranges::find_if(n.cells, is_hit)};
	if(cell == n.cells.end())
		return nullopt;
	return static_cast<int32_t>(cell - n.cells.begin()) + 1;
}

void show_drop_hint(const Object::Event& e, const WindowNode& w) {
	const auto workspace{workspace_at(e)};
	const bool is_moving{workspace && *workspace != w.placement.workspace};
	overview->ctx.set_visible(n.drop_hint, is_moving);
	if(!is_moving)
		return;
	const Frame cell{overview->ctx.get_frame(n.cells[static_cast<size_t>(*workspace - 1)])};
	overview->ctx.set_pos(n.drop_hint, cell.x_, cell.y_);
}

// Puts a floating window where its box is in the cell, kept inside the usable area.
void move_floating(const WmInfo::Window& window, float x, float y) {
	const auto area{get_usable_area(window.monitor)};
	if(!area)
		return;
	const float max_x{max(0.f, area->width_ - static_cast<float>(window.width))};
	const float max_y{max(0.f, area->height_ - static_cast<float>(window.height))};
	WmInfo::Windows::move_to(window.address,
		static_cast<int32_t>(lround(area->x_ + clamp(x * area->width_ / workspace_width, 0.f, max_x))),
		static_cast<int32_t>(lround(area->y_ + clamp(y * area->height_ / workspace_height, 0.f, max_y))));
}

void move_window(const uint64_t address, const int32_t workspace) {
	const auto find_window{[address] {
		const auto windows{WmInfo::Windows::get_windows()};
		const auto window{ranges::find(windows, address, &WmInfo::Window::address)};
		return window != windows.end() ? optional{*window} : nullopt;
	}};

	auto window{find_window()};
	if(window && window->workspace != workspace) {
		if(!WmInfo::Windows::move_to_workspace(address, workspace))
			return;
		window = find_window(); // it may be on another monitor now
	}
	if(!window || !window->is_floating)
		return;
	const Frame cell{overview->ctx.get_frame(n.cells[static_cast<size_t>(workspace - 1)])};
	const Frame box{overview->ctx.get_frame(n.lifted)};
	move_floating(*window, box.x_ - cell.x_, box.y_ - cell.y_);
}

void on_window_click(const Object::Event& e) {
	const auto w{ranges::find(n.windows, e.target_, &WindowNode::box)};
	if(w == n.windows.end())
		return;
	const uint64_t address{w->placement.address};
	if(e.button_ == Object::Button::Right)
		WmInfo::Windows::close(address);
	else if(e.button_ == Object::Button::Left && WmInfo::Windows::focus(address))
		Overview::close();
}

void on_window_drag(const Object::Event& e) {
	const auto w{ranges::find(n.windows, e.target_, &WindowNode::box)};
	if(e.button_ != Object::Button::Left || w == n.windows.end())
		return;

	if(e.type_ == Object::EventType::DragStart) {
		lift(*w);
		n.is_dragging = true;
	}
	if(e.type_ != Object::EventType::DragEnd) {
		const Frame box{overview->ctx.get_frame(n.lifted)};
		overview->ctx.set_pos(n.lifted, box.x_ + e.dx_, box.y_ + e.dy_);
		show_drop_hint(e, *w);
		return;
	}

	overview->ctx.set_visible(n.drop_hint, false);
	// Updates wait until the drag is over, so the box goes straight to the final geometry.
	if(const auto workspace{workspace_at(e)})
		move_window(w->placement.address, *workspace);
	n.is_dragging = false;
	sync_windows();
	if(const auto dropped{ranges::find(n.windows, n.lifted, &WindowNode::box)}; dropped != n.windows.end())
		glide(*dropped);
}

void on_wm_update(const WmInfo::Update changed) {
	const bool has_windows{WmInfo::has_flag(changed, WmInfo::Update::Windows)};
	const bool has_images{WmInfo::has_flag(changed, WmInfo::Update::Images)};
	if(!has_windows && !has_images)
		return;
	if(has_windows)
		sync_windows();
	if(has_images)
		sync_images();
	Overview::request_redraw();
}

void build_grid() {
	const Cell cell{get_cell()};
	workspace_width  = cell.width;
	workspace_height = cell.height;

	overview->ctx.set_clip(overview->card, true);
	overview->ctx.set_layout(overview->card,
		{.padding_ = {.top_ = k_page_padding}, .justify_ = Object::Justify::Center});

	const auto [columns, rows]{get_grid()};
	const float grid_width{get_span(workspace_width, columns)};
	const float grid_height{get_span(workspace_height, rows)};
	overview->ctx.set_size(overview->card, grid_width + k_page_padding * 2.f, grid_height + k_page_padding * 2.f);
	n.grid = overview->ctx.create_group(overview->card, {.width_ = grid_width, .height_ = grid_height});
	set_fixed(n.grid);

	build_cells();
	build_wallpapers();
	n.drop_hint = overview->ctx.create_rect(n.grid,
	{
		.frame_  = {.width_ = workspace_width, .height_ = workspace_height},
		.color_  = k_hint_color,
		.radius_ = k_workspace_radius,
	});
	set_fixed(n.drop_hint);
	overview->ctx.set_visible(n.drop_hint, false);

	WmInfo::set_listener(WmInfo::Client::Overview, on_wm_update);
	WmInfo::Windows::start({.image_scale = cell.image_scale, .surface = &*overview->surface});
	sync_windows();
}

void destroy_grid() {
	if(!n.grid)
		return;
	WmInfo::set_listener(WmInfo::Client::Overview, nullptr);
	WmInfo::Windows::stop();
	overview->ctx.destroy(n.grid);
	n = {};
}

void destroy() {
	if(!overview)
		return;
	destroy_grid();
	WmInfo::stop(WmInfo::Client::Overview);
	overview.reset();
}

void fade(bool is_shown) {
	const Timing& timing{is_shown ? Timings::k_smooth : Timings::k_quick};
	overview->ctx.animate(Object::TAnimDesc{
		.h_  = overview->card,
		.to_ = is_shown ? 1.f : k_hidden_scale,
		.t_  = timing,
		.p_  = Prop::Scale,
	});
	overview->ctx.animate(Object::TAnimDesc{
		.h_       = overview->card,
		.to_      = is_shown ? 1.f : 0.f,
		.t_       = timing,
		.p_       = Prop::Opacity,
		.on_done_ = [] { overview->is_finished = overview->is_closing; },
	});
	Overview::request_redraw();
}

void on_pointer_motion(void*, float x, float y, float center_x) {
	if(overview && !overview->is_closing)
		overview->ctx.pointer_move(x, y, center_x);
}

void on_pointer_button(void*, Wayland::PointerButton button, bool is_pressed) {
	if(!overview || overview->is_closing)
		return;
	switch(button) {
		case Wayland::PointerButton::Left:
			overview->ctx.pointer_button(Object::Button::Left, is_pressed);
			break;
		case Wayland::PointerButton::Right:
			overview->ctx.pointer_button(Object::Button::Right, is_pressed);
			break;
		case Wayland::PointerButton::Middle:
			overview->ctx.pointer_button(Object::Button::Middle, is_pressed);
			break;
		case Wayland::PointerButton::Other:
			break;
	}
}

void on_pointer_leave(void*) {
	if(overview)
		overview->ctx.pointer_cancel();
}

void on_key(void*, const Wayland::KeyEvent& event) {
	if(event.keysym == XKB_KEY_Escape && !event.is_repeat)
		Overview::close();
}

void on_surface_closed(void*) {
	if(overview)
		overview->is_finished = true;
}

// 0, which leaves the choice to the compositor, if the focused monitor is unknown.
uint32_t find_focused_output() {
	const auto monitors{WmInfo::get_monitors()};
	const auto focused{ranges::find_if(monitors, &WmInfo::Monitor::is_focused)};
	if(focused == monitors.end() || focused->name.empty())
		return 0;
	const auto outputs{Wayland::get_outputs()};
	const auto output{ranges::find(outputs, focused->name, &Wayland::Output::name)};
	return output != outputs.end() ? output->id : 0;
}

void open() {
	WmInfo::start(WmInfo::Client::Overview);

	auto next{make_unique<Instance>()};
	// Sway takes the focus back from a layer that stops holding it; Hyprland focuses no window while one does.
	const bool should_hold_keyboard{WmInfo::detect_compositor().compositor == WmInfo::Compositor::Sway};
	// The island's namespace, so that the compositor's rules for its look apply here as well.
	next->surface = Wayland::Surface::create({
		.layer                = Wayland::Layer::Overlay,
		.anchor               = Wayland::Anchor::All,
		.output               = find_focused_output(),
		.exclusive_zone       = -1,
		.scale                = Settings::get_settings().scale_,
		.should_hold_keyboard = should_hold_keyboard,
		.pointer              = {
			.motion_ = on_pointer_motion,
			.button_ = on_pointer_button,
			.leave_  = on_pointer_leave,
		},
		.keyboard             = {.key = on_key},
		.closed               = on_surface_closed,
	});
	if(!next->surface) {
		WmInfo::stop(WmInfo::Client::Overview);
		return;
	}
	next->surface->set_keyboard_focusable(true);
	overview = std::move(next);
}

void build_scene(float width, float height) {
	auto& ctx{overview->ctx};
	ctx.set_drag_threshold(k_drag_threshold);
	overview->root = ctx.create_root(width, height);
	ctx.set_layout(overview->root, {.align_ = Object::Alignment::Center, .justify_ = Object::Justify::Center});
	ctx.on_click(overview->root, [](const Object::Event&) { Overview::close(); });

	overview->card = ctx.create_rect(overview->root, {.color_ = Config::get_config().color, .radius_ = k_card_radius});
	set_fixed(overview->card);
	ctx.set_pivot(overview->card, .5f, .5f);
	// Keeps clicks between the cells from reaching the root.
	ctx.on_click(overview->card, [](const Object::Event&) {});
	build_grid();

	ctx.set_scale(overview->card, k_hidden_scale);
	ctx.set_opacity(overview->card, 0.f);
	fade(true);
}

void sync_blur() {
	auto&      surface{*overview->surface};
	const bool is_blur{Settings::get_settings().is_blur_};
	surface.set_blur(is_blur);
	if(!is_blur)
		return;
	surface.set_blur_shaped(CompositorEffects::is_blur_shaped());
	const auto& ctx{overview->ctx};
	const Frame f{ctx.get_absolute_frame(overview->card)};
	surface.set_blur_shape(f.x_,
		f.y_,
		f.width_,
		f.height_,
		k_card_radius * ctx.get_absolute_scale(overview->card));
}

}

namespace Overview {

void toggle() {
	if(!overview) {
		open();
	} else if(!overview->is_closing) {
		close();
	} else if(!overview->is_finished) {
		overview->is_closing = false;
		overview->surface->set_keyboard_focusable(true);
		fade(true);
	}
}

void close() {
	if(!overview || overview->is_closing)
		return;
	overview->is_closing = true;
	if(!overview->root) {
		overview->is_finished = true;
		return;
	}
	overview->ctx.pointer_cancel();
	overview->surface->set_keyboard_focusable(false);
	fade(false);
}

void shutdown() {
	destroy();
}

void request_redraw() {
	if(overview)
		overview->should_redraw = true;
}

bool is_frame_wanted() {
	return overview && (overview->should_redraw || overview->ctx.is_animating());
}

nanoseconds get_frame_delay(nanoseconds frame_interval) {
	return overview ? frame_interval - (steady_clock::now() - overview->last_frame) : 0ns;
}

void draw_if_ready(nanoseconds frame_interval) {
	if(!is_frame_wanted() || !overview->surface->is_frame_ready() || get_frame_delay(frame_interval) > 0ns)
		return;
	auto& surface{*overview->surface};
	auto& ctx{overview->ctx};
	overview->should_redraw = false;

	const float max_dt_ms{max(33.f, 2.f * duration<float, milli>{frame_interval}.count())};
	const auto  now{steady_clock::now()};
	const float dt_ms{min(duration<float, milli>{now - overview->last_frame}.count(), max_dt_ms)};
	overview->last_frame = now;

	surface.sync();
	const auto [width, height]{surface.get_size()};
	if(!overview->root)
		build_scene(width, height);
	else
		ctx.update(dt_ms * Island::get_island().animation_scale_);
	ctx.dispatch_events();
	ctx.set_size(overview->root, width, height);
	ctx.set_pointer_center(width * .5f);
	ctx.layout();
	sync_blur();

	Renderer::begin_frame(surface);
	Object::draw(ctx);
	Renderer::end_frame();

	if(overview->is_finished)
		destroy();
}

void dispatch_events() {
	if(!overview)
		return;
	if(overview->ctx.dispatch_events())
		overview->should_redraw = true;
	if(overview->surface->take_redraw())
		overview->should_redraw = true;
	if(overview->is_finished)
		destroy();
}

}
