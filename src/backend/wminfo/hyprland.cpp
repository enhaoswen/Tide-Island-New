#include "backend/wminfo/hyprland.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <malloc.h>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>
#include <wayland-client.h>
#include <glaze/json/read.hpp>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>

#include "ext-foreign-toplevel-list-v1-client-protocol.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include "backend/timer.hpp"
#include "backend/wayland.hpp"
#include "utils/log.hpp"
#include "utils/page_resource.hpp"

using namespace std;
using namespace std::chrono;

namespace Hyprland::Raw {

struct WorkspaceRef {
	optional<int32_t> id;
};

struct Monitor {
	int32_t           id{};
	string            name;
	int32_t           width{};
	int32_t           height{};
	int32_t           x{};
	int32_t           y{};
	float             scale{1.f};
	int32_t           transform{};
	array<int32_t, 4> reserved{};
	WorkspaceRef      active_workspace;
	bool              focused{};
	bool              disabled{};
};

struct Workspace {
	optional<int32_t> id;
	optional<int32_t> monitor_id;
	int32_t           windows{};
};

struct Client {
	string            address;
	bool              mapped{};
	bool              hidden{};
	array<int32_t, 2> at{};
	array<int32_t, 2> size{};
	WorkspaceRef      workspace;
	bool              floating{};
	int32_t           monitor{};
	int32_t           focus_history_id{};
	string            stable_id;
};

}

template<>
struct glz::meta<Hyprland::Raw::Monitor> {
	using T                     = Hyprland::Raw::Monitor;
	static constexpr auto value = glz::object("id",
		&T::id,
		"name",
		&T::name,
		"width",
		&T::width,
		"height",
		&T::height,
		"x",
		&T::x,
		"y",
		&T::y,
		"scale",
		&T::scale,
		"transform",
		&T::transform,
		"reserved",
		&T::reserved,
		"activeWorkspace",
		&T::active_workspace,
		"focused",
		&T::focused,
		"disabled",
		&T::disabled);
};

template<>
struct glz::meta<Hyprland::Raw::Workspace> {
	using T                     = Hyprland::Raw::Workspace;
	static constexpr auto value = glz::object("id", &T::id, "monitorID", &T::monitor_id, "windows", &T::windows);
};

template<>
struct glz::meta<Hyprland::Raw::Client> {
	using T                     = Hyprland::Raw::Client;
	static constexpr auto value = glz::object("address",
		&T::address,
		"mapped",
		&T::mapped,
		"hidden",
		&T::hidden,
		"at",
		&T::at,
		"size",
		&T::size,
		"workspace",
		&T::workspace,
		"floating",
		&T::floating,
		"monitor",
		&T::monitor,
		"focusHistoryID",
		&T::focus_history_id,
		"stableId",
		&T::stable_id);
};

namespace {

using Hyprland::Update;

constexpr glz::opts    k_read_opts{.error_on_unknown_keys = false};
constexpr timeval      k_ipc_timeout{.tv_sec = 1, .tv_usec = 0};
constexpr milliseconds k_refresh_delay{50};
constexpr size_t       k_max_line{size_t{64} * 1024};

// Events that change window counts, the active workspace or which monitor shows a workspace.
// Window geometry needs none: the Windows layer polls it. Hyprland sends both the plain and the
// v2 form of most events, so only one of each pair is listed.
constexpr array<string_view, 8> k_refresh_events{
	"openwindow",
	"closewindow",
	"movewindowv2",
	"workspacev2",
	"moveworkspacev2",
	"monitoraddedv2",
	"monitorremovedv2",
	"configreloaded",
};

// Each layer keeps its containers in its own arena, so stopping a layer returns all of its memory.
PageResource core_arena;
PageResource windows_arena;

pmr::string socket_dir{&core_arena}; // "$XDG_RUNTIME_DIR/hypr/$HYPRLAND_INSTANCE_SIGNATURE/"
int         event_fd{-1};
pmr::string line_buffer{&core_arena};

pmr::vector<Hyprland::Monitor> monitors{&core_arena};

constexpr array<Hyprland::Workspace, Hyprland::k_workspace_count> absent_workspaces() {
	array<Hyprland::Workspace, Hyprland::k_workspace_count> out{};
	for(int32_t i{}; i < Hyprland::k_workspace_count; ++i)
		out[static_cast<size_t>(i)].id = i + 1;
	return out;
}

array<Hyprland::Workspace, Hyprland::k_workspace_count> workspaces{absent_workspaces()};
int32_t                                                 active_workspace{};

Timer::EventHandle            refresh_timer{};
bool                          is_windows_active{};
Hyprland::Windows::Options    windows_options{};
pmr::vector<Hyprland::Window> windows{&windows_arena};
Timer::EventHandle            poll_timer{};
bool                          has_warned_stable_id{};

void (*listener)(Update){};

void notify(Update u) {
	if(u != Update::None && listener)
		listener(u);
}

template<typename C>
void release(C& c) {
	C{c.get_allocator()}.swap(c);
}

void trim_heap() {
#ifdef __GLIBC__
	malloc_trim(0);
#endif
}

void cancel_timer(Timer::EventHandle& timer) {
	Timer::cancel(timer);
	timer = {};
}

int connect_socket(string_view name) {
	sockaddr_un addr{.sun_family = AF_UNIX, .sun_path = {}};
	if(socket_dir.size() + name.size() >= sizeof(addr.sun_path)) {
		Log::logger(Log::LogLevel::Warning, R"_(Hyprland: socket path too long, path="{}{}")_", socket_dir, name);
		return -1;
	}
	ranges::copy(name, ranges::copy(socket_dir, addr.sun_path).out);
	const string_view path{addr.sun_path};

	const int fd{socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)};
	if(fd == -1) {
		Log::logger(Log::LogLevel::Warning, "Hyprland: socket failed: {}", strerror(errno));
		return -1;
	}
	if(connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == -1) {
		Log::logger(Log::LogLevel::Warning, R"_(Hyprland: connect failed: {}, path="{}")_", strerror(errno), path);
		close(fd);
		return -1;
	}
	return fd;
}

optional<PageString> request(string_view command) {
	const int fd{connect_socket(".socket.sock")};
	if(fd == -1)
		return nullopt;
	// Hyprland answers from its main thread; a hung compositor must not hang the island.
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &k_ipc_timeout, sizeof(k_ipc_timeout));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &k_ipc_timeout, sizeof(k_ipc_timeout));

	for(size_t sent{}; sent < command.size();) {
		const ssize_t n{send(fd, command.data() + sent, command.size() - sent, MSG_NOSIGNAL)};
		if(n == -1 && errno == EINTR)
			continue;
		if(n <= 0) {
			Log::logger(Log::LogLevel::Warning, "Hyprland: send {} failed: {}", command, strerror(errno));
			close(fd);
			return nullopt;
		}
		sent += static_cast<size_t>(n);
	}

	PageString out;
	size_t     used{};
	while(true) {
		if(out.size() - used < 4096)
			out.resize(max<size_t>(out.size() * 2, 8192));
		const ssize_t n{read(fd, out.data() + used, out.size() - used)};
		if(n > 0) {
			used += static_cast<size_t>(n);
			continue;
		}
		if(n == 0)
			break;
		if(errno == EINTR)
			continue;
		Log::logger(Log::LogLevel::Warning, "Hyprland: read {} failed: {}", command, strerror(errno));
		close(fd);
		return nullopt;
	}
	close(fd);
	out.resize(used);
	return out;
}

template<typename T>
[[nodiscard]] bool query(string_view command, T& out) {
	const auto reply{request(command)};
	if(!reply)
		return false;
	if(const auto error{glz::read<k_read_opts>(out, *reply)}) {
		Log::logger(Log::LogLevel::Warning, "Hyprland: bad {} reply: {}", command, glz::format_error(error, *reply));
		return false;
	}
	return true;
}

uint64_t parse_hex(string_view s) {
	if(s.starts_with("0x"))
		s.remove_prefix(2);
	uint64_t   value{};
	const auto [end, ec]{from_chars(s.data(), s.data() + s.size(), value, 16)};
	return ec == errc{} && end == s.data() + s.size() ? value : 0;
}

optional<int32_t> parse_int(string_view s) {
	int32_t    value{};
	const auto [end, ec]{from_chars(s.data(), s.data() + s.size(), value)};
	if(ec != errc{} || end != s.data() + s.size())
		return nullopt;
	return value;
}

constexpr bool is_tracked(const optional<int32_t>& id) {
	return id && *id >= 1 && *id <= Hyprland::k_workspace_count;
}

uint16_t to_u16(int64_t v) {
	return static_cast<uint16_t>(clamp<int64_t>(v, 0, UINT16_MAX));
}

// Monitor ids are small; -1 stands for none.
int8_t to_monitor(int32_t v) {
	return static_cast<int8_t>(clamp<int32_t>(v, -1, INT8_MAX));
}

namespace Capture {

using Clock = steady_clock;

constexpr uint32_t     k_max_extent{16384};
constexpr milliseconds k_retry_base{25};
constexpr milliseconds k_retry_max{1500};
// A column sum over this many rows of 8-bit values still fits 16 bits.
constexpr uint32_t     k_max_u16_rows{UINT16_MAX / UINT8_MAX};

struct Toplevel {
	ext_foreign_toplevel_handle_v1* handle{};
	uint64_t                        id{};
};

// Buffer constraints arrive in any order and only apply once the session's done event commits them.
struct Constraints {
	uint32_t width{};
	uint32_t height{};
	bool     has_argb{};
	bool     has_xrgb{};
};

struct ShmBuffer {
	wl_buffer*     buffer{};
	size_t         size{};
	uint32_t       width{};
	uint32_t       height{};
	uint32_t       format{};
	const uint8_t* data{};
};

struct Watch {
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
	Hyprland::Image                    image;
	double                             factor{};              // buffer to image ratio of the current Image
	bool                               is_buffer_stale{true}; // not the last frame: damage all of it
	bool                               has_frame_data{};      // buffer holds the last complete frame
	bool                               is_frame_due{};        // capture once next_frame passes
	bool                               is_reopen_due{};       // session closed, reopen at next_reopen
	bool                               is_rescale_due{};      // target size changed, rescale the last frame
	bool                               has_image{};
	uint8_t                            failures{};
};

wl_registry*                                          registry{};
wl_callback*                                          registry_sync{};
wl_shm*                                               shm{};
ext_image_copy_capture_manager_v1*                    copy_manager{};
ext_foreign_toplevel_image_capture_source_manager_v1* source_manager{};
ext_foreign_toplevel_list_v1*                         list{};

bool is_started{};
bool is_supported{true};

struct WatchDeleter {
	void operator()(Watch* w) const { pmr::polymorphic_allocator<Watch>{&windows_arena}.delete_object(w); }
};

using WatchPtr = unique_ptr<Watch, WatchDeleter>;

pmr::vector<Toplevel> toplevels{&windows_arena};
pmr::vector<WatchPtr> watches{&windows_arena};
Timer::EventHandle    tick{};

PageVector<uint32_t> scratch_xs;
PageVector<uint16_t> scratch_u16;
PageVector<uint32_t> scratch_u32;
PageVector<uint8_t>  scratch_rgba;

Watch* find_watch(uint64_t address) {
	const auto it{ranges::find(watches, address, [](const WatchPtr& p) { return p->address; })};
	return it == watches.end() ? nullptr : it->get();
}

void release_buffer(ShmBuffer& b) {
	if(b.buffer)
		wl_buffer_destroy(b.buffer);
	if(b.data)
		munmap(const_cast<uint8_t*>(b.data), b.size);
	b = {};
}

bool ensure_buffer(Watch& w, uint32_t width, uint32_t height, uint32_t format) {
	ShmBuffer& b{w.buffer};
	if(b.buffer && b.width == width && b.height == height && b.format == format)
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
	wl_buffer* const buffer{wl_shm_pool_create_buffer(pool,
		0,
		static_cast<int32_t>(width),
		static_cast<int32_t>(height),
		static_cast<int32_t>(stride),
		format),};
	wl_shm_pool_destroy(pool);

	b = {
		.buffer = buffer,
		.size   = size,
		.width  = width,
		.height = height,
		.format = format,
		.data   = static_cast<const uint8_t*>(data),
	};
	return true;
}

template<typename Acc>
void average(const ShmBuffer& src, uint32_t dw, uint32_t dh, uint8_t* out, PageVector<Acc>& columns) {
	const uint32_t sw{src.width};
	const uint32_t sh{src.height};
	const size_t   row_bytes{size_t{sw} * 4};
	const bool     has_alpha{src.format == WL_SHM_FORMAT_ARGB8888};

	scratch_xs.resize(size_t{dw} + 1);
	for(uint32_t i{}; i <= dw; ++i)
		scratch_xs[i] = static_cast<uint32_t>(uint64_t{i} * sw / dw);
	columns.resize(row_bytes);

	for(uint32_t oy{}; oy < dh; ++oy) {
		const uint32_t y0{static_cast<uint32_t>(uint64_t{oy} * sh / dh)};
		const uint32_t y1{static_cast<uint32_t>(uint64_t{oy + 1} * sh / dh)};

		Acc* __restrict const col{columns.data()};
		{
			const uint8_t* __restrict const row{src.data + size_t{y0} * row_bytes};
			for(size_t i{}; i < row_bytes; ++i)
				col[i] = row[i];
		}
		for(uint32_t y{y0 + 1}; y < y1; ++y) {
			const uint8_t* __restrict const row{src.data + size_t{y} * row_bytes};
			for(size_t i{}; i < row_bytes; ++i)
				col[i] = static_cast<Acc>(col[i] + row[i]);
		}

		uint8_t* dst{out + size_t{oy} * dw * 4};
		for(uint32_t ox{}; ox < dw; ++ox, dst += 4) {
			// ARGB8888 / XRGB8888 are little-endian words: bytes are B, G, R, A.
			uint64_t b{}, g{}, r{}, a{};
			for(uint32_t x{scratch_xs[ox]}; x < scratch_xs[ox + 1]; ++x) {
				const Acc* const p{col + size_t{x} * 4};
				b += p[0];
				g += p[1];
				r += p[2];
				a += p[3];
			}
			const uint64_t count{uint64_t{y1 - y0} * (scratch_xs[ox + 1] - scratch_xs[ox])};
			const uint64_t alpha{has_alpha ? a : 255 * count};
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

// The buffer is in the window's monitor pixels; dividing by that monitor's scale gives logical size,
// which is steadier than the IPC size while the window resizes.
double target_factor(const Watch& w) {
	float monitor_scale{1.f};
	if(const auto win{ranges::find(windows, w.address, &Hyprland::Window::address)}; win != windows.end())
		if(const auto m{ranges::find(monitors, win->monitor, &Hyprland::Monitor::id)}; m != monitors.end())
			monitor_scale = m->scale;
	const float island_scale{Wayland::get_scale()};
	return min(1.0,
		static_cast<double>(windows_options.image_scale) * (island_scale > 0.f ? island_scale : 1.f) / monitor_scale);
}

// Returns false when the result equals the current Image, which then keeps its serial: Hyprland
// hands out a frame on every repaint of the monitor, even when this window did not change.
bool downscale(Watch& w) {
	const uint32_t sw{w.buffer.width};
	const uint32_t sh{w.buffer.height};
	w.factor = target_factor(w);
	const uint32_t dw{clamp<uint32_t>(static_cast<uint32_t>(lround(sw * w.factor)), 1, sw)};
	const uint32_t dh{clamp<uint32_t>(static_cast<uint32_t>(lround(sh * w.factor)), 1, sh)};

	scratch_rgba.resize(size_t{dw} * dh * 4);
	if((sh + dh - 1) / dh <= k_max_u16_rows)
		average(w.buffer, dw, dh, scratch_rgba.data(), scratch_u16);
	else
		average(w.buffer, dw, dh, scratch_rgba.data(), scratch_u32);

	auto& [width, height, serial, rgba]{w.image};
	if(w.has_image && width == dw && height == dh && rgba == scratch_rgba)
		return false;
	width  = static_cast<uint16_t>(dw);
	height = static_cast<uint16_t>(dh);
	rgba.swap(scratch_rgba);
	++serial;
	w.has_image = true;
	return true;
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

void request_frame(Watch& w);

void frame_ready(void* data, ext_image_copy_capture_frame_v1*) {
	Watch& w{*static_cast<Watch*>(data)};
	ext_image_copy_capture_frame_v1_destroy(w.frame);
	w.frame           = nullptr;
	w.failures        = 0;
	w.is_buffer_stale = false;
	w.has_frame_data  = true;
	const bool is_new{downscale(w)};
	request_frame(w);
	// Last: the listener may unwatch, which destroys w.
	if(is_new)
		notify(Update::Images);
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
	const auto [width, height, has_argb, has_xrgb]{w.current};
	if(width == 0 || height == 0 || width > k_max_extent || height > k_max_extent) {
		schedule_reopen(w, "unusable buffer size");
		return;
	}
	if(!has_argb && !has_xrgb) {
		schedule_reopen(w, "no supported shm format");
		return;
	}
	if(!ensure_buffer(w, width, height, has_argb ? WL_SHM_FORMAT_ARGB8888 : WL_SHM_FORMAT_XRGB8888)) {
		schedule_reopen(w, "no shm buffer");
		return;
	}

	w.frame_serial = w.serial;
	w.next_frame   = Clock::now() + windows_options.frame_interval;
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
	if(w.frame || !w.session || w.serial == 0)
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
	if(format == WL_SHM_FORMAT_ARGB8888)
		w.pending.has_argb = true;
	else if(format == WL_SHM_FORMAT_XRGB8888)
		w.pending.has_xrgb = true;
}

void session_dmabuf_device(void*, ext_image_copy_capture_session_v1*, wl_array*) {
}

void session_dmabuf_format(void*, ext_image_copy_capture_session_v1*, uint32_t, wl_array*) {
}

void session_done(void* data, ext_image_copy_capture_session_v1*) {
	Watch& w{*static_cast<Watch*>(data)};
	w.current          = w.pending;
	// Every batch resends the full set, in no particular order.
	w.pending.has_argb = false;
	w.pending.has_xrgb = false;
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
	bool       has_rescaled{};
	for(const auto& p : watches) {
		Watch& w{*p};
		if(w.is_reopen_due && w.next_reopen <= now) {
			w.is_reopen_due = false;
			open_session(w);
		}
		if(w.is_frame_due && w.next_frame <= now)
			capture_frame(w);
		if(w.is_rescale_due) {
			w.is_rescale_due = false;
			// A frame in flight may be writing the buffer; it rescales on arrival anyway.
			if(w.has_frame_data && !w.frame)
				has_rescaled = downscale(w) || has_rescaled;
		}
	}
	schedule_tick();
	if(has_rescaled)
		notify(Update::Images);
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
void start(wl_display* display) {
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
	release(scratch_xs);
	release(scratch_u16);
	release(scratch_u32);
	release(scratch_rgba);
	is_started   = false;
	is_supported = true;
}

bool watch(uint64_t address, uint64_t stable_id) {
	if(!is_started || !is_supported)
		return false;
	if(find_watch(address))
		return true;
	WatchPtr w{pmr::polymorphic_allocator<Watch>{&windows_arena}.new_object<Watch>()};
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
		if(p->has_image && p->factor != target_factor(*p)) {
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
	const auto erased{ranges::remove_if(watches,
		[&](const WatchPtr& p) {
			if(ranges::contains(windows, p->address, &Hyprland::Window::address))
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

const Hyprland::Image* get_image(uint64_t address) {
	const Watch* const w{find_watch(address)};
	return w && w->has_image ? &w->image : nullptr;
}

}

Update refresh_workspaces() {
	pmr::vector<Hyprland::Raw::Monitor>   raw_monitors{&core_arena};
	pmr::vector<Hyprland::Raw::Workspace> raw_workspaces{&core_arena};
	if(!query("j/monitors", raw_monitors) || !query("j/workspaces", raw_workspaces))
		return Update::None;

	pmr::vector<Hyprland::Monitor> new_monitors{&core_arena};
	new_monitors.reserve(raw_monitors.size());
	for(auto& m : raw_monitors) {
		if(m.disabled)
			continue;
		const float    scale{m.scale > 0.f ? m.scale : 1.f};
		const uint16_t width{to_u16(lround(static_cast<float>(m.width) / scale))};
		const uint16_t height{to_u16(lround(static_cast<float>(m.height) / scale))};
		const bool     is_rotated{m.transform % 2 != 0};
		new_monitors.push_back({
			.id = to_monitor(m.id),
			.x = m.x,
			.y = m.y,
			.width = is_rotated ? height : width,
			.height = is_rotated ? width : height,
			.scale = scale,
			.reserved = {to_u16(m.reserved[0]), to_u16(m.reserved[1]), to_u16(m.reserved[2]), to_u16(m.reserved[3])},
			.active_workspace = m.active_workspace.id.value_or(0),
			.is_focused = m.focused,
			.name = std::move(m.name),
		});
	}

	auto new_workspaces{absent_workspaces()};
	for(const auto& w : raw_workspaces) {
		if(!is_tracked(w.id))
			continue;
		new_workspaces[static_cast<size_t>(*w.id - 1)] = {
			.id           = *w.id,
			.monitor      = to_monitor(w.monitor_id.value_or(-1)),
			.window_count = to_u16(w.windows),
			.is_present   = true,
		};
	}

	const auto focus{[](const Hyprland::Monitor& m) { return pair{m.active_workspace, m.is_focused}; }};
	const bool is_focus_same{ranges::equal(new_monitors, monitors, {}, focus, focus)};
	Update     changed{};
	if(new_monitors != monitors || new_workspaces != workspaces)
		changed = Update::Workspaces;
	if(!is_focus_same)
		changed = changed | Update::Active;
	monitors   = std::move(new_monitors);
	workspaces = new_workspaces;

	if(const auto focused{ranges::find_if(monitors, &Hyprland::Monitor::is_focused)};
		focused != monitors.end() && focused->active_workspace != active_workspace) {
		active_workspace = focused->active_workspace;
		changed          = changed | Update::Active;
	}
	return changed;
}

Update refresh_windows() {
	pmr::vector<Hyprland::Raw::Client> raw_clients{&windows_arena};
	if(!query("j/clients", raw_clients))
		return Update::None;

	pmr::vector<Hyprland::Window> new_windows{&windows_arena};
	new_windows.reserve(raw_clients.size());
	for(auto& c : raw_clients) {
		if(!c.mapped || !is_tracked(c.workspace.id))
			continue;
		new_windows.push_back({
			.address     = parse_hex(c.address),
			.stable_id   = parse_hex(c.stable_id),
			.workspace   = *c.workspace.id,
			.monitor     = to_monitor(c.monitor),
			.x           = c.at[0],
			.y           = c.at[1],
			.width       = to_u16(c.size[0]),
			.height      = to_u16(c.size[1]),
			.focus_order = to_u16(c.focus_history_id),
			.is_floating = c.floating,
			.is_hidden   = c.hidden,
		});
	}
	if(new_windows == windows)
		return Update::None;
	windows = std::move(new_windows);
	Capture::retain();
	return Update::Windows;
}

void on_refresh_timer() {
	refresh_timer = {};
	Update changed{refresh_workspaces()};
	if(is_windows_active) {
		changed = changed | refresh_windows();
		Capture::sync_scale();
	}
	notify(changed);
}

void schedule_refresh() {
	if(!Timer::is_pending(refresh_timer))
		refresh_timer = Timer::push(k_refresh_delay, on_refresh_timer, 0.f);
}

void on_poll_timer() {
	poll_timer = Timer::push(windows_options.poll_interval, on_poll_timer, 0.f);
	const Update changed{refresh_windows()};
	Capture::sync_scale();
	notify(changed);
}

Update set_active(int32_t id) {
	if(const auto focused{ranges::find_if(monitors, &Hyprland::Monitor::is_focused)}; focused != monitors.end())
		focused->active_workspace = id;
	if(id == active_workspace)
		return Update::None;
	active_workspace = id;
	return Update::Active;
}

Update handle_event(string_view line) {
	const size_t sep{line.find(">>")};
	if(sep == string_view::npos)
		return Update::None;
	const string_view name{line.substr(0, sep)};
	const string_view data{line.substr(sep + 2)};

	Update changed{};
	if(name == "workspacev2") {
		if(const auto id{parse_int(data.substr(0, data.find(',')))})
			changed = set_active(*id);
	} else if(name == "focusedmonv2") {
		const size_t      comma{data.rfind(',')};
		const string_view monitor{data.substr(0, comma)};
		const auto        id{comma == string_view::npos ? nullopt : parse_int(data.substr(comma + 1))};
		if(!id)
			return Update::None;
		bool is_known{};
		for(auto& m : monitors) {
			const bool is_focused{m.name == monitor};
			if(m.is_focused != is_focused)
				changed = Update::Active;
			m.is_focused = is_focused;
			is_known     = is_known || is_focused;
		}
		changed = changed | set_active(*id);
		if(!is_known)
			schedule_refresh();
	}

	if(ranges::contains(k_refresh_events, name))
		schedule_refresh();
	return changed;
}

}

namespace Hyprland {

bool start() {
	if(event_fd != -1)
		return true;
	const char* runtime{getenv("XDG_RUNTIME_DIR")};
	const char* signature{getenv("HYPRLAND_INSTANCE_SIGNATURE")};
	if(!runtime || !*runtime || !signature || !*signature) {
		Log::logger(Log::LogLevel::Debug, "Hyprland: not running under Hyprland");
		return false;
	}
	socket_dir = format("{}/hypr/{}/", runtime, signature);

	// Connect before the first query so no event between the two is lost.
	event_fd = connect_socket(".socket2.sock");
	if(event_fd == -1) {
		stop();
		return false;
	}
	if(const int flags{fcntl(event_fd, F_GETFL)}; flags == -1 || fcntl(event_fd, F_SETFL, flags | O_NONBLOCK) == -1) {
		Log::logger(Log::LogLevel::Warning, "Hyprland: fcntl failed: {}", strerror(errno));
		stop();
		return false;
	}

	static_cast<void>(refresh_workspaces());
	Log::logger(Log::LogLevel::Debug,
		"Hyprland: started, {} monitors, active workspace {}",
		monitors.size(),
		active_workspace);
	return true;
}

void stop() {
	Windows::stop();
	cancel_timer(refresh_timer);
	if(event_fd != -1)
		close(event_fd);
	event_fd = -1;
	release(socket_dir);
	release(line_buffer);
	release(monitors);
	core_arena.release();
	workspaces       = absent_workspaces();
	active_workspace = 0;
	trim_heap();
}

bool is_active() {
	return event_fd != -1;
}

int get_fd() {
	return event_fd;
}

void process() {
	if(event_fd == -1)
		return;

	array<char, 4096> buf{};
	bool              is_closed{};
	while(true) {
		const ssize_t n{read(event_fd, buf.data(), buf.size())};
		if(n > 0) {
			line_buffer.append(buf.data(), static_cast<size_t>(n));
			continue;
		}
		if(n == -1 && errno == EINTR)
			continue;
		if(n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK))
			break;
		Log::logger(Log::LogLevel::Warning,
			"Hyprland: event socket closed{}",
			n == 0 ? string{} : format(": {}", strerror(errno)));
		is_closed = true;
		break;
	}

	Update changed{};
	size_t start{};
	for(size_t end; (end = line_buffer.find('\n', start)) != string::npos; start = end + 1)
		changed = changed | handle_event(string_view{line_buffer}.substr(start, end - start));
	line_buffer.erase(0, start);
	if(line_buffer.size() > k_max_line) {
		Log::logger(Log::LogLevel::Warning, "Hyprland: dropping an event line over {} bytes", k_max_line);
		line_buffer.clear();
	}

	if(is_closed) {
		stop();
		changed = Update::Active | Update::Workspaces | Update::Windows | Update::Images;
	}
	notify(changed);
}

void set_listener(void (*l)(Update)) {
	listener = l;
}

span<const Monitor> get_monitors() {
	return monitors;
}

span<const Workspace, k_workspace_count> get_workspaces() {
	return workspaces;
}

int32_t get_active_workspace() {
	return active_workspace;
}

}

namespace Hyprland::Windows {

bool start(const Options& options) {
	if(event_fd == -1)
		return false;
	windows_options                = options;
	windows_options.poll_interval  = max(windows_options.poll_interval, 1ms);
	windows_options.frame_interval = max(windows_options.frame_interval, 0ms);
	windows_options.image_scale    = clamp(windows_options.image_scale, 0.01f, 1.f);
	Capture::start(Wayland::get_display());
	Capture::sync_scale();
	cancel_timer(poll_timer);
	poll_timer = Timer::push(windows_options.poll_interval, on_poll_timer, 0.f);
	if(!is_windows_active) {
		is_windows_active = true;
		static_cast<void>(refresh_windows());
		Log::logger(Log::LogLevel::Debug, "Hyprland: tracking {} windows", windows.size());
	}
	return true;
}

void stop() {
	if(!is_windows_active)
		return;
	is_windows_active = false;
	cancel_timer(poll_timer);
	Capture::stop();
	release(windows);
	windows_arena.release();
	trim_heap();
}

bool is_active() {
	return is_windows_active;
}

span<const Window> get_windows() {
	return windows;
}

bool watch(uint64_t address) {
	if(!is_windows_active)
		return false;
	const auto it{ranges::find(windows, address, &Window::address)};
	if(it == windows.end())
		return false;
	if(it->stable_id == 0) {
		if(!has_warned_stable_id)
			Log::logger(Log::LogLevel::Warning, "Hyprland: this version reports no window stableId, no window images");
		has_warned_stable_id = true;
		return false;
	}
	return Capture::watch(address, it->stable_id);
}

void unwatch(uint64_t address) {
	Capture::unwatch(address);
}

void unwatch_all() {
	Capture::unwatch_all();
}

const Image* get_image(uint64_t address) {
	return Capture::get_image(address);
}

}
