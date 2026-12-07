#include "backend/sysinfo/usage.hpp"

#include <array>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string_view>



#include <fcntl.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/timerfd.h>

#include "backend/sysinfo/source.hpp"
#include "utils/log.hpp"

using namespace std;

namespace {

constexpr timespec k_interval{.tv_sec = 1, .tv_nsec = 0};

int timer_fd{-1};
int meminfo_fd{-1};

optional<uint8_t> memory{};
array<char, 4>    memory_text{};
size_t            memory_text_size{};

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
	return static_cast<uint8_t>(((*total - *available) * 100 + *total / 2) / *total);
}

bool refresh() {
	auto const next{read_memory()};
	if(memory == next)
		return false;
	memory           = next;
	memory_text_size = 0;
	if(memory) {
		const auto [end, ec]{to_chars(memory_text.data(), memory_text.data() + memory_text.size() - 1, *memory)};
		*end             = '%';
		memory_text_size = static_cast<size_t>(end - memory_text.data()) + 1;
	}
	return true;
}

}

namespace SysInfo::Usage {

void start() {
	if(timer_fd != -1)
		return;
	meminfo_fd = open("/proc/meminfo", O_RDONLY | O_CLOEXEC);
	timer_fd   = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
	if(meminfo_fd == -1 || timer_fd == -1) {
		Log::logger(Log::LogLevel::Warning, "SysInfo: usage start failed: {}", strerror(errno));
		stop();
		return;
	}
	const itimerspec spec{.it_interval = k_interval, .it_value = k_interval};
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
	if(meminfo_fd != -1)
		close(meminfo_fd);
	timer_fd   = -1;
	meminfo_fd = -1;
	memory.reset();
	memory_text_size = 0;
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

string_view get_memory_text() {
	return {memory_text.data(), memory_text_size};
}

}
