#include "backend/wminfo/capture.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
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
#include "backend/worker.hpp"
#include "ext-foreign-toplevel-list-v1-client-protocol.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include "utils/log.hpp"
#include "utils/page_resource.hpp"
#include "utils/memory.hpp"

using namespace std;
using namespace std::chrono;
using WmInfo::Detail::parse_hex;

namespace Capture {

using Clock = steady_clock;

using Utils::release;

constexpr uint32_t     k_max_extent{16384};
constexpr milliseconds k_retry_base{25};
constexpr milliseconds k_retry_max{1500};
// A column sum over this many rows of 8-bit values still fits 16 bits.
constexpr uint32_t k_max_u16_rows{UINT16_MAX / UINT8_MAX};

struct PixelFormat {
	uint32_t shm_format{};
	bool     has_alpha{};
	uint8_t  red{}; // byte offset of red; blue is at 2 - red
};

// In order of preference. Hyprland offers the first two, wlroots only what its renderer reads back fastest.
constexpr array<PixelFormat, 4> k_formats{{
	{.shm_format = WL_SHM_FORMAT_ARGB8888, .has_alpha = true, .red = 2},
	{.shm_format = WL_SHM_FORMAT_ABGR8888, .has_alpha = true, .red = 0},
	{.shm_format = WL_SHM_FORMAT_XRGB8888, .has_alpha = false, .red = 2},
	{.shm_format = WL_SHM_FORMAT_XBGR8888, .has_alpha = false, .red = 0},
}};

struct Toplevel {
	ext_foreign_toplevel_handle_v1* handle{};
	uint64_t                        id{};
};

// Buffer constraints arrive in any order and only apply once the session's done event commits them.
struct Constraints {
	uint32_t width{};
	uint32_t height{};
	size_t   format{k_formats.size()}; // index of the best one offered
};

struct Mapping {
	const uint8_t* data{};
	size_t         size{};

	Mapping(const uint8_t* arg_data, size_t arg_size) :
		data{arg_data},
		size{arg_size} {
	}

	Mapping(const Mapping&) = delete;

	Mapping& operator=(const Mapping&) = delete;

	~Mapping() { munmap(const_cast<uint8_t*>(data), size); }
};

struct ShmBuffer {
	wl_buffer*                buffer{};
	uint32_t                  width{};
	uint32_t                  height{};
	PixelFormat               format{};
	shared_ptr<const Mapping> mapping; // shared with a running ScaleJob, which may outlive the watch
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
	ShmBuffer                          buffer;
	Clock::time_point                  next_frame;
	Clock::time_point                  next_reopen;
	WmInfo::Image                      image;
	double                             factor{};              // buffer to image ratio of the current Image
	bool                               is_buffer_stale{true}; // not the last frame: damage all of it
	bool                               has_frame_data{};      // buffer holds the last complete frame
	bool                               is_frame_due{};        // capture once next_frame passes
	bool                               is_reopen_due{};       // session closed, reopen at next_reopen
	bool                               is_rescale_due{};      // target size changed, rescale the last frame
	bool                               is_scaling{};     // a ScaleJob reads the buffer: no capture into it
	bool                               has_image{};
	uint8_t                            failures{};
};

wl_registry*                                          registry{};
wl_callback*                                          registry_sync{};
wl_shm*                                               shm{};
ext_image_copy_capture_manager_v1*                    copy_manager{};
ext_foreign_toplevel_image_capture_source_manager_v1* source_manager{};
ext_foreign_toplevel_list_v1*                         list{};

bool    is_started{};
bool    is_supported{true};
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

uint64_t              next_watch_id{1};

Watch* find_watch(uint64_t address) {
	const auto it{ranges::find(watches, address, [](const WatchPtr& p) { return p->address; })};
	return it == watches.end() ? nullptr : it->get();
}

void release_buffer(ShmBuffer& b) {
	if(b.buffer)
		wl_buffer_destroy(b.buffer);
	b = {};
}

bool ensure_buffer(Watch& w, uint32_t width, uint32_t height, const PixelFormat& format) {
	ShmBuffer& b{w.buffer};
	if(b.buffer && b.width == width && b.height == height && b.format.shm_format == format.shm_format)
		return true;
	release_buffer(b);
	w.is_buffer_stale = true;
	w.has_frame_data  = false;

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

	b = {
		.buffer  = buffer,
		.width   = width,
		.height  = height,
		.format  = format,
		.mapping = make_shared<const Mapping>(static_cast<const uint8_t*>(data), size),
	};
	return true;
}

template<typename Acc>
void average(const uint8_t* src, uint32_t sw, uint32_t sh, PixelFormat format, uint32_t dw, uint32_t dh, uint8_t* out) {
	const size_t   row_bytes{size_t{sw} * 4};

	PageVector<uint32_t> xs(size_t{dw} + 1);
	for(uint32_t i{}; i <= dw; ++i)
		xs[i] = static_cast<uint32_t>(uint64_t{i} * sw / dw);
	PageVector<Acc> columns(row_bytes);

	for(uint32_t oy{}; oy < dh; ++oy) {
		const uint32_t y0{static_cast<uint32_t>(uint64_t{oy} * sh / dh)};
		const uint32_t y1{static_cast<uint32_t>(uint64_t{oy + 1} * sh / dh)};

		Acc* __restrict const col{columns.data()};
		{
			const uint8_t* __restrict const row{src + size_t{y0} * row_bytes};
			for(size_t i{}; i < row_bytes; ++i)
				col[i] = row[i];
		}
		for(uint32_t y{y0 + 1}; y < y1; ++y) {
			const uint8_t* __restrict const row{src + size_t{y} * row_bytes};
			for(size_t i{}; i < row_bytes; ++i)
				col[i] = static_cast<Acc>(col[i] + row[i]);
		}

		uint8_t* dst{out + size_t{oy} * dw * 4};
		for(uint32_t ox{}; ox < dw; ++ox, dst += 4) {
			uint64_t b{}, g{}, r{}, a{};
			for(uint32_t x{xs[ox]}; x < xs[ox + 1]; ++x) {
				const Acc* const p{col + size_t{x} * 4};
				b += p[2 - format.red];
				g += p[1];
				r += p[format.red];
				a += p[3];
			}
			const uint64_t count{uint64_t{y1 - y0} * (xs[ox + 1] - xs[ox])};
			const uint64_t alpha{format.has_alpha ? a : 255 * count};
			if(alpha == 0) {
				ranges::fill_n(dst, 4, uint8_t{0});
				continue;
			}
			dst[0] = static_cast<uint8_t>(min<uint64_t>(255, (r * 255 + alpha / 2) / alpha));
			dst[1] = static_cast<uint8_t>(min<uint64_t>(255, (g * 255 + alpha / 2) / alpha));
			dst[2] = static_cast<uint8_t>(min<uint64_t>(255, (b * 255 + alpha / 2) / alpha));
			dst[3] = static_cast<uint8_t>((alpha + count / 2) / count);
		}
	}
}

void request_frame(Watch& w);

struct ScaleJob final : Worker::Job {
	uint64_t                  watch_id{};
	shared_ptr<const Mapping> source;
	uint32_t                  source_width{};
	uint32_t                  source_height{};
	PixelFormat               format{};
	double                    factor{};
	uint32_t                  width{};
	uint32_t                  height{};
	PageVector<uint8_t>       rgba;

	void run() override {
		if(source.use_count() == 1)
			return; // the watch is gone
		rgba.resize(size_t{width} * height * 4);
		const auto scale{(source_height + height - 1) / height <= k_max_u16_rows ? average<uint16_t> : average<uint32_t>};
		scale(source->data, source_width, source_height, format, width, height, rgba.data());
	}

	void finish() override {
		const auto it{ranges::find(watches, watch_id, [](const WatchPtr& p) { return p->id; })};
		if(it == watches.end())
			return;
		Watch& w{**it};
		w.is_scaling = false;
		w.factor     = factor;

		// An equal result keeps the serial: Hyprland hands out a frame on every repaint of the monitor, even
		// when this window did not change.
		WmInfo::Image& image{w.image};
		const bool     is_new{!w.has_image || image.width != width || image.height != height || image.rgba != rgba};
		if(is_new) {
			image.width  = static_cast<uint16_t>(width);
			image.height = static_cast<uint16_t>(height);
			image.rgba   = std::move(rgba);
			++image.serial;
			w.has_image = true;
		}
		request_frame(w);
		// Last: the listener may unwatch, which destroys w.
		if(is_new && options.notify_images)
			options.notify_images();
	}
};

void start_scale(Watch& w) {
	const ShmBuffer& b{w.buffer};
	auto             job{make_unique<ScaleJob>()};
	job->watch_id      = w.id;
	job->source        = b.mapping;
	job->source_width  = b.width;
	job->source_height = b.height;
	job->format        = b.format;
	job->factor        = options.target_factor ? options.target_factor(w.address) : 1.0;
	job->width         = clamp<uint32_t>(static_cast<uint32_t>(lround(b.width * job->factor)), 1, b.width);
	job->height        = clamp<uint32_t>(static_cast<uint32_t>(lround(b.height * job->factor)), 1, b.height);
	w.is_scaling       = true;
	Worker::post(std::move(job));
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
	start_scale(w); // requests the next frame once the buffer is free again
}

void frame_failed(void* data, ext_image_copy_capture_frame_v1*, uint32_t reason) {
	Watch& w{*static_cast<Watch*>(data)};
	ext_image_copy_capture_frame_v1_destroy(w.frame);
	w.frame           = nullptr;
	w.is_buffer_stale = true;
	w.has_frame_data  = false;
	const bool is_resize{reason == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS};
	if(is_resize && w.serial != w.frame_serial) {
		request_frame(w); // the new constraints are committed already
		return;
	}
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
	const auto [width, height, format]{w.current};
	if(width == 0 || height == 0 || width > k_max_extent || height > k_max_extent) {
		schedule_reopen(w, "unusable buffer size");
		return;
	}
	if(format >= k_formats.size()) {
		schedule_reopen(w, "no supported shm format");
		return;
	}
	if(!ensure_buffer(w, width, height, k_formats[format])) {
		schedule_reopen(w, "no shm buffer");
		return;
	}

	w.frame_serial = w.serial;
	w.next_frame   = Clock::now() + options.frame_interval;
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
	if(w.frame || w.is_scaling || !w.session || w.serial == 0)
		return;
	if(Clock::now() < w.next_frame) {
		w.is_frame_due = true;
		schedule_tick();
		return;
	}
	capture_frame(w);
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

void session_dmabuf_device(void*, ext_image_copy_capture_session_v1*, wl_array*) {
}

void session_dmabuf_format(void*, ext_image_copy_capture_session_v1*, uint32_t, wl_array*) {
}

void session_done(void* data, ext_image_copy_capture_session_v1*) {
	Watch& w{*static_cast<Watch*>(data)};
	w.current = w.pending;
	// Every batch resends the full set, in no particular order.
	w.pending.format = k_formats.size();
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
		if(w.is_frame_due && w.next_frame <= now) {
			w.is_frame_due = false;
			request_frame(w);
		}
		if(w.is_rescale_due) {
			w.is_rescale_due = false;
			// A frame in flight may be writing the buffer; it rescales on arrival anyway.
			if(w.has_frame_data && !w.frame && !w.is_scaling)
				start_scale(w);
		}
	}
	schedule_tick();
}

void schedule_tick() {
	Timer::cancel(tick);
	tick = {};
	auto earliest{Clock::time_point::max()};
	for(const auto& p : watches) {
		if(p->is_reopen_due)
			earliest = min(earliest, p->next_reopen);
		if(p->is_frame_due)
			earliest = min(earliest, p->next_frame);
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

void registry_global(void*, wl_registry* reg, uint32_t name, const char* interface, uint32_t) {
	const string_view iface{interface};
	if(iface == wl_shm_interface.name && !shm) {
		shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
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
	is_started   = true;
	is_supported = true;
	registry     = wl_display_get_registry(display);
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
	if(shm)
		wl_shm_destroy(shm);
	if(registry)
		wl_registry_destroy(registry);
	list           = nullptr;
	registry_sync  = nullptr;
	copy_manager   = nullptr;
	source_manager = nullptr;
	shm            = nullptr;
	registry       = nullptr;
	capture_arena.release();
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
