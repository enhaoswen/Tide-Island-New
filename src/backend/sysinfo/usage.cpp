#include "backend/sysinfo/usage.hpp"

#include <array>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string_view>
#include <utility>

#include <fcntl.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/timerfd.h>

#include "backend/sysinfo/source.hpp"
#include "utils/log.hpp"

using namespace std;

namespace {

constexpr timespec k_interval{.tv_sec = 1, .tv_nsec = 0};
constexpr timespec k_first_sample{.tv_sec = 0, .tv_nsec = 250'000'000}; // CPU shows up soon after start

struct Percent {
	optional<uint8_t> value_{};
	array<char, 4>    text_{};
	size_t            size_{};

	bool set(optional<uint8_t> v) {
		if(value_ == v)
			return false;
		value_ = v;
		size_  = 0;
		if(v) {
			char* const end{to_chars(text_.data(), text_.data() + text_.size() - 1, *v).ptr};
			*end  = '%';
			size_ = static_cast<size_t>(end - text_.data()) + 1;
		}
		return true;
	}

	[[nodiscard]] string_view get_text() const { return {text_.data(), size_}; }
};

int timer_fd{-1};
int stat_fd{-1};
int meminfo_fd{-1};

uint64_t last_total{}, last_idle{};
bool     has_cpu_base{};

Percent cpu{};
Percent memory{};

uint8_t to_percent(uint64_t part, uint64_t whole) {
	return static_cast<uint8_t>((part * 100 + whole / 2) / whole);
}

optional<uint64_t> find_kib(string_view text, string_view key) {
	const size_t pos{text.find(key)};
	if(pos == string_view::npos)
		return nullopt;
	const char* p{text.data() + pos + key.size()};
	const char* end{text.data() + text.size()};
	while(p < end && *p == ' ')
		++p;
	uint64_t v{};
	if(from_chars(p, end, v).ec != errc{})
		return nullopt;
	return v;
}

optional<uint8_t> read_memory() {
	// MemTotal and MemAvailable are the first and third lines, well within 256 bytes.
	array<char, 256> buf{};
	const ssize_t    n{pread(meminfo_fd, buf.data(), buf.size(), 0)};
	if(n <= 0)
		return nullopt;
	const string_view text{buf.data(), static_cast<size_t>(n)};
	const auto        total{find_kib(text, "MemTotal:")};
	const auto        available{find_kib(text, "MemAvailable:")};
	if(!total || !available || *available > *total || *total == 0)
		return nullopt;
	return to_percent(*total - *available, *total);
}

optional<uint8_t> read_cpu() {
	// First line: "cpu  user nice system idle iowait irq softirq steal guest guest_nice".
	array<char, 256> buf{};
	const ssize_t    n{pread(stat_fd, buf.data(), buf.size(), 0)};
	if(n <= 3)
		return cpu.value_;
	const char* p{buf.data() + 3};
	const char* end{buf.data() + n};
	uint64_t    total{}, idle{};
	// guest and guest_nice are already counted in user and nice.
	for(int i{}; i < 8; ++i) {
		while(p < end && *p == ' ')
			++p;
		uint64_t v{};
		const auto [next, ec]{from_chars(p, end, v)};
		if(ec != errc{})
			return cpu.value_;
		p = next;
		total += v;
		if(i == 3 || i == 4)
			idle += v;
	}

	const bool     had_base{exchange(has_cpu_base, true)};
	const uint64_t prev_total{exchange(last_total, total)};
	const uint64_t prev_idle{exchange(last_idle, idle)};
	if(!had_base)
		return cpu.value_;
	if(total < prev_total || idle < prev_idle)
		return nullopt;
	const uint64_t d_total{total - prev_total};
	const uint64_t d_idle{idle - prev_idle};
	// No ticks elapsed: keep the last value instead of reading 0%.
	if(d_total == 0 || d_idle > d_total)
		return cpu.value_;
	return to_percent(d_total - d_idle, d_total);
}

bool refresh() {
	const bool is_memory_changed{memory.set(read_memory())};
	const bool is_cpu_changed{cpu.set(read_cpu())};
	return is_memory_changed || is_cpu_changed;
}

}

namespace SysInfo::Usage {

void start() {
	if(timer_fd != -1)
		return;
	meminfo_fd = open("/proc/meminfo", O_RDONLY | O_CLOEXEC);
	stat_fd    = open("/proc/stat", O_RDONLY | O_CLOEXEC);
	timer_fd   = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
	if(meminfo_fd == -1 || stat_fd == -1 || timer_fd == -1) {
		Log::logger(Log::LogLevel::Warning, "SysInfo: usage start failed: {}", strerror(errno));
		stop();
		return;
	}
	const itimerspec spec{.it_interval = k_interval, .it_value = k_first_sample};
	if(timerfd_settime(timer_fd, 0, &spec, nullptr) == -1 || !Detail::watch(timer_fd, Detail::Tag::Usage, EPOLLIN)) {
		stop();
		return;
	}
	refresh();
}

void stop() {
	if(timer_fd != -1) {
		Detail::unwatch(timer_fd);
		close(timer_fd);
	}
	if(stat_fd != -1)
		close(stat_fd);
	if(meminfo_fd != -1)
		close(meminfo_fd);
	timer_fd     = -1;
	stat_fd      = -1;
	meminfo_fd   = -1;
	has_cpu_base = false;
	cpu.set(nullopt);
	memory.set(nullopt);
}

bool is_active() {
	return timer_fd != -1;
}

bool dispatch() {
	if(timer_fd == -1)
		return false;
	uint64_t expirations{};
	if(read(timer_fd, &expirations, sizeof expirations) != sizeof expirations)
		return false;
	return refresh();
}

optional<uint8_t> get_cpu() {
	return cpu.value_;
}

optional<uint8_t> get_memory() {
	return memory.value_;
}

string_view get_cpu_text() {
	return cpu.get_text();
}

string_view get_memory_text() {
	return memory.get_text();
}

}
