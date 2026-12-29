#include "luancher.hpp"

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

struct Instance {
	optional<Wayland::Surface> surface{}; // first, so that it is destroyed last
	Object::Context            ctx{};
	Object::Handle             card{}; // null before the first frame
	FontHandle                 font{};
	bool                       should_redraw{true};
};

unique_ptr<Instance> launcher{};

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
}

bool is_frame_wanted() {
	return launcher && (launcher->should_redraw || launcher->ctx.is_animating());
}

void on_key(void*, const Wayland::KeyEvent& event) {
	if(event.keysym == XKB_KEY_Escape && !event.is_repeat)
		Luancher::stop();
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

void Luancher::start() {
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
	launcher          = std::move(next);
	launcher->surface = Wayland::Surface::create(desc);
	launcher->surface->set_keyboard_focusable(true);

}

void Luancher::draw_if_ready() {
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

void Luancher::stop() {
	if(!launcher) {
		return;
	}
	const FontHandle font{launcher->font};
	launcher.reset();
	if(font.id_) {
		Api::unload_font(font);
	}
}
