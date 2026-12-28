#include "workspace_overview.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "app/overview_window.hpp"
#include "app/settings.hpp"
#include "backend/wayland.hpp"
#include "backend/worker.hpp"
#include "backend/wminfo/wminfo.hpp"
#include "graphics/cover_cache.hpp"
#include "graphics/image.hpp"
#include "scene/animation.hpp"

using namespace std;
using Object::Handle;

namespace {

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

Object::Context* context{};
Handle           page{};

const Wayland::Surface* surface{};

void (*on_focus)(){};

Node n{};

uint32_t current_visit{}; // tells a wallpaper of an earlier visit apart

float workspace_width{};
float workspace_height{};

void set_fixed(const Handle h) {
	context->set_size_mode(h, Object::Axis::Horizontal, Object::SizeMode::Fixed);
	context->set_size_mode(h, Object::Axis::Vertical, Object::SizeMode::Fixed);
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
		on_focus();
}

void build_cells() {
	for(int i{}; i < WmInfo::get_workspace_limit(); ++i) {
		const Handle h{context->create_rect(n.grid,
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
		context->set_clip(h, true);
		context->on_click(h, on_cell_click);
		n.cells.push_back(h);
	}
}

void show_wallpaper(const Image::Pixels& pixels) {
	Texture wallpaper{};
	wallpaper.upload(pixels.width_, pixels.height_, pixels.format_, pixels.data_);
	for(const Handle h : n.wallpapers)
		context->image(h).set_texture(wallpaper.share());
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
		OverviewWindow::request_redraw();
	}
};

// The nodes are made at once, to lie below the windows. Their texture follows from the worker unless it is cached.
void build_wallpapers() {
	for(const Handle cell : n.cells) {
		n.wallpapers.push_back(context->create_image(cell,
			{.frame_ = {.width_ = workspace_width, .height_ = workspace_height}}));
		set_fixed(n.wallpapers.back());
	}

	const string& path{Settings::get_settings().wallpaper_path_};
	if(path.empty())
		return;

	++current_visit;
	const float scale{surface->get_scale()};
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
	const Handle box{context->create_rect(n.cells[static_cast<size_t>(p.workspace - 1)],
		{.frame_ = p.frame, .color_ = k_window_color, .radius_ = k_window_radius})};
	const Handle image{context->create_image(box,
		{.frame_ = {.width_ = p.frame.width_, .height_ = p.frame.height_}, .radius_ = k_window_radius})};
	set_fixed(box);
	set_fixed(image);
	context->on_click(box, on_window_click);
	context->on(box,
		Object::EventType::DragStart | Object::EventType::Drag | Object::EventType::DragEnd,
		on_window_drag);
	return {.placement = p, .box = box, .image = image};
}

void sync_images() {
	for(WindowNode& w : n.windows) {
		const auto* const image{WmInfo::Windows::get_image(w.placement.address)};
		if(!image || image->serial == w.serial)
			continue;
		context->image(w.image)
			.set_pixels(image->width, image->height, Texture::Format::RGBA8, image->rgba);
		// The placeholder would show through translucent windows.
		if(w.serial == 0)
			context->rect(w.box).set_color(k_transparent);
		w.serial = image->serial;
	}
}

// Attaching puts a box on top of its cell, so doing it in order restores the stacking.
void restack() {
	for(const WindowNode& w : n.windows)
		if(w.box != n.lifted)
			context->attach(w.box, cell_of(w));
}

void land() {
	const auto w{ranges::find(n.windows, exchange(n.lifted, {}), &WindowNode::box)};
	if(w == n.windows.end())
		return;
	context->cancel_animation(w->box, Prop::X);
	context->cancel_animation(w->box, Prop::Y);
	context->set_pos(w->box, w->placement.frame.x_, w->placement.frame.y_);
	restack();
}

// Takes the box out of its cell, which would clip it, and above all others.
void lift(const WindowNode& w) {
	context->cancel_animation(w.box, Prop::X);
	context->cancel_animation(w.box, Prop::Y);
	if(w.box == n.lifted)
		return;
	land();
	const Frame cell{context->get_frame(cell_of(w))};
	const Frame box{context->get_frame(w.box)};
	context->attach(w.box, n.grid);
	context->set_pos(w.box, cell.x_ + box.x_, cell.y_ + box.y_);
	n.lifted = w.box;
}

// Moves the box to its placement. A lifted one stays above the cells on its way and lands at the end.
void glide(const WindowNode& w) {
	const bool   is_lifted{w.box == n.lifted};
	const Frame  origin{is_lifted ? context->get_frame(cell_of(w)) : Frame{}};
	const Frame& f{w.placement.frame};
	const auto   animate{[](Handle h, Prop p, float to, void (*on_done)() = nullptr) {
		context->animate(Object::TAnimDesc{.h_ = h, .to_ = to, .t_ = Timings::k_quick, .p_ = p, .on_done_ = on_done});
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
		context->destroy(w.box);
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
	const Frame grid{context->get_absolute_frame(n.grid)};
	const float x{e.x_ - grid.x_};
	const float y{e.y_ - grid.y_};
	const auto  is_hit{[x, y](Handle h) {
		const Frame f{context->get_frame(h)};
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
	context->set_visible(n.drop_hint, is_moving);
	if(!is_moving)
		return;
	const Frame cell{context->get_frame(n.cells[static_cast<size_t>(*workspace - 1)])};
	context->set_pos(n.drop_hint, cell.x_, cell.y_);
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
	const Frame cell{context->get_frame(n.cells[static_cast<size_t>(workspace - 1)])};
	const Frame box{context->get_frame(n.lifted)};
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
		on_focus();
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
		const Frame box{context->get_frame(n.lifted)};
		context->set_pos(n.lifted, box.x_ + e.dx_, box.y_ + e.dy_);
		show_drop_hint(e, *w);
		return;
	}

	context->set_visible(n.drop_hint, false);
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
	OverviewWindow::request_redraw();
}

}

void WorkspaceOverview::start(Object::Context& arg_context,
	Object::Handle                             arg_page,
	const Wayland::Surface&                    arg_surface,
	void (*                                    arg_on_focus)()) {
	context          = &arg_context;
	page             = arg_page;
	surface          = &arg_surface;
	on_focus         = arg_on_focus;

	const Cell cell{get_cell()};
	workspace_width  = cell.width;
	workspace_height = cell.height;

	context->set_clip(page, true);
	context->set_layout(page, {.padding_ = {.top_ = k_page_padding}, .justify_ = Object::Justify::Center});

	const auto [columns, rows]{get_grid()};
	const float grid_width{get_span(workspace_width, columns)};
	const float grid_height{get_span(workspace_height, rows)};
	context->set_size(page, grid_width + k_page_padding * 2.f, grid_height + k_page_padding * 2.f);
	n.grid = context->create_group(page, {.width_ = grid_width, .height_ = grid_height});
	set_fixed(n.grid);

	build_cells();
	build_wallpapers();
	n.drop_hint = context->create_rect(n.grid,
	{
		.frame_  = {.width_ = workspace_width, .height_ = workspace_height},
		.color_  = k_hint_color,
		.radius_ = k_workspace_radius,
	});
	set_fixed(n.drop_hint);
	context->set_visible(n.drop_hint, false);

	WmInfo::set_listener(WmInfo::Client::Overview, on_wm_update);
	WmInfo::Windows::start({.image_scale = cell.image_scale, .surface = surface});
	sync_windows();
}

void WorkspaceOverview::stop() {
	if(!n.grid)
		return;
	WmInfo::set_listener(WmInfo::Client::Overview, nullptr);
	WmInfo::Windows::stop();
	context->destroy(n.grid);
	context->clear_layout(page);
	context->set_clip(page, false);
	n = {};
}
