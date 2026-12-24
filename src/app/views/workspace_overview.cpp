#include "workspace_overview.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include "app/island.hpp"
#include "app/settings.hpp"
#include "backend/wminfo/wminfo.hpp"
#include "backend/worker.hpp"
#include "graphics/image.hpp"
#include "graphics/renderer.hpp"

using namespace std;
using Object::Handle;

namespace {

constexpr int   k_workspace_row    = 2;
constexpr int   k_workspace_column = 5;
constexpr float k_workspace_radius = 16.f;
constexpr float k_window_radius    = 16.f;
constexpr float k_workspace_gap    = 6.f;
constexpr float k_page_padding     = 14.f;

constexpr Color k_cell_color{"#202226"};
constexpr Color k_window_color{1.f, 1.f, 1.f, .12f}; // until the first frame arrives
constexpr Color k_transparent{0.f, 0.f, 0.f, 0.f};

struct Placement {
	uint64_t address{};
	int32_t  workspace{};
	Frame    frame{};
};

struct WindowNode {
	Placement placement{};
	Handle    box{};
	Handle    image{};
	uint32_t  serial{}; // of the uploaded frame, 0 before the first
};

struct Node {
	Handle                                              grid{};
	array<Handle, k_workspace_column * k_workspace_row> cells{}; // index is the workspace id - 1
	array<Handle, k_workspace_column * k_workspace_row> wallpapers{};
	vector<WindowNode>                                  windows{};
};

Object::Context* context{};
Handle           page{};

Node n{};

uint32_t current_visit{}; // tells a wallpaper of an earlier visit apart

float workspace_width{};
float workspace_height{};

void set_fixed(const Handle h) {
	context->set_size_mode(h, Object::Axis::Horizontal, Object::SizeMode::Fixed);
	context->set_size_mode(h, Object::Axis::Vertical, Object::SizeMode::Fixed);
}

void build_cells() {
	for(int row{}; row < k_workspace_row; ++row) {
		for(int column{}; column < k_workspace_column; ++column) {
			const Handle h{context->create_rect(n.grid,
				{
					.frame_ =
					{
						.x_      = static_cast<float>(column) * (workspace_width + k_workspace_gap),
						.y_      = static_cast<float>(row) * (workspace_height + k_workspace_gap),
						.width_  = workspace_width,
						.height_ = workspace_height,
					},
					.color_  = k_cell_color,
					.radius_ = k_workspace_radius,
				}),};
			set_fixed(h);
			context->set_clip(h, true);
			n.cells[static_cast<size_t>(row * k_workspace_column + column)] = h;
		}
	}
}

struct WallpaperJob final : Worker::Job {
	string                  path;
	int                     width{};
	int                     height{};
	uint32_t                visit{};
	optional<Image::Pixels> pixels;

	void run() override { pixels = Image::load_cover(path.c_str(), width, height); }

	void finish() override {
		if(!pixels || !n.grid || visit != current_visit)
			return;
		Texture wallpaper{};
		wallpaper.upload(pixels->width_, pixels->height_, pixels->format_, pixels->data_);
		for(const Handle h : n.wallpapers)
			context->image(h).set_texture(wallpaper.share());
		Island::request_redraw(true);
	}
};

// The nodes are made at once, to lie below the windows; their texture follows from the worker.
void build_wallpapers() {
	for(size_t i{}; i < n.cells.size(); ++i) {
		n.wallpapers[i] = context->create_image(n.cells[i],
			{.frame_ = {.width_ = workspace_width, .height_ = workspace_height}});
		set_fixed(n.wallpapers[i]);
	}

	const string& path{Settings::get_settings().wallpaper_path_};
	if(path.empty())
		return;

	const float scale{Renderer::get_text_scale()};
	auto        job{make_unique<WallpaperJob>()};
	job->path   = path;
	job->width  = static_cast<int>(lround(workspace_width * scale));
	job->height = static_cast<int>(lround(workspace_height * scale));
	job->visit  = ++current_visit;
	Worker::post(std::move(job));
}

// Where the window lies in its cell. The usable area of its own monitor fills the cell, so a window of another
// monitor fits as well.
optional<Frame> frame_in_cell(const WmInfo::Window& window) {
	const auto monitors{WmInfo::get_monitors()};
	const auto monitor{ranges::find(monitors, window.monitor, &WmInfo::Monitor::id)};
	if(monitor == monitors.end())
		return nullopt;

	const auto [left, top, right, bottom]{monitor->reserved};
	const int usable_w{monitor->width - left - right};
	const int usable_h{monitor->height - top - bottom};
	if(usable_w <= 0 || usable_h <= 0)
		return nullopt;

	const float scale_x{workspace_width / static_cast<float>(usable_w)};
	const float scale_y{workspace_height / static_cast<float>(usable_h)};
	return Frame{
		.x_      = static_cast<float>(window.x - monitor->x - left) * scale_x,
		.y_      = static_cast<float>(window.y - monitor->y - top) * scale_y,
		.width_  = static_cast<float>(window.width) * scale_x,
		.height_ = static_cast<float>(window.height) * scale_y,
	};
}

WindowNode make_window(const Placement& p) {
	const Handle box{context->create_rect(n.cells[static_cast<size_t>(p.workspace - 1)],
		{.frame_ = p.frame, .color_ = k_window_color, .radius_ = k_window_radius})};
	const Handle image{context->create_image(box,
		{.frame_ = {.width_ = p.frame.width_, .height_ = p.frame.height_}, .radius_ = k_window_radius})};
	set_fixed(box);
	set_fixed(image);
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

void sync_windows() {
	vector<WmInfo::Window> windows{};
	ranges::copy_if(WmInfo::Windows::get_windows(), back_inserter(windows), [](const WmInfo::Window& w) {
		return !w.is_hidden && w.workspace >= 1 && w.workspace <= static_cast<int32_t>(n.cells.size());
	});
	// Nodes are drawn in creation order: floating windows above tiled ones, recently focused ones on top.
	ranges::sort(windows, {}, [](const WmInfo::Window& w) { return tuple{w.is_floating, -int{w.focus_order}}; });

	vector<Placement> placements{};
	placements.reserve(windows.size());
	for(const WmInfo::Window& w : windows)
		if(const auto frame{frame_in_cell(w)})
			placements.push_back({.address = w.address, .workspace = w.workspace, .frame = *frame});

	const auto identity{[](const Placement& p) { return pair{p.address, p.workspace}; }};
	const auto node_identity{[&identity](const WindowNode& w) { return identity(w.placement); }};
	if(ranges::equal(placements, n.windows, {}, identity, node_identity)) {
		for(size_t i{}; i < placements.size(); ++i) {
			WindowNode&  w{n.windows[i]};
			const Frame& f{placements[i].frame};
			if(w.placement.frame == f)
				continue;
			w.placement.frame = f;
			context->set_pos(w.box, f.x_, f.y_);
			context->set_size(w.box, f.width_, f.height_);
			context->set_size(w.image, f.width_, f.height_);
		}
		return;
	}

	// The scene cannot reorder or reparent nodes, so a new order or workspace rebuilds them all.
	for(const WindowNode& w : n.windows) {
		context->destroy(w.box);
		if(!ranges::contains(placements, w.placement.address, &Placement::address))
			WmInfo::Windows::unwatch(w.placement.address);
	}
	n.windows.clear();
	n.windows.reserve(placements.size());
	for(const Placement& p : placements) {
		n.windows.push_back(make_window(p));
		WmInfo::Windows::watch(p.address);
	}
	sync_images();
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
	Island::request_redraw(true);
}

}

void WorkspaceOverview::start(Object::Context& arg_context, Object::Handle arg_page,
	pair<float, float>                         workspace_size) {
	context          = &arg_context;
	page             = arg_page;
	workspace_width  = workspace_size.first;
	workspace_height = workspace_size.second;

	context->set_clip(page, true);
	context->set_layout(page, {.padding_ = {.top_ = k_page_padding}, .justify_ = Object::Justify::Center});

	n.grid = context->create_group(page,
	{
		.width_  = workspace_width * k_workspace_column + k_workspace_gap * (k_workspace_column - 1),
		.height_ = workspace_height * k_workspace_row + k_workspace_gap * (k_workspace_row - 1),
	});
	context->set_size_mode(n.grid, Object::Axis::Horizontal, Object::SizeMode::Fixed);
	context->set_size_mode(n.grid, Object::Axis::Vertical, Object::SizeMode::Fixed);

	build_cells();
	build_wallpapers();

	WmInfo::set_listener(on_wm_update);
	WmInfo::Windows::start({.image_scale = k_workspace_scale});
	sync_windows();
}

void WorkspaceOverview::stop() {
	if(!n.grid)
		return;
	WmInfo::set_listener(nullptr);
	WmInfo::Windows::stop();
	context->destroy(n.grid);
	context->clear_layout(page);
	context->set_clip(page, false);
	n = {};
}
