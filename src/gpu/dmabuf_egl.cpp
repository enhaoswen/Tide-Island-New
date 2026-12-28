#include <algorithm>
#include <filesystem>
#include <format>
#include <memory>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <fcntl.h>
#include <gbm.h>
#include <GLES3/gl3.h>
#include <sokol_gfx.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <GLES2/gl2ext.h> // needs gl3.h

#include "gpu/dmabuf.hpp"
#include "utils/log.hpp"

using namespace std;

namespace {

constexpr const char* k_vertex_shader{R"(#version 300 es
void main() {
	vec2 corner = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
	gl_Position = vec4(corner * 2.0 - 1.0, 0.0, 1.0);
}
)"};

// The same integer arithmetic as average() in backend/wminfo/downscale.cpp, so both paths give equal pixels.
constexpr const char* k_fragment_shader{R"(#version 300 es
precision highp float;
precision highp int;
uniform highp sampler2D source;
uniform ivec2 size;
out vec4 color;
void main() {
	ivec2 extent = textureSize(source, 0);
	ivec2 pixel  = ivec2(gl_FragCoord.xy);
	ivec2 from   = pixel * extent / size;
	ivec2 to     = (pixel + 1) * extent / size;
	uvec4 sum    = uvec4(0);
	for(int y = from.y; y < to.y; ++y)
		for(int x = from.x; x < to.x; ++x)
			sum += uvec4(texelFetch(source, ivec2(x, y), 0) * 255.0 + 0.5);
	if(sum.a == 0u) {
		color = vec4(0.0);
		return;
	}
	uint count  = uint((to.x - from.x) * (to.y - from.y));
	uvec3 rgb   = min(uvec3(255), (sum.rgb * 255u + sum.a / 2u) / sum.a);
	uint  alpha = (sum.a + count / 2u) / count;
	color = vec4(uvec4(rgb, alpha)) / 255.0;
}
)"};

struct FreeDevice {
	void operator()(gbm_device* device) const {
		const int fd{gbm_device_get_fd(device)};
		gbm_device_destroy(device);
		close(fd);
	}
};

struct FreeBo {
	void operator()(gbm_bo* bo) const { gbm_bo_destroy(bo); }
};

using DevicePtr = unique_ptr<gbm_device, FreeDevice>;
using BoPtr     = unique_ptr<gbm_bo, FreeBo>;

PFNEGLCREATEIMAGEKHRPROC            create_image{};
PFNEGLDESTROYIMAGEKHRPROC           destroy_image{};
PFNEGLQUERYDMABUFMODIFIERSEXTPROC   query_modifiers{};
PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target_texture{};

GLuint program{};
GLint  size_location{-1};

DevicePtr gbm{};

// The target is kept from frame to frame, at the largest size asked for.
GLuint   target{};
GLuint   framebuffer{};
uint32_t target_width{};
uint32_t target_height{};

GLuint compile(GLenum type, const char* source) {
	const GLuint shader{glCreateShader(type)};
	glShaderSource(shader, 1, &source, nullptr);
	glCompileShader(shader);
	return shader;
}

GLuint link_program() {
	const GLuint vertex{compile(GL_VERTEX_SHADER, k_vertex_shader)};
	const GLuint fragment{compile(GL_FRAGMENT_SHADER, k_fragment_shader)};
	const GLuint result{glCreateProgram()};
	glAttachShader(result, vertex);
	glAttachShader(result, fragment);
	glLinkProgram(result);
	glDeleteShader(vertex);
	glDeleteShader(fragment);
	GLint is_linked{};
	glGetProgramiv(result, GL_LINK_STATUS, &is_linked);
	if(is_linked)
		return result;
	glDeleteProgram(result);
	return 0;
}

bool has_extension(const char* extensions, string_view name) {
	return extensions && format(" {} ", extensions).contains(format(" {} ", name));
}

// The render node this process draws with, or nullptr if the driver does not tell.
const char* find_render_node() {
	const auto query_display{
		reinterpret_cast<PFNEGLQUERYDISPLAYATTRIBEXTPROC>(eglGetProcAddress("eglQueryDisplayAttribEXT")),
	};
	const auto query_device{
		reinterpret_cast<PFNEGLQUERYDEVICESTRINGEXTPROC>(eglGetProcAddress("eglQueryDeviceStringEXT")),
	};
	EGLAttrib device{};
	if(!query_display || !query_device || !query_display(eglGetCurrentDisplay(), EGL_DEVICE_EXT, &device))
		return nullptr;
	const auto egl_device{reinterpret_cast<EGLDeviceEXT>(device)};
	if(!has_extension(query_device(egl_device, EGL_EXTENSIONS), "EGL_EXT_device_drm_render_node"))
		return nullptr;
	return query_device(egl_device, EGL_DRM_RENDER_NODE_FILE_EXT);
}

// A card and its render node are different devices of the same hardware.
bool is_same_gpu(dev_t a, dev_t b) {
	const auto             hardware_of{[](dev_t d) {
		error_code error{};
		return filesystem::canonical(format("/sys/dev/char/{}:{}/device", major(d), minor(d)), error);
	}};
	const filesystem::path hardware{hardware_of(a)};
	return !hardware.empty() && hardware == hardware_of(b);
}

// Modifiers GL can sample as an ordinary 2D texture.
vector<uint64_t> filter_modifiers(uint32_t format, span<const uint64_t> modifiers) {
	EGLint count{};
	if(!query_modifiers(eglGetCurrentDisplay(), static_cast<EGLint>(format), 0, nullptr, nullptr, &count))
		return {};
	vector<EGLuint64KHR> known(static_cast<size_t>(count));
	vector<EGLBoolean>   is_external(static_cast<size_t>(count));
	if(!query_modifiers(eglGetCurrentDisplay(),
		   static_cast<EGLint>(format),
		   count,
		   known.data(),
		   is_external.data(),
		   &count))
		return {};

	vector<uint64_t> result{};
	ranges::copy_if(modifiers, back_inserter(result), [&](uint64_t modifier) {
		const auto it{ranges::find(known, modifier)};
		return it != known.end() && !is_external[static_cast<size_t>(it - known.begin())];
	});
	return result;
}

void ensure_target(uint32_t width, uint32_t height) {
	if(framebuffer && width <= target_width && height <= target_height)
		return;
	target_width  = max(width, target_width);
	target_height = max(height, target_height);
	glDeleteTextures(1, &target);
	glGenTextures(1, &target);
	glBindTexture(GL_TEXTURE_2D, target);
	glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, static_cast<GLsizei>(target_width), static_cast<GLsizei>(target_height));
	if(!framebuffer)
		glGenFramebuffers(1, &framebuffer);
	glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
}

}

namespace Dmabuf {

struct Buffer {
	BoPtr       bo{};
	Layout      layout{};
	EGLImageKHR image{EGL_NO_IMAGE_KHR};
	GLuint      texture{};

	Buffer() = default;

	Buffer(const Buffer&) = delete;

	Buffer& operator=(const Buffer&) = delete;

	~Buffer() {
		if(texture) {
			glDeleteTextures(1, &texture);
			sg_reset_state_cache();
		}
		if(image != EGL_NO_IMAGE_KHR)
			destroy_image(eglGetCurrentDisplay(), image);
		for(const Plane& plane : layout.planes)
			if(plane.fd != -1)
				close(plane.fd);
	}
};

void init() {
	const char* const display_extensions{eglQueryString(eglGetCurrentDisplay(), EGL_EXTENSIONS)};
	const auto* const gl_extensions{reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS))};
	if(!has_extension(display_extensions, "EGL_EXT_image_dma_buf_import_modifiers") ||
		!has_extension(display_extensions, "EGL_KHR_image_base") || !has_extension(gl_extensions, "GL_OES_EGL_image"))
		return;
	create_image  = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
	destroy_image = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
	query_modifiers =
		reinterpret_cast<PFNEGLQUERYDMABUFMODIFIERSEXTPROC>(eglGetProcAddress("eglQueryDmaBufModifiersEXT"));
	image_target_texture =
		reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(eglGetProcAddress("glEGLImageTargetTexture2DOES"));
	if(!create_image || !destroy_image || !query_modifiers || !image_target_texture)
		return;

	program = link_program();
	if(!program) {
		Log::logger(Log::LogLevel::Warning, "Dmabuf: the scaling shader does not build, windows are read back whole");
		return;
	}
	size_location = glGetUniformLocation(program, "size");
	sg_reset_state_cache();
}

bool is_supported(dev_t device) {
	if(!program)
		return false;
	const char* const node{find_render_node()};
	struct stat       status{};
	if(!node || stat(node, &status) == -1 || !is_same_gpu(status.st_rdev, device))
		return false;
	if(gbm)
		return true;
	const int fd{open(node, O_RDWR | O_CLOEXEC)};
	if(fd == -1)
		return false;
	gbm.reset(gbm_create_device(fd));
	if(!gbm)
		close(fd);
	return gbm != nullptr;
}

Buffer* create(uint32_t width, uint32_t height, uint32_t format, span<const uint64_t> modifiers) {
	const vector<uint64_t> usable{filter_modifiers(format, modifiers)};
	if(!gbm || usable.empty())
		return nullptr;

	auto buffer{make_unique<Buffer>()};
	buffer->bo.reset(gbm_bo_create_with_modifiers2(gbm.get(),
		width,
		height,
		format,
		usable.data(),
		static_cast<unsigned>(usable.size()),
		GBM_BO_USE_RENDERING));
	if(!buffer->bo)
		return nullptr;

	Layout& layout{buffer->layout};
	layout.modifier    = gbm_bo_get_modifier(buffer->bo.get());
	layout.plane_count = static_cast<uint32_t>(gbm_bo_get_plane_count(buffer->bo.get()));
	if(layout.plane_count > layout.planes.size())
		return nullptr;

	constexpr array<array<EGLint, 5>, 4> k_plane_attributes{{
		{EGL_DMA_BUF_PLANE0_FD_EXT,
			EGL_DMA_BUF_PLANE0_OFFSET_EXT,
			EGL_DMA_BUF_PLANE0_PITCH_EXT,
			EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
			EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT},
		{EGL_DMA_BUF_PLANE1_FD_EXT,
			EGL_DMA_BUF_PLANE1_OFFSET_EXT,
			EGL_DMA_BUF_PLANE1_PITCH_EXT,
			EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
			EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT},
		{EGL_DMA_BUF_PLANE2_FD_EXT,
			EGL_DMA_BUF_PLANE2_OFFSET_EXT,
			EGL_DMA_BUF_PLANE2_PITCH_EXT,
			EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT,
			EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT},
		{EGL_DMA_BUF_PLANE3_FD_EXT,
			EGL_DMA_BUF_PLANE3_OFFSET_EXT,
			EGL_DMA_BUF_PLANE3_PITCH_EXT,
			EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT,
			EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT},
	}};
	vector<EGLint>                       attributes{
		EGL_WIDTH,
		static_cast<EGLint>(width),
		EGL_HEIGHT,
		static_cast<EGLint>(height),
		EGL_LINUX_DRM_FOURCC_EXT,
		static_cast<EGLint>(format),
	};
	for(uint32_t i{}; i < layout.plane_count; ++i) {
		const int index{static_cast<int>(i)};
		Plane&    plane{layout.planes[i]};
		plane = {
			.fd     = gbm_bo_get_fd_for_plane(buffer->bo.get(), index),
			.offset = gbm_bo_get_offset(buffer->bo.get(), index),
			.stride = gbm_bo_get_stride_for_plane(buffer->bo.get(), index),
		};
		if(plane.fd == -1)
			return nullptr;
		const auto [fd, offset, pitch, modifier_low, modifier_high]{k_plane_attributes[i]};
		attributes.insert(attributes.end(),
			{fd,
				plane.fd,
				offset,
				static_cast<EGLint>(plane.offset),
				pitch,
				static_cast<EGLint>(plane.stride),
				modifier_low,
				static_cast<EGLint>(layout.modifier & 0xffffffff),
				modifier_high,
				static_cast<EGLint>(layout.modifier >> 32)});
	}
	attributes.push_back(EGL_NONE);

	buffer->image =
		create_image(eglGetCurrentDisplay(), EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attributes.data());
	if(buffer->image == EGL_NO_IMAGE_KHR)
		return nullptr;
	while(glGetError() != GL_NO_ERROR) {
	}
	glGenTextures(1, &buffer->texture);
	glBindTexture(GL_TEXTURE_2D, buffer->texture);
	image_target_texture(GL_TEXTURE_2D, buffer->image);
	const bool is_bound{glGetError() == GL_NO_ERROR};
	// The default minification filter wants mipmaps, without which the texture reads as black.
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	sg_reset_state_cache();
	return is_bound ? buffer.release() : nullptr;
}

const Layout& get_layout(const Buffer& buffer) {
	return buffer.layout;
}

void destroy(Buffer* buffer) {
	delete buffer;
}

bool read_scaled(const Buffer& buffer, uint32_t width, uint32_t height, span<uint8_t> rgba) {
	if(rgba.size() != size_t{width} * height * 4)
		return false;
	sg_reset_state_cache(); // no vertex attributes, blending or culling
	while(glGetError() != GL_NO_ERROR) {
	}
	glDisable(GL_SCISSOR_TEST);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glActiveTexture(GL_TEXTURE0);
	glBindSampler(0, 0);
	ensure_target(width, height);
	glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
	glViewport(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
	glUseProgram(program);
	glUniform2i(size_location, static_cast<GLint>(width), static_cast<GLint>(height));
	glBindTexture(GL_TEXTURE_2D, buffer.texture);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
	glPixelStorei(GL_PACK_ALIGNMENT, 4);
	glReadPixels(0,
		0,
		static_cast<GLsizei>(width),
		static_cast<GLsizei>(height),
		GL_RGBA,
		GL_UNSIGNED_BYTE,
		rgba.data());
	const bool is_read{glGetError() == GL_NO_ERROR};
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	sg_reset_state_cache();
	return is_read;
}

void release() {
	if(framebuffer) {
		glDeleteFramebuffers(1, &framebuffer);
		glDeleteTextures(1, &target);
		sg_reset_state_cache();
	}
	framebuffer = target = 0;
	target_width = target_height = 0;
	gbm.reset();
}

void shutdown() {
	release();
	glDeleteProgram(exchange(program, 0));
}

}
