#include "launcher.hpp"

#include <xkbcommon/xkbcommon-keysyms.h>
#include "app/API.hpp"
#include "app/settings.hpp"
#include "backend/wayland.hpp"
#include "backend/effects/compositor_effects.hpp"
#include "backend/wminfo/wminfo.hpp"
#include "graphics/renderer.hpp"
#include "scene/context.hpp"
#include "scene/render.hpp"


#include <memory>
#include <optional>
#include <vector>

using namespace std;

namespace {

constexpr uint16_t k_default_width{500};
constexpr uint16_t k_default_height{50};
constexpr float    k_window_radius{9};

constexpr float k_icon_size{17};
constexpr Color k_icon_color{"#FFFFFFFF"};

struct Instance {
	optional<Wayland::Surface> surface{}; // first, so that it is destroyed last
	Object::Context            ctx{};
	Object::Handle             card{}; // null before the first frame
	FontHandle                 font{};
	bool                       should_redraw{true};
};

unique_ptr<Instance> launcher{};

float sd_search(float x, float y) {
	constexpr float k_half_stroke{0.7f};
	const float     lens{abs(hypot(x - 7.4f, y - 7.4f) - 5.4f)};
	const float     t{clamp((x + y - 23.f) / 7.f, 0.f, 1.f)}; // along (11.5, 11.5) -> (15, 15)
	const float     handle{hypot(x - 11.5f - 3.5f * t, y - 11.5f - 3.5f * t)};
	return min(lens, handle) - k_half_stroke;
}

Texture raster_search(float scale, float sub_x, float sub_y, uintptr_t) {
	scale = max(scale, 1.f);
	const int           width{static_cast<int>(ceil(k_icon_size * scale + sub_x))};
	const int           height{static_cast<int>(ceil(k_icon_size * scale + sub_y))};
	PageVector<uint8_t> pixels(static_cast<size_t>(width) * static_cast<size_t>(height));

	size_t i{0};
	for(int y{0}; y < height; ++y)
		for(int x{0}; x < width; ++x) {
			const float px{(static_cast<float>(x) + 0.5f - sub_x) / scale};
			const float py{(static_cast<float>(y) + 0.5f - sub_y) / scale};
			const float coverage{clamp(0.5f - sd_search(px, py) * scale, 0.f, 1.f)};
			pixels[i++] = static_cast<uint8_t>(lround(coverage * 255.f));
		}

	Texture texture{};
	texture.upload(width, height, Texture::Format::R8, pixels);
	texture.set_scale(scale);
	return texture;
}

void build_scene() {
	auto&                ctx  = launcher->ctx;
	const Object::Handle root = ctx.get_root();
	ctx.set_layout(root, {.align_ = Object::Alignment::Center, .justify_ = Object::Justify::Center});

	launcher->card = ctx.create_rect(root,
	{
		.frame_  = {.width_ = k_default_width, .height_ = k_default_height},
		.color_  = Config::get_config().color,
		.radius_ = k_window_radius,
	});

	launcher->font = Api::load_font("Sans Serif", 16);

	const Object::Handle icon{ctx.create_text(launcher->card, {.frame_ = {.x_ = 16.f, .y_ = 16.5f}})};
	ctx.text(icon).set_color(k_icon_color).set_raster(raster_search, 0);
}

bool is_frame_wanted() {
	return launcher && (launcher->should_redraw || launcher->ctx.is_animating());
}

void on_key(void*, const Wayland::KeyEvent& event) {
	if(event.keysym == XKB_KEY_Escape && !event.is_repeat)
		Launcher::stop();
}

void sync_blur() {
	auto&      surface{*launcher->surface};
	const bool is_blur{Settings::get_settings().is_blur_};
	surface.set_blur(is_blur);
	if(!is_blur)
		return;

	surface.set_blur_shaped(CompositorEffects::is_blur_shaped());
	const auto& ctx{launcher->ctx};
	const Frame f{ctx.get_absolute_frame(launcher->card)};
	surface.set_blur_shape(f.x_,
		f.y_,
		f.width_,
		f.height_,
		k_window_radius * ctx.get_absolute_scale(launcher->card));
}

}

void Launcher::start() {
	if(launcher) {
		return;
	}

	Wayland::SurfaceDesc const desc{
		.layer                = Wayland::Layer::Overlay,
		.anchor               = Wayland::Anchor::All,
		.output               = WmInfo::get_focused_output(),
		.width                = k_default_width,
		.height               = k_default_height,
		.exclusive_zone       = -1,
		.scale                = Settings::get_settings().scale_,
		.accepts_input        = true,
		.should_hold_keyboard = true,

		.pointer  = {},
		.keyboard = {.key = on_key},
		.closed   = nullptr,
	};

	auto next{make_unique<Instance>()};
	next->surface = Wayland::Surface::create(desc);
	if(!next->surface)
		return;
	next->surface->set_keyboard_focusable(true);
	launcher = std::move(next);
}

void Launcher::draw_if_ready() {
	if(!is_frame_wanted() || !launcher->surface->is_frame_ready())
		return;

	auto& surface{*launcher->surface};
	auto& ctx{launcher->ctx};
	launcher->should_redraw = false;
	surface.sync();
	if(!launcher->card)
		build_scene();

	const auto [width, height]{surface.get_size()};
	ctx.set_size(ctx.get_root(), width, height);
	ctx.layout();

	sync_blur();

	Renderer::begin_frame(surface);
	Object::draw(ctx);
	Renderer::end_frame();
}

void Launcher::stop() {
	if(!launcher) {
		return;
	}
	const FontHandle font{launcher->font};
	launcher.reset();
	if(font.id_) {
		Api::unload_font(font);
	}
}
