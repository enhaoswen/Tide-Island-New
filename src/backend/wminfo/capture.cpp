#include "backend/wminfo/capture.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include "backend/timer.hpp"
#include "backend/wminfo/detail.hpp"
#include "backend/wminfo/downscale.hpp"
#include "ext-foreign-toplevel-list-v1-client-protocol.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include "gpu/dmabuf.hpp"
#include "linux-dmabuf-v1-client-protocol.h"
#include "utils/log.hpp"
#include "utils/page_resource.hpp"
#include "utils/memory.hpp"

using namespace std;
using namespace std::chrono;
using WmInfo::Detail::Mapping;
using WmInfo::Detail::MappingPtr;
using WmInfo::Detail::parse_hex;
using WmInfo::Detail::PixelLayout;
using WmInfo::Detail::post_downscale;
using WmInfo::Detail::scale_extent;
using WmInfo::Detail::ScaledFrame;
using WmInfo::Detail::update_image;

namespace Capture {

using Clock = steady_clock;

using Utils::release;

constexpr uint32_t     k_max_extent{16384};
constexpr uint32_t     k_dmabuf_version{4}; // earlier ones announce every format and modifier on bind
constexpr milliseconds k_retry_base{25};
constexpr milliseconds k_retry_max{1500};
// For shared memory Hyprland reads a window back from the GPU on its main thread, about 10 ms for a large one.
// Such captures take turns, with a gap for it to draw in, and get rarer while a window does not change. A window
// that waits for damage gives up its turn, but its frame stays requested.
constexpr milliseconds k_capture_gap{16};
constexpr milliseconds k_max_turn{50};
constexpr milliseconds k_max_idle_interval{500};

struct PixelFormat {
	uint32_t    shm_format{};
	PixelLayout layout{};
};

// In order of preference. Hyprland offers the first two, wlroots only what its renderer reads back fastest.
constexpr array<PixelFormat, 4> k_formats{{
	{.shm_format = WL_SHM_FORMAT_ARGB8888, .layout = {.has_alpha = true, .red = 2}},
	{.shm_format = WL_SHM_FORMAT_ABGR8888, .layout = {.has_alpha = true, .red = 0}},
	{.shm_format = WL_SHM_FORMAT_XRGB8888, .layout = {.has_alpha = false, .red = 2}},
	{.shm_format = WL_SHM_FORMAT_XBGR8888, .layout = {.has_alpha = false, .red = 0}},
}};

// DRM fourccs of the same formats, in order of preference: AR24, AB24, XR24, XB24.
constexpr array<uint32_t, 4> k_drm_formats{0x34325241, 0x34324241, 0x34325258, 0x34324258};

struct Toplevel {
	ext_foreign_toplevel_handle_v1* handle{};
	uint64_t                        id{};
};

// Buffer constraints arrive in any order and only apply once the session's done event commits them.
struct Constraints {
	uint32_t width{};
	uint32_t height{};
	size_t   format{k_formats.size()}; // index of the best one offered

	dev_t            device{}; // the compositor's GPU
	size_t           drm_format{k_drm_formats.size()};
	vector<uint64_t> modifiers{}; // of drm_format
};

// Either GPU memory, which is scaled there, or shared memory.
struct CaptureBuffer {
	wl_buffer* buffer{};
	uint32_t   width{};
	uint32_t   height{};

	Dmabuf::Buffer*             dmabuf{};
	size_t                      drm_format{};
	zwp_linux_buffer_params_v1* params{}; // until the compositor has accepted the dmabuf

	PixelFormat format{};
	MappingPtr  mapping{}; // shared with a running downscale, which may outlive the watch
};

struct Watch {
	uint64_t                           id{}; // unique, unlike the address of a window watched again
	uint64_t                           address{};
	uint64_t                           stable_id{};
	ext_image_capture_source_v1*       source{};
	ext_image_copy_capture_session_v1* session{};
	ext_image_copy_capture_frame_v1*   frame{};
	Constraints                        pending;
	Constraints                        current;
	uint32_t                           serial{};       // bumped by every done
	uint32_t                           frame_serial{}; // serial the running frame was sized from
	CaptureBuffer                      buffer;
	Clock::time_point                  captured_at;
	Clock::time_point                  next_frame;
	Clock::time_point                  next_reopen;
	milliseconds                       interval{};
	WmInfo::Image                      image;
	double                             factor{};              // buffer to image ratio of the current Image
	bool                               is_buffer_stale{true}; // not the last frame: damage all of it
	bool                               has_frame_data{};      // buffer holds the last complete frame
	bool                               is_frame_due{};        // capture once next_frame passes
	bool                               is_reopen_due{};       // session closed, reopen at next_reopen
	bool                               is_rescale_due{};      // target size changed, rescale the last frame
	bool                               is_scaling{};     // a downscale reads the buffer: no capture into it
	bool                               has_image{};
	uint8_t                            failures{};
};

wl_registry*                                          registry{};
wl_callback*                                          registry_sync{};
wl_shm*                                               shm{};
zwp_linux_dmabuf_v1*                                  linux_dmabuf{};
ext_image_copy_capture_manager_v1*                    copy_manager{};
ext_foreign_toplevel_image_capture_source_manager_v1* source_manager{};
ext_foreign_toplevel_list_v1*                         list{};

bool    is_started{};
bool    is_supported{true};
bool    is_dmabuf_usable{true}; // until it fails once
Options options{};
// Watches own SHM buffers, so their whole arena goes back at stop().
PageResource capture_arena;

struct WatchDeleter {
	void operator()(Watch* w) const { pmr::polymorphic_allocator<Watch>{&capture_arena}.delete_object(w); }
};

using WatchPtr = unique_ptr<Watch, WatchDeleter>;

pmr::vector<Toplevel> toplevels{&capture_arena};
pmr::vector<WatchPtr> watches{&capture_arena};
Timer::EventHandle    tick{};
Clock::time_point     next_capture; // of any watch

uint64_t              next_watch_id{1};

Watch* find_watch(uint64_t address) {
	const auto it{ranges::find(watches, address, [](const WatchPtr& p) { return p->address; })};
	return it == watches.end() ? nullptr : it->get();
}

void release_buffer(CaptureBuffer& b) {
	if(b.params)
		zwp_linux_buffer_params_v1_destroy(b.params);
	if(b.buffer)
		wl_buffer_destroy(b.buffer);
	Dmabuf::destroy(b.dmabuf);
	b = {};
}

void request_frame(Watch& w);

void give_up_dmabuf(string_view reason) {
	if(!exchange(is_dmabuf_usable, false))
		return;
	Log::logger(Log::LogLevel::Warning, "Capture: {}, falling back to shared memory", reason);
}

void params_created(void* data, zwp_linux_buffer_params_v1* params, wl_buffer* buffer) {
	Watch& w{*static_cast<Watch*>(data)};
	zwp_linux_buffer_params_v1_destroy(params);
	w.buffer.params = nullptr;
	w.buffer.buffer = buffer;
	request_frame(w);
}

void params_failed(void* data, zwp_linux_buffer_params_v1*) {
	Watch& w{*static_cast<Watch*>(data)};
	give_up_dmabuf("the compositor refused a dmabuf");
	release_buffer(w.buffer);
	request_frame(w);
}

constexpr zwp_linux_buffer_params_v1_listener k_params_listener{
	.created = params_created,
	.failed  = params_failed,
};

// Not usable before params_created; create_immed would end the connection if the compositor refused.
bool create_dmabuf(Watch& w) {
	const Constraints& c{w.current};
	if(!is_dmabuf_usable || !linux_dmabuf || c.drm_format >= k_drm_formats.size() || !Dmabuf::is_supported(c.device))
		return false;
	const uint32_t        format{k_drm_formats[c.drm_format]};
	Dmabuf::Buffer* const dmabuf{Dmabuf::create(c.width, c.height, format, c.modifiers)};
	if(!dmabuf) {
		give_up_dmabuf("no dmabuf");
		return false;
	}

	zwp_linux_buffer_params_v1* const params{zwp_linux_dmabuf_v1_create_params(linux_dmabuf)};
	zwp_linux_buffer_params_v1_add_listener(params, &k_params_listener, &w);
	const auto& [modifier, plane_count, planes]{Dmabuf::get_layout(*dmabuf)};
	for(uint32_t i{}; i < plane_count; ++i)
		zwp_linux_buffer_params_v1_add(params,
			planes[i].fd,
			i,
			planes[i].offset,
			planes[i].stride,
			static_cast<uint32_t>(modifier >> 32U),
			static_cast<uint32_t>(modifier));
	zwp_linux_buffer_params_v1_create(params, static_cast<int32_t>(c.width), static_cast<int32_t>(c.height), format, 0);
	w.buffer = {
		.width      = c.width,
		.height     = c.height,
		.dmabuf     = dmabuf,
		.drm_format = c.drm_format,
		.params     = params,
	};
	return true;
}

bool create_shm_buffer(Watch& w, uint32_t width, uint32_t height, const PixelFormat& format) {
	const size_t stride{size_t{width} * 4};
	const size_t size{stride * height};
	const int    fd{memfd_create("tide-capture", MFD_CLOEXEC)};
	if(fd == -1) {
		Log::logger(Log::LogLevel::Warning, "Capture: memfd_create failed: {}", strerror(errno));
		return false;
	}
	if(ftruncate(fd, static_cast<off_t>(size)) == -1) {
		Log::logger(Log::LogLevel::Warning, "Capture: ftruncate failed: {}", strerror(errno));
		close(fd);
		return false;
	}
	const void* const data{mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 0)};
	if(data == MAP_FAILED) {
		Log::logger(Log::LogLevel::Warning, "Capture: mmap failed: {}", strerror(errno));
		close(fd);
		return false;
	}
	// libwayland duplicates the fd while marshaling, so it can be closed right away.
	wl_shm_pool* const pool{wl_shm_create_pool(shm, fd, static_cast<int32_t>(size))};
	close(fd);
	wl_buffer* const buffer{
		wl_shm_pool_create_buffer(pool,
			0,
			static_cast<int32_t>(width),
			static_cast<int32_t>(height),
			static_cast<int32_t>(stride),
			format.shm_format),
	};
	wl_shm_pool_destroy(pool);

	w.buffer = {
		.buffer  = buffer,
		.width   = width,
		.height  = height,
		.format  = format,
		.mapping = make_shared<const Mapping>(static_cast<const uint8_t*>(data), size),
	};
	return true;
}

bool ensure_buffer(Watch& w) {
	const Constraints&   c{w.current};
	const CaptureBuffer& b{w.buffer};
	if((b.buffer || b.params) && b.width == c.width && b.height == c.height &&
		(b.dmabuf ? is_dmabuf_usable && b.drm_format == c.drm_format
		          : c.format < k_formats.size() && b.format.shm_format == k_formats[c.format].shm_format))
		return true;
	release_buffer(w.buffer);
	w.is_buffer_stale = true;
	w.has_frame_data  = false;
	return create_dmabuf(w) ||
		(c.format < k_formats.size() && create_shm_buffer(w, c.width, c.height, k_formats[c.format]));
}

void on_scaled(ScaledFrame&& frame) {
	const auto it{ranges::find(watches, frame.watch_id, [](const WatchPtr& p) { return p->id; })};
	if(it == watches.end())
		return;
	Watch& w{**it};
	w.is_scaling = false;
	w.factor     = frame.factor;

	// An equal result keeps the serial: Hyprland hands out a frame on every repaint of the monitor, even
	// when this window did not change.
	const bool is_new{update_image(w.image, std::move(frame))};
	w.has_image  = true;
	w.interval   = is_new || w.buffer.dmabuf ? options.frame_interval
	                                         : min(max(w.interval * 2, 1ms), k_max_idle_interval);
	w.next_frame = w.captured_at + w.interval;
	request_frame(w);
	// Last: the listener may unwatch, which destroys w.
	if(is_new && options.notify_images)
		options.notify_images();
}

// The result may arrive before this returns, and its listener may destroy w.
void start_scale(Watch& w) {
	const CaptureBuffer& b{w.buffer};
	const double         factor{options.target_factor ? options.target_factor(w.address) : 1.0};
	if(b.dmabuf) {
		ScaledFrame frame{
			.watch_id = w.id,
			.factor   = factor,
			.width    = scale_extent(b.width, factor),
			.height   = scale_extent(b.height, factor),
		};
		frame.rgba.resize(size_t{frame.width} * frame.height * 4);
		if(Dmabuf::read_scaled(*b.dmabuf, frame.width, frame.height, frame.rgba)) {
			on_scaled(std::move(frame));
		} else {
			give_up_dmabuf("a dmabuf cannot be read");
			request_frame(w);
		}
		return;
	}
	w.is_scaling = true;
	post_downscale(b.mapping,
		{.data   = b.mapping->data,
		 .width  = b.width,
		 .height = b.height,
		 .stride = size_t{b.width} * 4,
		 .layout = b.format.layout},
		factor,
		w.id,
		on_scaled);
}

void schedule_tick();

void unwatch_all();

void close_session(Watch& w) {
	if(w.frame)
		ext_image_copy_capture_frame_v1_destroy(w.frame);
	if(w.session)
		ext_image_copy_capture_session_v1_destroy(w.session);
	if(w.source)
		ext_image_capture_source_v1_destroy(w.source);
	w.frame        = nullptr;
	w.session      = nullptr;
	w.source       = nullptr;
	w.pending      = {};
	w.current      = {};
	w.serial       = 0;
	w.frame_serial = 0;
	w.is_frame_due = false;
}

void schedule_reopen(Watch& w, string_view reason) {
	close_session(w);
	w.failures = static_cast<uint8_t>(min(w.failures + 1, 16));
	const milliseconds delay{
		w.failures <= 1 ? 0ms : min(k_retry_max, k_retry_base * static_cast<int>(1U << (w.failures - 1U)))};
	Log::logger(Log::LogLevel::Debug, "Capture: window 0x{:x} reopens in {}ms: {}", w.address, delay.count(), reason);
	w.next_reopen   = Clock::now() + delay;
	w.is_reopen_due = true;
	schedule_tick();
}

void frame_transform(void*, ext_image_copy_capture_frame_v1*, uint32_t) {
}

void frame_damage(void*, ext_image_copy_capture_frame_v1*, int32_t, int32_t, int32_t, int32_t) {
}

void frame_presentation_time(void*, ext_image_copy_capture_frame_v1*, uint32_t, uint32_t, uint32_t) {
}

void frame_ready(void* data, ext_image_copy_capture_frame_v1*) {
	Watch& w{*static_cast<Watch*>(data)};
	ext_image_copy_capture_frame_v1_destroy(w.frame);
	w.frame           = nullptr;
	w.failures        = 0;
	w.is_buffer_stale = false;
	w.has_frame_data  = true;
	if(!w.buffer.dmabuf)
		next_capture = Clock::now() + k_capture_gap;
	start_scale(w); // requests the next frame once the buffer is free again
}

void frame_failed(void* data, ext_image_copy_capture_frame_v1*, uint32_t reason) {
	Watch& w{*static_cast<Watch*>(data)};
	ext_image_copy_capture_frame_v1_destroy(w.frame);
	w.frame           = nullptr;
	w.is_buffer_stale = true;
	w.has_frame_data  = false;
	next_capture      = Clock::now();
	const bool is_resize{reason == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS};
	if(is_resize && w.serial != w.frame_serial) {
		request_frame(w); // the new constraints are committed already
		return;
	}
	if(!is_resize && w.buffer.dmabuf && !w.has_image)
		give_up_dmabuf("a dmabuf capture failed");
	schedule_reopen(w, is_resize ? "resized" : "frame failed");
}

constexpr ext_image_copy_capture_frame_v1_listener k_frame_listener{
	.transform         = frame_transform,
	.damage            = frame_damage,
	.presentation_time = frame_presentation_time,
	.ready             = frame_ready,
	.failed            = frame_failed,
};

void capture_frame(Watch& w) {
	w.is_frame_due = false;
	const uint32_t width{w.current.width};
	const uint32_t height{w.current.height};
	if(width == 0 || height == 0 || width > k_max_extent || height > k_max_extent) {
		schedule_reopen(w, "unusable buffer size");
		return;
	}
	if(!ensure_buffer(w)) {
		schedule_reopen(w, "no buffer");
		return;
	}
	if(w.buffer.params)
		return; // params_created requests the frame again

	w.frame_serial = w.serial;
	w.captured_at  = Clock::now();
	w.next_frame   = w.captured_at + options.frame_interval;
	if(!w.buffer.dmabuf)
		next_capture = w.captured_at + k_max_turn;
	w.frame        = ext_image_copy_capture_session_v1_create_frame(w.session);
	ext_image_copy_capture_frame_v1_add_listener(w.frame, &k_frame_listener, &w);
	ext_image_copy_capture_frame_v1_attach_buffer(w.frame, w.buffer.buffer);
	// After a complete frame the buffer is current, so only the compositor's own damage is copied.
	if(w.is_buffer_stale)
		ext_image_copy_capture_frame_v1_damage_buffer(w.frame,
			0,
			0,
			static_cast<int32_t>(width),
			static_cast<int32_t>(height));
	ext_image_copy_capture_frame_v1_capture(w.frame);
}

void request_frame(Watch& w) {
	if(w.frame || w.is_scaling || w.buffer.params || !w.session || w.serial == 0)
		return;
	w.is_frame_due = true;
	schedule_tick();
}

// Captures the due windows, the one that has waited the longest first, until one takes a turn.
void capture_due(Clock::time_point now) {
	while(now >= next_capture) {
		Watch* next{};
		for(const auto& p : watches)
			if(p->is_frame_due && p->next_frame <= now && (!next || p->next_frame < next->next_frame))
				next = p.get();
		if(!next)
			return;
		capture_frame(*next);
	}
}

void session_buffer_size(void* data, ext_image_copy_capture_session_v1*, uint32_t width, uint32_t height) {
	Watch& w{*static_cast<Watch*>(data)};
	w.pending.width  = width;
	w.pending.height = height;
}

void session_shm_format(void* data, ext_image_copy_capture_session_v1*, uint32_t format) {
	Watch& w{*static_cast<Watch*>(data)};
	const auto it{ranges::find(k_formats, format, &PixelFormat::shm_format)};
	w.pending.format = min(w.pending.format, static_cast<size_t>(it - k_formats.begin()));
}

void session_dmabuf_device(void* data, ext_image_copy_capture_session_v1*, wl_array* device) {
	Watch& w{*static_cast<Watch*>(data)};
	if(device->size == sizeof(w.pending.device))
		memcpy(&w.pending.device, device->data, sizeof(w.pending.device));
}

void session_dmabuf_format(void* data, ext_image_copy_capture_session_v1*, uint32_t format, wl_array* modifiers) {
	Watch&       w{*static_cast<Watch*>(data)};
	const size_t index{static_cast<size_t>(ranges::find(k_drm_formats, format) - k_drm_formats.begin())};
	if(index >= w.pending.drm_format)
		return;
	w.pending.drm_format = index;
	w.pending.modifiers.resize(modifiers->size / sizeof(uint64_t));
	if(!w.pending.modifiers.empty())
		memcpy(w.pending.modifiers.data(), modifiers->data, w.pending.modifiers.size() * sizeof(uint64_t));
}

void session_done(void* data, ext_image_copy_capture_session_v1*) {
	Watch& w{*static_cast<Watch*>(data)};
	w.current = w.pending;
	// Every batch resends the full set, in no particular order.
	w.pending.format     = k_formats.size();
	w.pending.drm_format = k_drm_formats.size();
	++w.serial;
	request_frame(w);
}

void session_stopped(void* data, ext_image_copy_capture_session_v1*) {
	schedule_reopen(*static_cast<Watch*>(data), "session stopped");
}

constexpr ext_image_copy_capture_session_v1_listener k_session_listener{
	.buffer_size   = session_buffer_size,
	.shm_format    = session_shm_format,
	.dmabuf_device = session_dmabuf_device,
	.dmabuf_format = session_dmabuf_format,
	.done          = session_done,
	.stopped       = session_stopped,
};

// Opens the session once the capture globals and the window's toplevel handle are known; until
// then the watch waits, and the identifier event retries it.
void open_session(Watch& w) {
	if(w.session || w.is_reopen_due || !copy_manager || !source_manager)
		return;
	const auto it{ranges::find(toplevels, w.stable_id, &Toplevel::id)};
	if(it == toplevels.end())
		return;
	w.source  = ext_foreign_toplevel_image_capture_source_manager_v1_create_source(source_manager, it->handle);
	w.session = ext_image_copy_capture_manager_v1_create_session(copy_manager, w.source, 0);
	ext_image_copy_capture_session_v1_add_listener(w.session, &k_session_listener, &w);
}

void destroy_watch(Watch& w) {
	close_session(w);
	release_buffer(w.buffer);
}

void on_tick() {
	tick = {};
	const auto now{Clock::now()};
	for(const auto& p : watches) {
		Watch& w{*p};
		if(w.is_reopen_due && w.next_reopen <= now) {
			w.is_reopen_due = false;
			open_session(w);
		}
	}
	capture_due(now);

	// One per tick, as its result may change the watches.
	const auto it{ranges::find_if(watches, [](const WatchPtr& p) { return p->is_rescale_due; })};
	if(it == watches.end()) {
		schedule_tick();
		return;
	}
	Watch& w{**it};
	w.is_rescale_due = false;
	// A frame in flight may be writing the buffer; it rescales on arrival anyway.
	const bool can_scale{w.has_frame_data && !w.frame && !w.is_scaling};
	if(can_scale)
		w.is_frame_due = false; // requested again once scaled
	schedule_tick();
	if(can_scale)
		start_scale(w);
}

void schedule_tick() {
	Timer::cancel(tick);
	tick = {};
	auto earliest{Clock::time_point::max()};
	for(const auto& p : watches) {
		if(p->is_reopen_due)
			earliest = min(earliest, p->next_reopen);
		if(p->is_frame_due)
			earliest = min(earliest, max(p->next_frame, next_capture));
		if(p->is_rescale_due)
			earliest = Clock::time_point::min();
	}
	if(earliest == Clock::time_point::max())
		return;
	const auto now{Clock::now()};
	tick = Timer::push(earliest <= now ? 0us : duration_cast<microseconds>(earliest - now), on_tick, 0.f);
}

void toplevel_closed(void*, ext_foreign_toplevel_handle_v1* handle) {
	const auto it{ranges::find(toplevels, handle, &Toplevel::handle)};
	if(it == toplevels.end())
		return;
	ext_foreign_toplevel_handle_v1_destroy(handle);
	toplevels.erase(it);
}

void toplevel_done(void*, ext_foreign_toplevel_handle_v1*) {
}

void toplevel_title(void*, ext_foreign_toplevel_handle_v1*, const char*) {
}

void toplevel_app_id(void*, ext_foreign_toplevel_handle_v1*, const char*) {
}

void toplevel_identifier(void*, ext_foreign_toplevel_handle_v1* handle, const char* identifier) {
	const auto it{ranges::find(toplevels, handle, &Toplevel::handle)};
	if(it == toplevels.end())
		return;
	it->id = parse_hex(identifier);
	for(const auto& p : watches)
		if(p->stable_id == it->id)
			open_session(*p);
}

constexpr ext_foreign_toplevel_handle_v1_listener k_toplevel_listener{
	.closed     = toplevel_closed,
	.done       = toplevel_done,
	.title      = toplevel_title,
	.app_id     = toplevel_app_id,
	.identifier = toplevel_identifier,
};

void list_toplevel(void*, ext_foreign_toplevel_list_v1*, ext_foreign_toplevel_handle_v1* handle) {
	ext_foreign_toplevel_handle_v1_add_listener(handle, &k_toplevel_listener, nullptr);
	toplevels.push_back({.handle = handle});
}

void list_finished(void*, ext_foreign_toplevel_list_v1*) {
	ext_foreign_toplevel_list_v1_destroy(list);
	list = nullptr;
}

constexpr ext_foreign_toplevel_list_v1_listener k_list_listener{
	.toplevel = list_toplevel,
	.finished = list_finished,
};

void registry_global(void*, wl_registry* reg, uint32_t name, const char* interface, uint32_t version) {
	const string_view iface{interface};
	if(iface == wl_shm_interface.name && !shm) {
		shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
	} else if(iface == zwp_linux_dmabuf_v1_interface.name && !linux_dmabuf && version >= k_dmabuf_version) {
		linux_dmabuf = static_cast<zwp_linux_dmabuf_v1*>(
			wl_registry_bind(reg, name, &zwp_linux_dmabuf_v1_interface, k_dmabuf_version));
	} else if(iface == ext_image_copy_capture_manager_v1_interface.name && !copy_manager) {
		copy_manager = static_cast<ext_image_copy_capture_manager_v1*>(
			wl_registry_bind(reg, name, &ext_image_copy_capture_manager_v1_interface, 1));
	} else if(iface == ext_foreign_toplevel_image_capture_source_manager_v1_interface.name && !source_manager) {
		source_manager = static_cast<ext_foreign_toplevel_image_capture_source_manager_v1*>(
			wl_registry_bind(reg, name, &ext_foreign_toplevel_image_capture_source_manager_v1_interface, 1));
	} else if(iface == ext_foreign_toplevel_list_v1_interface.name && !list) {
		list = static_cast<ext_foreign_toplevel_list_v1*>(
			wl_registry_bind(reg, name, &ext_foreign_toplevel_list_v1_interface, 1));
		ext_foreign_toplevel_list_v1_add_listener(list, &k_list_listener, nullptr);
	}
}

void registry_global_remove(void*, wl_registry*, uint32_t) {
}

constexpr wl_registry_listener k_registry_listener{
	.global        = registry_global,
	.global_remove = registry_global_remove,
};

void registry_synced(void*, wl_callback* callback, uint32_t) {
	wl_callback_destroy(callback);
	registry_sync = nullptr;
	if(shm && copy_manager && source_manager && list)
		return;
	Log::logger(Log::LogLevel::Warning,
		"Capture: compositor lacks ext-image-copy-capture-v1 or ext-foreign-toplevel-list-v1, no window images");
	is_supported = false;
	unwatch_all();
}

constexpr wl_callback_listener k_registry_sync_listener{.done = registry_synced};

// Asynchronous on purpose: this may run inside a Wayland dispatch, where a roundtrip would re-enter it.
void start(wl_display* display, Options opts) {
	options = opts;
	if(is_started || !display)
		return;
	is_started       = true;
	is_supported     = true;
	is_dmabuf_usable = true;
	next_capture     = {};
	registry         = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &k_registry_listener, nullptr);
	registry_sync = wl_display_sync(display);
	wl_callback_add_listener(registry_sync, &k_registry_sync_listener, nullptr);
}

void stop() {
	if(!is_started)
		return;
	unwatch_all();
	Timer::cancel(tick);
	tick = {};
	for(const Toplevel& t : toplevels)
		ext_foreign_toplevel_handle_v1_destroy(t.handle);
	release(toplevels);
	if(list) {
		ext_foreign_toplevel_list_v1_stop(list);
		ext_foreign_toplevel_list_v1_destroy(list);
	}
	if(registry_sync)
		wl_callback_destroy(registry_sync);
	if(copy_manager)
		ext_image_copy_capture_manager_v1_destroy(copy_manager);
	if(source_manager)
		ext_foreign_toplevel_image_capture_source_manager_v1_destroy(source_manager);
	if(linux_dmabuf)
		zwp_linux_dmabuf_v1_destroy(linux_dmabuf);
	if(shm)
		wl_shm_destroy(shm);
	if(registry)
		wl_registry_destroy(registry);
	list           = nullptr;
	registry_sync  = nullptr;
	copy_manager   = nullptr;
	source_manager = nullptr;
	linux_dmabuf   = nullptr;
	shm            = nullptr;
	registry       = nullptr;
	capture_arena.release();
	Dmabuf::release();
	is_started   = false;
	is_supported = true;
}

bool watch(uint64_t address, uint64_t stable_id) {
	if(!is_started || !is_supported)
		return false;
	if(find_watch(address))
		return true;
	WatchPtr w{pmr::polymorphic_allocator<Watch>{&capture_arena}.new_object<Watch>()};
	w->id        = next_watch_id++;
	w->address   = address;
	w->stable_id = stable_id;
	open_session(*w);
	watches.push_back(std::move(w));
	return true;
}

// Catches changes of image_scale, the island's scale or a window's monitor, which bring no new frame.
void sync_scale() {
	bool is_due{};
	for(const auto& p : watches)
		if(p->has_image && options.target_factor && p->factor != options.target_factor(p->address)) {
			p->is_rescale_due = true;
			is_due            = true;
		}
	if(is_due)
		schedule_tick();
}

void unwatch(uint64_t address) {
	const auto it{ranges::find(watches, address, [](const WatchPtr& p) { return p->address; })};
	if(it == watches.end())
		return;
	destroy_watch(**it);
	watches.erase(it);
	if(watches.empty())
		release(watches);
	schedule_tick();
}

void unwatch_all() {
	for(const auto& p : watches)
		destroy_watch(*p);
	release(watches);
	schedule_tick();
}

void retain() {
	const auto erased{ranges::remove_if(watches, [&](const WatchPtr& p) {
		if(!options.is_window_alive || options.is_window_alive(p->address))
			return false;
		destroy_watch(*p);
		return true;
	})};
	if(erased.empty())
		return;
	watches.erase(erased.begin(), erased.end());
	if(watches.empty())
		release(watches);
	schedule_tick();
}

const WmInfo::Image* get_image(uint64_t address) {
	const Watch* const w{find_watch(address)};
	return w && w->has_image ? &w->image : nullptr;
}

}
