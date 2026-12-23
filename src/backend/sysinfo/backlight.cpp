#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

#include <fcntl.h>
#include <sys/epoll.h>
#include <systemd/sd-bus.h>
#include <unistd.h>

#include "backend/sysinfo/source.hpp"
#include "backend/timer.hpp"
#include "utils/log.hpp"

using namespace std;
using namespace std::chrono_literals;

namespace Fs = filesystem;

namespace {

// Some panels blink when their backlight is rewritten faster than this.
constexpr auto k_write_interval{50ms};

constexpr const char* k_service{"org.freedesktop.login1"};
constexpr uint64_t    k_call_timeout_us{100'000};

int             value_fd{-1};
long            max_value{};
optional<float> current{};
string          device{};
sd_bus*         bus{};

optional<float>    pending{}; // latest level asked for since the last write
Timer::EventHandle write_timer{};

long read_long(int fd) {
	array<char, 32> buf{};
	const ssize_t   n{pread(fd, buf.data(), buf.size(), 0)};
	long            v{-1};
	if(n > 0)
		from_chars(buf.data(), buf.data() + n, v);
	return v;
}

long read_long(const Fs::path& path) {
	const int fd{open(path.c_str(), O_RDONLY | O_CLOEXEC)};
	if(fd == -1)
		return -1;
	const long v{read_long(fd)};
	close(fd);
	return v;
}

int type_rank(const Fs::path& dir) {
	array<char, 16> buf{};
	const int       fd{open((dir / "type").c_str(), O_RDONLY | O_CLOEXEC)};
	if(fd == -1)
		return 3;
	const ssize_t n{read(fd, buf.data(), buf.size())};
	close(fd);
	const string_view t{buf.data(), n > 0 ? static_cast<size_t>(n) : 0};
	if(t.starts_with("firmware"))
		return 0;
	if(t.starts_with("platform"))
		return 1;
	return 2;
}

bool refresh() {
	const long v{read_long(value_fd)};
	if(v < 0)
		return false;
	const float next{static_cast<float>(v) / static_cast<float>(max_value)};
	if(current == next)
		return false;
	current = next;
	return true;
}

void close_bus() {
	bus = sd_bus_flush_close_unref(bus);
}

void write_brightness(float level) {
	if(value_fd == -1)
		return;
	if(!bus) {
		if(const int r{sd_bus_open_system(&bus)}; r < 0) {
			bus = nullptr;
			Log::logger(Log::LogLevel::Warning, "SysInfo: cannot reach logind: {}", strerror(-r));
			return;
		}
		sd_bus_set_method_call_timeout(bus, k_call_timeout_us);
	}

	const long     wanted{lround(clamp(level, 0.f, 1.f) * static_cast<float>(max_value))};
	const uint32_t raw{static_cast<uint32_t>(max(wanted, 1L))};

	// logind merges writes that outpace the device, and the kernel reports the result, so no reply is needed.
	sd_bus_message* m{};
	int             r{sd_bus_message_new_method_call(bus,
		&m,
		k_service,
		"/org/freedesktop/login1/session/auto",
		"org.freedesktop.login1.Session",
		"SetBrightness")};
	if(r >= 0)
		r = sd_bus_message_set_expect_reply(m, false);
	if(r >= 0)
		r = sd_bus_message_append(m, "ssu", "backlight", device.c_str(), raw);
	if(r >= 0)
		r = sd_bus_send(bus, m, nullptr);
	sd_bus_message_unref(m);
	if(r >= 0)
		r = sd_bus_flush(bus);
	if(r < 0) {
		Log::logger(Log::LogLevel::Warning, "SysInfo: setting brightness failed: {}", strerror(-r));
		close_bus();
	}
}

void on_write_timer() {
	write_timer = {};
	if(const auto level{exchange(pending, nullopt)})
		SysInfo::Backlight::set_brightness(*level);
}

}

namespace SysInfo::Backlight {

void init() {
	error_code ec{};
	Fs::path   best{};
	int        best_rank{4};
	for(const auto& e : Fs::directory_iterator("/sys/class/backlight", ec)) {
		if(const int r{type_rank(e.path())}; r < best_rank) {
			best_rank = r;
			best      = e.path();
		}
	}
	if(best.empty())
		return;

	device    = best.filename();
	max_value = read_long(best / "max_brightness");
	value_fd  = open((best / "actual_brightness").c_str(), O_RDONLY | O_CLOEXEC);
	if(max_value <= 0 || value_fd == -1) {
		shutdown();
		return;
	}
	// The kernel sysfs_notify()s actual_brightness on every change; it shows up as EPOLLPRI.
	refresh();
	if(!Detail::watch(value_fd, Detail::Tag::Backlight, EPOLLPRI))
		shutdown();
	else
		Log::logger(Log::LogLevel::Debug, R"_(SysInfo: backlight path="{}")_", best.string());
}

void shutdown() {
	release_control();
	if(value_fd != -1) {
		Detail::unwatch(value_fd);
		close(value_fd);
	}
	value_fd = -1;
	current.reset();
}

bool dispatch() {
	return value_fd != -1 && refresh();
}

optional<float> get_brightness() {
	return current;
}

void set_brightness(float level) {
	if(Timer::is_pending(write_timer)) {
		pending = level;
		return;
	}
	write_brightness(level);
	write_timer = Timer::push(k_write_interval, on_write_timer, 0.f);
}

void release_control() {
	if(Timer::cancel(write_timer)) {
		if(const auto level{exchange(pending, nullopt)})
			write_brightness(*level);
		// logind looks the sender up, so it drops a write whose connection is already gone. It handles messages in
		// order: once it answers a ping, the write before it has been accepted.
		if(bus)
			sd_bus_call_method(bus,
				k_service,
				"/org/freedesktop/login1",
				"org.freedesktop.DBus.Peer",
				"Ping",
				nullptr,
				nullptr,
				nullptr);
	}
	write_timer = {};
	close_bus();
}

}
