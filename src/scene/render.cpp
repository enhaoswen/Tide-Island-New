#include "render.hpp"

#include <cstdint>

#include "graphics/renderer.hpp"

namespace Object {

struct Drawer {
	static void node(Context& c, uint16_t i, const Placed& parent, float alpha) {
		const Node& n{c.nodes_[i]};
		if(!(n.flags_ & Flag::k_visible))
			return;

		alpha *= static_cast<float>(n.opacity_) * (1.f / 255.f);
		if(alpha <= 0.f)
			return;

		const Placed p{c.place(n, parent)};
		const Frame& abs{p.frame_};

		float radius{0.f};
		switch(n.kind_) {
			case Kind::Group:
				break;
			case Kind::Rect: {
				const RectData& d{c.rects_[n.data_]};
				radius = d.radius_ * p.scale_;
				Renderer::draw_rect(abs, d.color_, radius, alpha);
				break;
			}
			case Kind::Image: {
				const ImageData& d{c.images_[n.data_]};
				radius = d.radius_ * p.scale_;
				Renderer::draw_image(abs, d.texture_, d.uv_, d.tint_, radius, alpha);
				break;
			}
			case Kind::Text: {
				TextData& d{c.texts_[n.data_]};
				// Text keeps its size when an ancestor scales; only its position follows.
				const Frame f{Object::Context::prepare_text_draw(d, without_scale(abs, p.scale_))};
				Renderer::draw_text(f, d.texture_, d.font_, d.color_, alpha);
				break;
			}
			case Kind::Ring: {
				const RingData& d{c.rings_[n.data_]};
				Renderer::draw_ring(abs, d.color_, d.track_, d.progress_, d.thickness_ * p.scale_, alpha);
				break;
			}
		}

		const bool is_clip{(n.flags_ & Flag::k_clip) != 0};
		if(is_clip)
			Renderer::push_clip(abs, radius);

		for(uint16_t ch = n.first_; ch != k_none; ch = c.nodes_[ch].next_)
			node(c, ch, p, alpha);

		if(is_clip)
			Renderer::pop_clip();
	}

	static void all(Context& c) {
		for(const Handle root : c.roots_)
			node(c, root.id_, Placed{}, 1.f);
	}
};

void draw(Context& ctx) {
	Drawer::all(ctx);
}

}
