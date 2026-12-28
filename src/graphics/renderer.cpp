#define STB_IMAGE_IMPLEMENTATION

#include "graphics/renderer.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sokol_gfx.h>

#include "backend/wayland.hpp"
#include "gpu/dmabuf.hpp"
#include "gpu/gpu_surface.hpp"
#include "graphics/text.hpp"
#include "graphics/texture.hpp"
#include "graphics/shaders/basic.glsl.h"
#include "utils/page_allocator.hpp"
// Decoded images and stb's working buffers are large; keep them out of the malloc heap.
#define STBI_MALLOC(size)     PageMemory::c_malloc(size)
#define STBI_REALLOC(p, size) PageMemory::c_realloc(p, size)
#define STBI_FREE(p)          PageMemory::c_free(p)
#include "stb_image.h"
#include "utils/log.hpp"

#ifdef __GLIBC__
#include <malloc.h>
#endif

using namespace std;

namespace {

struct RectVert {
	float p1_x_{}, p1_y_{};
	float p1_r_{}, p1_g_{}, p1_b_{}, p1_a_{};

	float p2_x_{}, p2_y_{};
	float p2_r_{}, p2_g_{}, p2_b_{}, p2_a_{};

	float p3_x_{}, p3_y_{};
	float p3_r_{}, p3_g_{}, p3_b_{}, p3_a_{};

	float p4_x_{}, p4_y_{};
	float p4_r_{}, p4_g_{}, p4_b_{}, p4_a_{};
};

struct ImgVert {
	float p1_x_{}, p1_y_{};
	float p1_u_{}, p1_v_{};

	float p2_x_{}, p2_y_{};
	float p2_u_{}, p2_v_{};

	float p3_x_{}, p3_y_{};
	float p3_u_{}, p3_v_{};

	float p4_x_{}, p4_y_{};
	float p4_u_{}, p4_v_{};
};

sg_shader   rectangle_shader{};
sg_pipeline rectangle_pipeline{};
sg_buffer   rect_vertex_buffer{};

sg_shader   image_shader{};
sg_pipeline image_pipeline{};
sg_buffer   image_vertex_buffer{};

sg_shader   text_shader{};
sg_pipeline text_pipeline{};
sg_shader   ring_shader{};
sg_pipeline ring_pipeline{};

sg_sampler image_sampler{};
sg_sampler text_sampler{};

uint64_t frame_index{};

const Wayland::Surface* target{};
Wayland::Surface*       drawn_surface{}; // set between begin_frame and end_frame

// The scissor bounds every clip's rectangle; rounded corners are cut in the
// fragment shaders from clip_state, which holds the active rounded clips.
struct SavedClip {
	array<int, 4> scissor_{};
	int           rounded_count_{};
};

constexpr int k_max_rounded_clips{4};

array<int, 4>     current_clip{-1, -1, -1, -1};
vector<SavedClip> clip_stack{};
clip_uniform_t    clip_state{};

RectVert rectangle_vertices(const Frame frame, const array<float, 4> color) {
	const float left{frame.x_};
	const float top{frame.y_};
	const float right{left + frame.width_};
	const float bottom{top + frame.height_};

	// x, y, r, g, b, a

	return {
		.p1_x_ = left,
		.p1_y_ = top,
		.p1_r_ = color[0],
		.p1_g_ = color[1],
		.p1_b_ = color[2],
		.p1_a_ = color[3],
		.p2_x_ = right,
		.p2_y_ = top,
		.p2_r_ = color[0],
		.p2_g_ = color[1],
		.p2_b_ = color[2],
		.p2_a_ = color[3],
		.p3_x_ = left,
		.p3_y_ = bottom,
		.p3_r_ = color[0],
		.p3_g_ = color[1],
		.p3_b_ = color[2],
		.p3_a_ = color[3],
		.p4_x_ = right,
		.p4_y_ = bottom,
		.p4_r_ = color[0],
		.p4_g_ = color[1],
		.p4_b_ = color[2],
		.p4_a_ = color[3],
	};
}

ImgVert image_vertices(const Frame frame, const UvRect& uv = {}) {
	const float left{frame.x_};
	const float top{frame.y_};
	const float right{left + frame.width_};
	const float bottom{top + frame.height_};

	return {
		// x, y, u, v
		.p1_x_ = left,
		.p1_y_ = top,
		.p1_u_ = uv.u0_,
		.p1_v_ = uv.v0_,
		.p2_x_ = right,
		.p2_y_ = top,
		.p2_u_ = uv.u1_,
		.p2_v_ = uv.v0_,
		.p3_x_ = left,
		.p3_y_ = bottom,
		.p3_u_ = uv.u0_,
		.p3_v_ = uv.v1_,
		.p4_x_ = right,
		.p4_y_ = bottom,
		.p4_u_ = uv.u1_,
		.p4_v_ = uv.v1_,
	};
}

Frame snap_to_pixels(Frame frame) {
	const auto  surface{drawn_surface->get_size()};
	const auto  buffer{drawn_surface->get_buffer_size()};
	const float scale_x{static_cast<float>(buffer[0]) / surface[0]};
	const float scale_y{static_cast<float>(buffer[1]) / surface[1]};
	frame.x_ = round(frame.x_ * scale_x) / scale_x;
	frame.y_ = round(frame.y_ * scale_y) / scale_y;
	return frame;
}

rect_proj_uniform_t projection() {
	const auto surface_size{drawn_surface->get_size()};

	rect_proj_uniform_t result{};
	result.proj[0]  = 2.f / surface_size[0];
	result.proj[5]  = -2.f / surface_size[1];
	result.proj[10] = 1.f;
	result.proj[12] = -1.f;
	result.proj[13] = 1.f;
	result.proj[15] = 1.f;
	return result;
}

template<typename T>
T radius_uniform(const Frame frame, float radius) {
	T result{};
	result.center[0]    = frame.x_ + frame.width_ / 2.f;
	result.center[1]    = frame.y_ + frame.height_ / 2.f;
	result.half_size[0] = frame.width_ / 2.f;
	result.half_size[1] = frame.height_ / 2.f;
	result.radius       = radius;
	return result;
}

void enable_blending(sg_pipeline_desc& descriptor) {
	auto& blend{descriptor.colors[0].blend};
	blend.enabled          = true;
	blend.src_factor_rgb   = SG_BLENDFACTOR_SRC_ALPHA;
	blend.dst_factor_rgb   = SG_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
	blend.src_factor_alpha = SG_BLENDFACTOR_ONE;
	blend.dst_factor_alpha = SG_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
}

sg_swapchain swapchain() {
	const auto buffer{drawn_surface->get_buffer_size()};
	return GpuSurface::acquire(*drawn_surface->get_window(), buffer[0], buffer[1]);
}

// Vulkan updates dynamic_update buffers through a synchronous staging copy that idles
// the queue on every append; stream_update records the copy into the frame instead.
void set_vertex_usage(sg_buffer_desc& desc) {
	if(sg_query_backend() == SG_BACKEND_VULKAN)
		desc.usage.stream_update = true;
	else
		desc.usage.dynamic_update = true;
}

[[nodiscard]] float clamp_radius(float radius, const Frame& frame) {
	return clamp(radius, 0.f, min(frame.width_, frame.height_) * 0.5f);
}

// Logical frame -> scissor rect in buffer pixels, clamped to the surface.
array<int, 4> frame_to_scissor(const Frame& frame) {
	const auto  surface{drawn_surface->get_size()};
	const auto  buffer{drawn_surface->get_buffer_size()};
	const float scale_x{static_cast<float>(buffer[0]) / surface[0]};
	const float scale_y{static_cast<float>(buffer[1]) / surface[1]};
	const int   x{static_cast<int>(round(clamp(frame.x_, 0.f, surface[0]) * scale_x))};
	const int   y{static_cast<int>(round(clamp(frame.y_, 0.f, surface[1]) * scale_y))};
	const int   right{
		static_cast<int>(round(clamp(frame.x_ + frame.width_, 0.f, surface[0]) * scale_x)),};
	const int bottom{
		static_cast<int>(round(clamp(frame.y_ + frame.height_, 0.f, surface[1]) * scale_y)),};
	return {x, y, max(0, right - x), max(0, bottom - y)};
}

array<int, 4> intersect_scissor(const array<int, 4>& a, const array<int, 4>& b) {
	const int x{max(a[0], b[0])};
	const int y{max(a[1], b[1])};
	const int right{min(a[0] + a[2], b[0] + b[2])};
	const int bottom{min(a[1] + a[3], b[1] + b[3])};
	return {x, y, max(0, right - x), max(0, bottom - y)};
}

void apply_scissor(const array<int, 4>& clip) {
	if(clip == current_clip)
		return;
	sg_apply_scissor_rect(clip[0], clip[1], clip[2], clip[3], true);
	current_clip = clip;
}

void apply_clip_uniform() {
	sg_apply_uniforms(UB_clip_uniform, SG_RANGE(clip_state));
}

// sokol expects the callback not to return on panic (level 0) once a logger is installed.
void sokol_log(const char* tag,
	uint32_t               level,
	uint32_t               item,
	const char*            message,
	uint32_t               line,
	const char* /*filename*/,
	void* /*user_data*/) {
	const string_view text{message ? message : "no message in release builds"};
	switch(level) {
		case 0:
			Log::logger(Log::LogLevel::Error, "{}: panic, item={}, line={}: {}", tag, item, line, text);
			abort();
		case 1:
			Log::logger(Log::LogLevel::Error, "{}: item={}, line={}: {}", tag, item, line, text);
			break;
		case 2:
			Log::logger(Log::LogLevel::Warning, "{}: item={}, line={}: {}", tag, item, line, text);
			break;
		default:
			Log::logger(Log::LogLevel::Debug, "{}: item={}: {}", tag, item, text);
			break;
	}
}

}

namespace Renderer {
void init() {
	// sokol environment init

	sg_desc descriptor{};
	descriptor.logger.func                       = sokol_log;
	descriptor.environment                       = GpuSurface::get_environment();
	// The defaults (4 MB uniforms, 4 + 2*16 + 2*16 MB Vulkan staging/descriptors) are
	// sized for games; a few hundred quads per frame need a fraction of that.
	// Ignored by the GL backends, apart from the uniform size.
	descriptor.uniform_buffer_size               = 512 * 1024;
	descriptor.vulkan.copy_staging_buffer_size   = 512 * 1024;
	descriptor.vulkan.stream_staging_buffer_size = 256 * 1024;
	descriptor.vulkan.descriptor_buffer_size     = 256 * 1024;
	sg_setup(&descriptor);
	if(!sg_isvalid()) {
		Log::fatal("Failed to initialize Sokol");
	}

	// rectangle environment init

	rectangle_shader = sg_make_shader(rectangle_shader_desc(sg_query_backend()));

	sg_pipeline_desc rectangle_pipe_desc{};

	rectangle_pipe_desc.shader                                       = rectangle_shader;
	rectangle_pipe_desc.layout.attrs[ATTR_rectangle_position].format = SG_VERTEXFORMAT_FLOAT2;
	rectangle_pipe_desc.layout.attrs[ATTR_rectangle_color].format    = SG_VERTEXFORMAT_FLOAT4;
	rectangle_pipe_desc.primitive_type                               = SG_PRIMITIVETYPE_TRIANGLE_STRIP;
	enable_blending(rectangle_pipe_desc);
	rectangle_pipeline = sg_make_pipeline(&rectangle_pipe_desc);

	sg_buffer_desc rectangle_buffer_desc{};
	rectangle_buffer_desc.size  = 16 * 1024;
	rectangle_buffer_desc.label = "rect_vertex_buffer";
	set_vertex_usage(rectangle_buffer_desc);
	rect_vertex_buffer = sg_make_buffer(&rectangle_buffer_desc);

	// image environment init

	image_shader = sg_make_shader(image_shader_desc(sg_query_backend()));

	sg_pipeline_desc image_pipe_desc{};

	image_pipe_desc.shader                                   = image_shader;
	image_pipe_desc.layout.attrs[ATTR_image_position].format = SG_VERTEXFORMAT_FLOAT2;
	image_pipe_desc.layout.attrs[ATTR_image_coord].format    = SG_VERTEXFORMAT_FLOAT2;
	image_pipe_desc.primitive_type                           = SG_PRIMITIVETYPE_TRIANGLE_STRIP;
	enable_blending(image_pipe_desc);
	image_pipeline = sg_make_pipeline(image_pipe_desc);

	sg_buffer_desc image_buffer_desc{};
	image_buffer_desc.size  = 1024 * 1024;
	image_buffer_desc.label = "image_vertex_buffer";
	set_vertex_usage(image_buffer_desc);
	image_vertex_buffer = sg_make_buffer(&image_buffer_desc);

	// text environment init

	text_shader = sg_make_shader(text_shader_desc(sg_query_backend()));

	sg_pipeline_desc text_pipe_desc{};
	text_pipe_desc.shader                                  = text_shader;
	text_pipe_desc.layout.attrs[ATTR_text_position].format = SG_VERTEXFORMAT_FLOAT2;
	text_pipe_desc.layout.attrs[ATTR_text_coord].format    = SG_VERTEXFORMAT_FLOAT2;
	text_pipe_desc.primitive_type                          = SG_PRIMITIVETYPE_TRIANGLE_STRIP;
	enable_blending(text_pipe_desc);
	text_pipeline = sg_make_pipeline(text_pipe_desc);

	ring_shader = sg_make_shader(ring_shader_desc(sg_query_backend()));

	sg_pipeline_desc ring_pipe_desc{};
	ring_pipe_desc.shader                                  = ring_shader;
	ring_pipe_desc.layout.attrs[ATTR_ring_position].format = SG_VERTEXFORMAT_FLOAT2;
	ring_pipe_desc.layout.buffers[0].stride                = 4 * sizeof(float);
	ring_pipe_desc.primitive_type                          = SG_PRIMITIVETYPE_TRIANGLE_STRIP;
	enable_blending(ring_pipe_desc);
	ring_pipeline = sg_make_pipeline(ring_pipe_desc);

	if(sg_query_pipeline_state(rectangle_pipeline) != SG_RESOURCESTATE_VALID ||
		sg_query_pipeline_state(image_pipeline) != SG_RESOURCESTATE_VALID ||
		sg_query_pipeline_state(text_pipeline) != SG_RESOURCESTATE_VALID ||
		sg_query_pipeline_state(ring_pipeline) != SG_RESOURCESTATE_VALID) {
		Log::fatal("Renderer pipeline is invalid (shader compile error?)");
	}

	sg_sampler_desc sampler_desc{};
	sampler_desc.min_filter = SG_FILTER_LINEAR;
	sampler_desc.mag_filter = SG_FILTER_LINEAR;
	sampler_desc.wrap_u     = SG_WRAP_CLAMP_TO_EDGE;
	sampler_desc.wrap_v     = SG_WRAP_CLAMP_TO_EDGE;
	image_sampler           = sg_make_sampler(&sampler_desc);

	sampler_desc.min_filter = SG_FILTER_NEAREST;
	sampler_desc.mag_filter = SG_FILTER_NEAREST;
	text_sampler            = sg_make_sampler(&sampler_desc);
	if(sg_query_sampler_state(image_sampler) != SG_RESOURCESTATE_VALID ||
		sg_query_sampler_state(text_sampler) != SG_RESOURCESTATE_VALID) {
		Log::fatal("Failed to create shared samplers");
	}

	Dmabuf::init();

	// release mem

	GpuSurface::finish();
#ifdef __GLIBC__
	static_cast<void>(malloc_trim(0));
#endif
}

void shutdown() {
	if(!sg_isvalid())
		return;
	Dmabuf::shutdown();
	sg_shutdown();
}

void set_target(const Wayland::Surface* surface) {
	target = surface;
}

void begin_frame(Wayland::Surface& surface) {
	if(drawn_surface || !surface.get_window()) {
		Log::fatal("begin_frame: {}", drawn_surface ? "another frame is open" : "the surface was not synced");
	}
	drawn_surface = &surface;

	sg_pass pass{};
	pass.action.colors[0].load_action = SG_LOADACTION_CLEAR;
	pass.action.colors[0].clear_value = {0.f, 0.f, 0.f, 0.f};
	pass.swapchain                    = swapchain();

	sg_begin_pass(&pass);

	// Reset the scissor to the whole buffer; sokol may retain state from the
	// previous pass, so be explicit rather than relying on defaults.
	const auto buffer{drawn_surface->get_buffer_size()};
	current_clip = {0, 0, static_cast<int>(buffer[0]), static_cast<int>(buffer[1])};
	sg_apply_scissor_rect(0, 0, static_cast<int>(buffer[0]), static_cast<int>(buffer[1]), true);
	clip_stack.clear();
	clip_state.clip_count = 0;
}

void end_frame() {
	sg_end_pass();
	sg_commit();
	++frame_index;

	exchange(drawn_surface, nullptr)->swap_buffer();
}

uint64_t get_frame_index() {
	return frame_index;
}

Texture prepare_image(string_view path) {
	// stbi_load needs a null-terminated filename; string_view does not guarantee
	// one, so copy. Image loading is rare (startup), so the copy is negligible.
	// A grey file is a mask: one coverage byte from its alpha, or from the grey itself when it has none.
	const string file{path};
	int          width{}, height{}, channels{};
	if(!stbi_info(file.c_str(), &width, &height, &channels)) {
		Log::fatal(R"_(Failed to load picture, path="{}")_", path);
	}
	const bool                                                  is_mask{channels <= 2};
	const unique_ptr<unsigned char, decltype(&stbi_image_free)> pixels{
		stbi_load(file.c_str(), &width, &height, &channels, is_mask ? 0 : 4),
		&stbi_image_free};
	if(!pixels) {
		Log::fatal(R"_(Failed to load picture, path="{}")_", path);
	}
	// stbi_load guarantees positive dimensions and an allocation that fits size_t.
	// Texture::upload validates the dimensions and byte count at the upload boundary.
	const size_t count{static_cast<size_t>(width) * static_cast<size_t>(height)};
	if(is_mask && channels == 2)
		for(size_t i{0}; i < count; ++i)
			pixels.get()[i] = pixels.get()[i * 2 + 1];
	const size_t size{is_mask ? count : count * 4};

	Texture texture{};
	texture.upload(width, height, is_mask ? Texture::Format::R8 : Texture::Format::RGBA8, {pixels.get(), size});
	return texture;
}

float get_text_scale() {
	const Wayland::Surface* const surface{drawn_surface ? drawn_surface : target};
	return surface ? surface->get_scale() : 1.f;
}

Texture prepare_text(string_view text, FontHandle font) {
	return prepare_text(text, font, get_text_scale());
}

Texture prepare_text(string_view text, FontHandle font, float scale, float sub_x, float sub_y) {
	const Text::Bitmap bitmap{Text::draw(text, font, scale, sub_x, sub_y)};
	if(bitmap.width_ == 0 || bitmap.height_ == 0 || bitmap.pixels_.empty()) {
		return {};
	}
	if(bitmap.width_ > static_cast<unsigned>(numeric_limits<int>::max()) ||
		bitmap.height_ > static_cast<unsigned>(numeric_limits<int>::max())) {
		Log::fatal("Text bitmap dimensions are too large");
	}

	Texture texture{};
	texture.upload(static_cast<int>(bitmap.width_),
		static_cast<int>(bitmap.height_),
		Texture::Format::R8,
		bitmap.pixels_);
	texture.set_scale(scale);
	texture.set_origin(static_cast<float>(bitmap.offset_x_) / scale, static_cast<float>(bitmap.offset_y_) / scale);
	return texture;
}

void draw_rect(const Frame& frame, const Color& color, float radius, float opacity) {
	auto rgba{color.get_rgba()};
	rgba[3] *= opacity;

	const RectVert vertices{rectangle_vertices(frame, rgba)};
	const int      offset{sg_append_buffer(rect_vertex_buffer, SG_RANGE(vertices))};
	if(sg_query_buffer_overflow(rect_vertex_buffer)) {
		Log::fatal("Vertex buffer overflow");
	}

	sg_bindings bindings{};
	bindings.vertex_buffers[0]        = rect_vertex_buffer;
	bindings.vertex_buffer_offsets[0] = offset;
	sg_apply_pipeline(rectangle_pipeline);
	sg_apply_bindings(&bindings);
	const auto project{projection()};
	const auto radius_data{radius_uniform<rect_radius_uniform_t>(frame, clamp_radius(radius, frame))};
	sg_apply_uniforms(UB_rect_proj_uniform, SG_RANGE(project));
	sg_apply_uniforms(UB_rect_radius_uniform, SG_RANGE(radius_data));
	apply_clip_uniform();
	sg_draw(0, 4, 1);
}

void draw_image(const Frame& frame,
	const Texture&           texture,
	const UvRect&            uv,
	const Gradient&          tint,
	float                    radius,
	float                    opacity) {
	if(!texture.is_valid())
		return;

	// Prepared at the output resolution (within rounding): draw texel-per-pixel, as text does.
	const float px_scale{get_text_scale()};
	const float tex_w{static_cast<float>(texture.get_width()) * (uv.u1_ - uv.u0_)};
	const float tex_h{static_cast<float>(texture.get_height()) * (uv.v1_ - uv.v0_)};
	Frame       target{frame};
	if(abs(frame.width_ * px_scale - tex_w) < 1.f && abs(frame.height_ * px_scale - tex_h) < 1.f) {
		target.x_      += (frame.width_ - tex_w / px_scale) * 0.5f;
		target.y_      += (frame.height_ - tex_h / px_scale) * 0.5f;
		target.width_  = tex_w / px_scale;
		target.height_ = tex_h / px_scale;
		target         = snap_to_pixels(target);
	}
	const ImgVert vertices{image_vertices(target, uv)};
	const int     offset{sg_append_buffer(image_vertex_buffer, SG_RANGE(vertices))};
	if(sg_query_buffer_overflow(image_vertex_buffer)) {
		Log::fatal("Image vertex buffer overflow");
	}

	sg_bindings bindings{};
	bindings.vertex_buffers[0]        = image_vertex_buffer;
	bindings.vertex_buffer_offsets[0] = offset;
	bindings.samplers[SMP_smp]        = image_sampler;
	bindings.views[VIEW_tex]          = sg_view(texture.get_view_id());
	sg_apply_pipeline(image_pipeline);
	sg_apply_bindings(&bindings);

	const auto project{projection()};
	sg_apply_uniforms(UB_img_proj, SG_RANGE(project));
	const auto radius_data{radius_uniform<img_radius_uniform_t>(frame, clamp_radius(radius, frame))};
	sg_apply_uniforms(UB_img_radius_uniform, SG_RANGE(radius_data));

	// The gradient line runs through the center, long enough that its ends touch the corners.
	const float rad{tint.angle_ * numbers::pi_v<float> / 180.f};
	const float dx{cos(rad)}, dy{sin(rad)};
	const float half{(abs(frame.width_ * dx) + abs(frame.height_ * dy)) * .5f};
	const float cx{frame.x_ + frame.width_ * .5f}, cy{frame.y_ + frame.height_ * .5f};

	img_params_t params{};
	ranges::copy(tint.from_.get_rgba(), params.tint);
	ranges::copy(tint.to_.get_rgba(), params.tint_to);
	params.tint[3]    *= opacity;
	params.tint_to[3] *= opacity;
	params.line[0]    = cx - dx * half;
	params.line[1]    = cy - dy * half;
	params.line[2]    = cx + dx * half;
	params.line[3]    = cy + dy * half;
	params.is_mask    = texture.is_mask() ? 1.f : 0.f;
	sg_apply_uniforms(UB_img_params, SG_RANGE(params));
	apply_clip_uniform();
	sg_draw(0, 4, 1);
}

void draw_text(const Frame& frame, const Texture& texture, FontHandle /*font*/, const Color& color, float opacity) {
	if(!texture.is_valid())
		return;

	// Texels only map 1:1 to pixels at the natural size; when stretched, nearest sampling
	// duplicates whole columns and snapping makes it step, so filter and place it exactly.
	const float px_scale{get_text_scale()};
	const bool  is_stretched{abs(frame.width_ * px_scale - static_cast<float>(texture.get_width())) > 0.01f ||
		abs(frame.height_ * px_scale - static_cast<float>(texture.get_height())) > 0.01f};

	// Snap the origin to the physical pixel grid. At fractional scales a
	// half-pixel offset resamples every glyph and makes text look blurry.
	const Frame snapped{is_stretched ? frame : snap_to_pixels(frame)};

	const ImgVert vertices{image_vertices(snapped)};
	const int     offset{sg_append_buffer(image_vertex_buffer, SG_RANGE(vertices))};
	if(sg_query_buffer_overflow(image_vertex_buffer)) {
		Log::fatal("Text vertex buffer overflow");
	}

	sg_bindings bindings{};
	bindings.vertex_buffers[0]        = image_vertex_buffer;
	bindings.vertex_buffer_offsets[0] = offset;
	bindings.samplers[SMP_smp]        = is_stretched ? image_sampler : text_sampler;
	bindings.views[VIEW_tex]          = sg_view(texture.get_view_id());
	sg_apply_pipeline(text_pipeline);
	sg_apply_bindings(&bindings);

	const auto project{projection()};
	sg_apply_uniforms(UB_img_proj, SG_RANGE(project));

	const auto    rgba{color.get_rgba()};
	text_params_t params{};
	ranges::copy(rgba, params.color);
	params.color[3] *= opacity;
	sg_apply_uniforms(UB_text_params, SG_RANGE(params));
	apply_clip_uniform();
	sg_draw(0, 4, 1);
}

void draw_ring(const Frame& frame,
	const Color&            color,
	const Color&            track,
	float                   progress,
	float                   thickness,
	float                   opacity) {
	const float diameter{min(frame.width_, frame.height_)};
	thickness = min(thickness, diameter * 0.5f);
	if(!(thickness > 0.f))
		return;

	// Grown by a pixel so the outer edge's antialiasing is not cut off by the quad.
	const Frame   quad{frame.x_ - 1.f, frame.y_ - 1.f, frame.width_ + 2.f, frame.height_ + 2.f};
	const ImgVert vertices{image_vertices(quad)};
	const int     offset{sg_append_buffer(image_vertex_buffer, SG_RANGE(vertices))};
	if(sg_query_buffer_overflow(image_vertex_buffer)) {
		Log::fatal("Ring vertex buffer overflow");
	}

	sg_bindings bindings{};
	bindings.vertex_buffers[0]        = image_vertex_buffer;
	bindings.vertex_buffer_offsets[0] = offset;
	sg_apply_pipeline(ring_pipeline);
	sg_apply_bindings(&bindings);

	const auto project{projection()};
	sg_apply_uniforms(UB_img_proj, SG_RANGE(project));

	ring_params_t params{};
	const auto    fg{color.get_rgba()};
	const auto    bg{track.get_rgba()};
	copy(fg.begin(), fg.end(), params.color);
	copy(bg.begin(), bg.end(), params.track);
	params.color[3]    *= opacity;
	params.track[3]    *= opacity;
	params.geometry[0] = frame.x_ + frame.width_ * 0.5f;
	params.geometry[1] = frame.y_ + frame.height_ * 0.5f;
	params.geometry[2] = (diameter - thickness) * 0.5f;
	params.geometry[3] = thickness * 0.5f;
	params.arc[0]      = clamp(progress, 0.f, 1.f);
	sg_apply_uniforms(UB_ring_params, SG_RANGE(params));
	apply_clip_uniform();
	sg_draw(0, 4, 1);
}

void push_clip(const Frame& frame, float radius) {
	const array<int, 4> next{intersect_scissor(current_clip, frame_to_scissor(frame))};
	clip_stack.push_back({.scissor_ = current_clip, .rounded_count_ = clip_state.clip_count});
	apply_scissor(next);

	radius = clamp_radius(radius, frame);
	if(radius <= 0.f)
		return; // the scissor alone is exact for square corners
	if(clip_state.clip_count >= k_max_rounded_clips) {
		static bool has_warned{false};
		if(!has_warned) {
			Log::logger(Log::LogLevel::Warning,
				"Rounded clips nested deeper than {}; extra ones keep square corners",
				k_max_rounded_clips);
			has_warned = true;
		}
		return;
	}

	const int i{clip_state.clip_count++};
	clip_state.clip_rects[i][0] = frame.x_ + frame.width_ * 0.5f;
	clip_state.clip_rects[i][1] = frame.y_ + frame.height_ * 0.5f;
	clip_state.clip_rects[i][2] = frame.width_ * 0.5f;
	clip_state.clip_rects[i][3] = frame.height_ * 0.5f;
	clip_state.clip_radii[i]    = radius;
}

void pop_clip() {
	if(clip_stack.empty())
		return;
	const SavedClip prev{clip_stack.back()};
	clip_stack.pop_back();
	apply_scissor(prev.scissor_);
	clip_state.clip_count = prev.rounded_count_;
}

}
