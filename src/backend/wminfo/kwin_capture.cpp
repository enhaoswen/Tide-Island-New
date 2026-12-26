#include "backend/wminfo/kwin_capture.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <pipewire/pipewire.h>
#include <spa/param/buffers.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/builder.h>
#include <sys/mman.h>
#include <wayland-client.h>

#include "backend/wminfo/downscale.hpp"
#include "utils/log.hpp"
#include "utils/memory.hpp"
#include "zkde-screencast-unstable-v1-client-protocol.h"

using namespace std;
using WmInfo::Detail::Mapping;
using WmInfo::Detail::MappingPtr;
using WmInfo::Detail::PixelLayout;
using WmInfo::Detail::post_downscale;
using WmInfo::Detail::ScaledFrame;
using WmInfo::Detail::update_image;

namespace KWin::Capture {

namespace {

constexpr uint32_t k_max_extent{16384};

struct PixelFormat {
	spa_video_format format{};
	PixelLayout      layout{};
};

constexpr array<PixelFormat, 4> k_formats{{
	{.format = SPA_VIDEO_FORMAT_BGRA, .layout = {.has_alpha = true, .red = 2}},
	{.format = SPA_VIDEO_FORMAT_RGBA, .layout = {.has_alpha = true, .red = 0}},
	{.format = SPA_VIDEO_FORMAT_BGRx, .layout = {.has_alpha = false, .red = 2}},
	{.format = SPA_VIDEO_FORMAT_RGBx, .layout = {.has_alpha = false, .red = 0}},
}};

struct Watch {
	uint64_t                            id{}; // unique, unlike the address of a window watched again
	uint64_t                            address{};
	string                              uuid{};
	zkde_screencast_stream_unstable_v1* screencast{};
	pw_stream*                          stream{};
	spa_hook                            stream_hook{};
	spa_video_info_raw                  format{};
	pw_buffer*                          scaling{}; // being read by the worker
	pw_buffer*                          waiting{}; // newest frame, for when that is done
	bool                                is_scaling{};
	WmInfo::Image                       image{};
};

pw_loop*    loop{};
pw_context* context{};
pw_core*    core{};
spa_hook    core_hook{};

wl_registry*                registry{};
wl_callback*                registry_sync{};
zkde_screencast_unstable_v1* screencast_manager{};

bool                      is_supported{};
Options                   options{};
vector<unique_ptr<Watch>> watches{};
uint64_t                  next_watch_id{1};

void queue(Watch& w, pw_buffer*& buffer) {
	if(buffer)
		pw_stream_queue_buffer(w.stream, buffer);
	buffer = nullptr;
}

void start_scale(Watch& w);

void on_scaled(ScaledFrame&& frame) {
	const auto it{ranges::find(watches, frame.watch_id, [](const auto& p) { return p->id; })};
	if(it == watches.end())
		return;
	Watch& w{**it};
	w.is_scaling = false;
	queue(w, w.scaling);
	const bool is_new{update_image(w.image, std::move(frame))};
	start_scale(w);
	// Last: the listener may unwatch, which destroys w.
	if(is_new && options.notify_images)
		options.notify_images();
}

void start_scale(Watch& w) {
	if(w.is_scaling || !w.waiting)
		return;
	const spa_data& data{w.waiting->buffer->datas[0]};
	const auto&     mapping{*static_cast<const MappingPtr*>(w.waiting->user_data)};
	const auto      [width, height]{w.format.size};
	const auto      format{ranges::find(k_formats, w.format.format, &PixelFormat::format)};
	const size_t    offset{size_t{data.mapoffset} + data.chunk->offset};
	const auto      stride{static_cast<size_t>(max(data.chunk->stride, 0))};
	if(format == k_formats.end() || width == 0 || height == 0 || stride < size_t{width} * 4 ||
		offset + stride * height > mapping->size) {
		queue(w, w.waiting);
		return;
	}

	w.scaling    = exchange(w.waiting, nullptr);
	w.is_scaling = true;
	post_downscale(mapping,
		{.data   = mapping->data + offset,
		 .width  = width,
		 .height = height,
		 .stride = stride,
		 .layout = format->layout},
		options.target_factor ? options.target_factor(w.address, width) : 1.0,
		w.id,
		on_scaled);
}

// The user data of a pw_buffer is its MappingPtr.
void on_add_buffer(void*, pw_buffer* buffer) {
	const spa_data& data{buffer->buffer->datas[0]};
	if(data.type != SPA_DATA_MemFd)
		return;
	const size_t size{size_t{data.mapoffset} + data.maxsize};
	void* const  mapped{mmap(nullptr, size, PROT_READ, MAP_SHARED, static_cast<int>(data.fd), 0)};
	if(mapped == MAP_FAILED) {
		Log::logger(Log::LogLevel::Warning, "KWin: cannot map a window frame: {}", strerror(errno));
		return;
	}
	buffer->user_data = new MappingPtr{make_shared<const Mapping>(static_cast<const uint8_t*>(mapped), size)};
}

void on_remove_buffer(void* data, pw_buffer* buffer) {
	Watch& w{*static_cast<Watch*>(data)};
	for(pw_buffer** held : {&w.scaling, &w.waiting})
		if(*held == buffer)
			*held = nullptr;
	delete static_cast<MappingPtr*>(buffer->user_data);
	buffer->user_data = nullptr;
}

void on_process(void* data) {
	Watch& w{*static_cast<Watch*>(data)};
	while(pw_buffer* buffer{pw_stream_dequeue_buffer(w.stream)}) {
		const bool is_usable{buffer->user_data && !(buffer->buffer->datas[0].chunk->flags & SPA_CHUNK_FLAG_CORRUPTED)};
		if(is_usable)
			swap(buffer, w.waiting);
		queue(w, buffer);
	}
	start_scale(w);
}

void on_param_changed(void* data, uint32_t id, const spa_pod* param) {
	Watch& w{*static_cast<Watch*>(data)};
	if(id != SPA_PARAM_Format || !param)
		return;
	// The buffers held are of the old size.
	queue(w, w.waiting);
	w.format = {};
	if(spa_format_video_raw_parse(param, &w.format) < 0)
		return;

	array<uint8_t, 256> storage{};
	spa_pod_builder     b{};
	spa_pod_frame       object{};
	spa_pod_builder_init(&b, storage.data(), storage.size());
	spa_pod_builder_push_object(&b, &object, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers);
	spa_pod_builder_prop(&b, SPA_PARAM_BUFFERS_dataType, 0);
	spa_pod_builder_int(&b, 1 << SPA_DATA_MemFd);
	// One is scaled while KWin fills the other. Each is as large as the window, and KWin would make three.
	spa_pod_builder_prop(&b, SPA_PARAM_BUFFERS_buffers, 0);
	spa_pod_builder_int(&b, 2);
	const auto* pod{static_cast<const spa_pod*>(spa_pod_builder_pop(&b, &object))};
	pw_stream_update_params(w.stream, &pod, 1);
}

void on_state_changed(void* data, pw_stream_state, pw_stream_state state, const char* error) {
	if(state == PW_STREAM_STATE_ERROR)
		Log::logger(Log::LogLevel::Warning,
			"KWin: window stream 0x{:x} failed: {}",
			static_cast<Watch*>(data)->address,
			error ? error : "unknown");
}

const pw_stream_events k_stream_events{[] {
	pw_stream_events e{};
	e.version       = PW_VERSION_STREAM_EVENTS;
	e.state_changed = on_state_changed;
	e.param_changed = on_param_changed;
	e.add_buffer    = on_add_buffer;
	e.remove_buffer = on_remove_buffer;
	e.process       = on_process;
	return e;
}()};

const spa_pod* build_format(spa_pod_builder& b) {
	spa_pod_frame object{};
	spa_pod_frame choice{};
	spa_pod_builder_push_object(&b, &object, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
	spa_pod_builder_prop(&b, SPA_FORMAT_mediaType, 0);
	spa_pod_builder_id(&b, SPA_MEDIA_TYPE_video);
	spa_pod_builder_prop(&b, SPA_FORMAT_mediaSubtype, 0);
	spa_pod_builder_id(&b, SPA_MEDIA_SUBTYPE_raw);

	spa_pod_builder_prop(&b, SPA_FORMAT_VIDEO_format, 0);
	spa_pod_builder_push_choice(&b, &choice, SPA_CHOICE_Enum, 0);
	spa_pod_builder_id(&b, k_formats.front().format); // the default, then every choice
	for(const PixelFormat& f : k_formats)
		spa_pod_builder_id(&b, f.format);
	spa_pod_builder_pop(&b, &choice);

	spa_pod_builder_prop(&b, SPA_FORMAT_VIDEO_size, 0);
	spa_pod_builder_push_choice(&b, &choice, SPA_CHOICE_Range, 0);
	spa_pod_builder_rectangle(&b, 1280, 720);
	spa_pod_builder_rectangle(&b, 1, 1);
	spa_pod_builder_rectangle(&b, k_max_extent, k_max_extent);
	spa_pod_builder_pop(&b, &choice);

	// Frames come when the window changes, but no faster than the maximum.
	const auto max_fps{static_cast<uint32_t>(clamp<int64_t>(1000 / max<int64_t>(options.frame_interval.count(), 1), 1, 1000))};
	spa_pod_builder_prop(&b, SPA_FORMAT_VIDEO_framerate, 0);
	spa_pod_builder_fraction(&b, 0, 1);
	spa_pod_builder_prop(&b, SPA_FORMAT_VIDEO_maxFramerate, 0);
	spa_pod_builder_push_choice(&b, &choice, SPA_CHOICE_Range, 0);
	spa_pod_builder_fraction(&b, max_fps, 1);
	spa_pod_builder_fraction(&b, 1, 1);
	spa_pod_builder_fraction(&b, max_fps, 1);
	spa_pod_builder_pop(&b, &choice);
	return static_cast<const spa_pod*>(spa_pod_builder_pop(&b, &object));
}

void connect_stream(Watch& w, uint32_t node) {
	// Without the last two the session manager may offer another video source, such as the webcam, once the
	// window's is gone.
	w.stream = pw_stream_new(core,
		"tide-island-window",
		pw_properties_new(PW_KEY_MEDIA_TYPE,
			"Video",
			PW_KEY_MEDIA_CATEGORY,
			"Capture",
			PW_KEY_MEDIA_ROLE,
			"Screen",
			PW_KEY_NODE_DONT_RECONNECT,
			"true",
			"node.dont-fallback",
			"true",
			nullptr));
	if(!w.stream) {
		Log::logger(Log::LogLevel::Warning, "KWin: cannot create a window stream: {}", strerror(errno));
		return;
	}
	pw_stream_add_listener(w.stream, &w.stream_hook, &k_stream_events, &w);

	array<uint8_t, 1024> storage{};
	spa_pod_builder      b{};
	spa_pod_builder_init(&b, storage.data(), storage.size());
	const spa_pod* format{build_format(b)};
	if(pw_stream_connect(w.stream, PW_DIRECTION_INPUT, node, PW_STREAM_FLAG_AUTOCONNECT, &format, 1) < 0)
		Log::logger(Log::LogLevel::Warning, "KWin: cannot connect a window stream");
}

void close_stream(Watch& w) {
	if(w.stream)
		pw_stream_destroy(w.stream);
	if(w.screencast)
		zkde_screencast_stream_unstable_v1_close(w.screencast);
	w.stream     = nullptr;
	w.screencast = nullptr;
}

void on_stream_closed(void* data, zkde_screencast_stream_unstable_v1*) {
	close_stream(*static_cast<Watch*>(data));
}

void on_stream_created(void* data, zkde_screencast_stream_unstable_v1*, uint32_t node) {
	Watch& w{*static_cast<Watch*>(data)};
	if(core && !w.stream)
		connect_stream(w, node);
}

void on_stream_failed(void* data, zkde_screencast_stream_unstable_v1*, const char* error) {
	Watch& w{*static_cast<Watch*>(data)};
	Log::logger(Log::LogLevel::Warning, "KWin: cannot stream window 0x{:x}: {}", w.address, error);
	close_stream(w);
}

constexpr zkde_screencast_stream_unstable_v1_listener k_screencast_listener{
	.closed  = on_stream_closed,
	.created = on_stream_created,
	.failed  = on_stream_failed,
	.serial  = nullptr, // since version 6, bound at 1
};

void open_stream(Watch& w) {
	if(w.screencast || !screencast_manager || !core)
		return;
	w.screencast = zkde_screencast_unstable_v1_stream_window(screencast_manager,
		w.uuid.c_str(),
		ZKDE_SCREENCAST_UNSTABLE_V1_POINTER_HIDDEN);
	zkde_screencast_stream_unstable_v1_add_listener(w.screencast, &k_screencast_listener, &w);
}

void on_global(void*, wl_registry* reg, uint32_t name, const char* interface, uint32_t) {
	if(string_view{interface} != zkde_screencast_unstable_v1_interface.name || screencast_manager)
		return;
	screencast_manager = static_cast<zkde_screencast_unstable_v1*>(
		wl_registry_bind(reg, name, &zkde_screencast_unstable_v1_interface, 1));
	for(const auto& w : watches)
		open_stream(*w);
}

void on_global_remove(void*, wl_registry*, uint32_t) {
}

constexpr wl_registry_listener k_registry_listener{
	.global        = on_global,
	.global_remove = on_global_remove,
};

void on_registry_synced(void*, wl_callback* callback, uint32_t) {
	wl_callback_destroy(callback);
	registry_sync = nullptr;
	if(screencast_manager)
		return;
	Log::logger(Log::LogLevel::Warning,
		"KWin: no access to zkde_screencast_unstable_v1, no window images. Before 6.8, KWin grants it by the "
		".desktop file that Tide Island installs");
	is_supported = false;
	unwatch_all();
}

constexpr wl_callback_listener k_registry_sync_listener{.done = on_registry_synced};

// Only noted here: the streams must not be destroyed inside their own loop.
void on_core_error(void*, uint32_t id, int, int result, const char* message) {
	if(id != PW_ID_CORE || result != -EPIPE)
		return;
	Log::logger(Log::LogLevel::Warning, "KWin: lost PipeWire, no window images: {}", message);
	is_supported = false;
}

const pw_core_events k_core_events{[] {
	pw_core_events e{};
	e.version = PW_VERSION_CORE_EVENTS;
	e.error   = on_core_error;
	return e;
}()};

void disconnect_pipewire() {
	if(core)
		pw_core_disconnect(core);
	if(context)
		pw_context_destroy(context);
	if(loop) {
		pw_loop_leave(loop);
		pw_loop_destroy(loop);
	}
	core    = nullptr;
	context = nullptr;
	loop    = nullptr;
	pw_deinit();
}

bool connect_pipewire(int extra_fd) {
	pw_init(nullptr, nullptr);
	loop = pw_loop_new(nullptr);
	if(loop) {
		pw_loop_enter(loop);
		context = pw_context_new(loop, nullptr, 0);
	}
	if(context)
		core = pw_context_connect(context, nullptr, 0);
	// The caller reads the extra descriptor itself; it only has to end the poll.
	if(core && pw_loop_add_io(loop, extra_fd, SPA_IO_IN, false, [](void*, int, uint32_t) {}, nullptr)) {
		pw_core_add_listener(core, &core_hook, &k_core_events, nullptr);
		return true;
	}
	Log::logger(Log::LogLevel::Warning, "KWin: cannot connect to PipeWire, no window images: {}", strerror(errno));
	disconnect_pipewire();
	return false;
}

}

void start(wl_display* display, int extra_fd, const Options& opts) {
	options = opts;
	if(loop || !connect_pipewire(extra_fd))
		return;
	is_supported = true;
	registry     = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &k_registry_listener, nullptr);
	registry_sync = wl_display_sync(display);
	wl_callback_add_listener(registry_sync, &k_registry_sync_listener, nullptr);
}

void stop() {
	if(!loop)
		return;
	unwatch_all();
	if(registry_sync)
		wl_callback_destroy(registry_sync);
	if(screencast_manager)
		zkde_screencast_unstable_v1_destroy(screencast_manager);
	wl_registry_destroy(registry);
	registry_sync      = nullptr;
	screencast_manager = nullptr;
	registry           = nullptr;
	is_supported       = false;
	disconnect_pipewire();
}

int get_fd() {
	return loop ? pw_loop_get_fd(loop) : -1;
}

void process() {
	if(loop)
		pw_loop_iterate(loop, 0);
}

bool watch(uint64_t address, const char* uuid) {
	if(!is_supported)
		return false;
	if(ranges::contains(watches, address, [](const auto& p) { return p->address; }))
		return true;
	auto w{make_unique<Watch>()};
	w->id      = next_watch_id++;
	w->address = address;
	w->uuid    = uuid;
	open_stream(*w);
	watches.push_back(std::move(w));
	return true;
}

void unwatch(uint64_t address) {
	const auto it{ranges::find(watches, address, [](const auto& p) { return p->address; })};
	if(it == watches.end())
		return;
	close_stream(**it);
	watches.erase(it);
}

void unwatch_all() {
	for(const auto& w : watches)
		close_stream(*w);
	Utils::release(watches);
}

const WmInfo::Image* get_image(uint64_t address) {
	const auto it{ranges::find(watches, address, [](const auto& p) { return p->address; })};
	return it != watches.end() && (*it)->image.serial != 0 ? &(*it)->image : nullptr;
}

}
