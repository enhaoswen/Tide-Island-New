#include <array>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

#include <dirent.h>
#include <fcntl.h>
#include <linux/netlink.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include "backend/sysinfo/source.hpp"
#include "utils/log.hpp"

using namespace std;

namespace {

constexpr string_view k_root{"/sys/class/power_supply/"};

// Many battery drivers send no uevent as capacity drops, so sysfs is re-read periodically.
constexpr timespec k_poll_interval{.tv_sec = 30, .tv_nsec = 0};

int                      uevent_fd{-1};
int                      poll_fd{-1};
optional<SysInfo::Power> current{};
#ifdef TIDE_HAS_UPOWER
bool is_upower{};
#endif

string_view read_attr(const string& dir, const char* attr, array<char, 32>& buf) {
	const int fd{open((dir + attr).c_str(), O_RDONLY | O_CLOEXEC)};
	if(fd == -1)
		return {};
	const ssize_t n{read(fd, buf.data(), buf.size())};
	close(fd);
	string_view v{buf.data(), n > 0 ? static_cast<size_t>(n) : 0};
	while(!v.empty() && (v.back() == '\n' || v.back() == ' '))
		v.remove_suffix(1);
	return v;
}

SysInfo::Charge parse_status(string_view s) {
	using enum SysInfo::Charge;
	if(s == "Charging")
		return Charging;
	if(s == "Discharging")
		return Discharging;
	if(s == "Not charging")
		return NotCharging;
	if(s == "Full")
		return Full;
	return Unknown;
}

optional<SysInfo::Power> scan() {
	DIR* d{opendir(k_root.data())};

	if(!d)
		return nullopt;

	optional<SysInfo::Power> out{};
	int                      batteries{};
	int                      capacity_sum{};
	bool                     has_any_charging{}, is_all_full{true};
	array<char, 32>          buf{};

	while(const dirent* e{readdir(d)}) {
		if(e->d_name[0] == '.')
			continue;
		const string dir{string{k_root} + e->d_name + "/"};
		const string type{read_attr(dir, "type", buf)};
		if(!out)
			out.emplace();

		if(type == "Mains" || type == "USB") {
			out->is_plugged_ |= read_attr(dir, "online", buf) == "1";
			continue;
		}
		// scope=Device: mice, headsets, ... not the machine's own battery.
		if(type != "Battery" || read_attr(dir, "scope", buf) == "Device")
			continue;

		int        cap{};
		const auto v{read_attr(dir, "capacity", buf)};
		if(from_chars(v.data(), v.data() + v.size(), cap).ec != errc{})
			continue;
		const auto status{parse_status(read_attr(dir, "status", buf))};
		++batteries;
		capacity_sum += cap;
		has_any_charging |= status == SysInfo::Charge::Charging;
		is_all_full &= status == SysInfo::Charge::Full;
		if(batteries == 1)
			out->status_ = status;
	}
	closedir(d);

	if(out && batteries) {
		out->battery_ = capacity_sum / batteries;
		if(has_any_charging)
			out->status_ = SysInfo::Charge::Charging;
		else if(is_all_full)
			out->status_ = SysInfo::Charge::Full;
	}
	return out;
}

bool refresh() {
	auto next{scan()};
	if(current == next)
		return false;
	current = next;
	return true;
}

bool is_power_supply(string_view msg) {
	// "action@devpath\0KEY=value\0KEY=value\0..."
	for(size_t pos{0}; pos < msg.size();) {
		const size_t end{msg.find('\0', pos)};
		if(msg.substr(pos, end - pos) == "SUBSYSTEM=power_supply")
			return true;
		if(end == string_view::npos)
			break;
		pos = end + 1;
	}
	return false;
}

void close_fd(int& fd) {
	if(fd == -1)
		return;
	SysInfo::Detail::unwatch(fd);
	close(fd);
	fd = -1;
}

void start_uevent() {
	uevent_fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
	if(uevent_fd == -1)
		return;
	// Group 1 = raw kernel uevents; no udevd involved, readable without privileges.
	const sockaddr_nl addr{.nl_family = AF_NETLINK, .nl_pad = 0, .nl_pid = 0, .nl_groups = 1};
	if(bind(uevent_fd, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) == -1 ||
		!SysInfo::Detail::watch(uevent_fd, SysInfo::Detail::Tag::Power, EPOLLIN)) {
		Log::logger(Log::LogLevel::Warning, "SysInfo: uevent socket failed: {}", strerror(errno));
		close_fd(uevent_fd);
	}
}

void start_poll() {
	poll_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
	const itimerspec spec{.it_interval = k_poll_interval, .it_value = k_poll_interval};
	if(poll_fd == -1 || timerfd_settime(poll_fd, 0, &spec, nullptr) == -1 ||
		!SysInfo::Detail::watch(poll_fd, SysInfo::Detail::Tag::PowerPoll, EPOLLIN)) {
		Log::logger(Log::LogLevel::Warning, "SysInfo: power poll timer failed: {}", strerror(errno));
		close_fd(poll_fd);
	}
}

void start_sysfs() {
	refresh();
	start_uevent();
	start_poll();
}

bool drain_uevents() {
	array<char, 8192> buf{};
	bool              has_relevant{};
	for(;;) {
		sockaddr_nl src{};
		iovec       iov{.iov_base = buf.data(), .iov_len = buf.size()};
		msghdr      msg{};
		msg.msg_name    = &src;
		msg.msg_namelen = sizeof src;
		msg.msg_iov     = &iov;
		msg.msg_iovlen  = 1;

		const ssize_t n{recvmsg(uevent_fd, &msg, 0)};
		if(n == -1 && errno == EINTR)
			continue;
		if(n == -1 && errno == ENOBUFS) {
			has_relevant = true;
			continue;
		}
		if(n <= 0)
			break;
		if(src.nl_pid != 0)
			continue;
		has_relevant |= is_power_supply({buf.data(), static_cast<size_t>(n)});
	}
	return has_relevant && refresh();
}

}

namespace SysInfo::Supply {

void init() {
#ifdef TIDE_HAS_UPOWER
	is_upower = Upower::init();
	if(is_upower)
		return;

	Log::frame_logger(Log::LogLevel::Warning,
		"UPower is not available; battery status falls back to polling sysfs every 30s.",
		"The battery percentage may lag behind the system's own indicator.",
		"",
		"To fix it, install the upower package and start its service:",
		"sudo systemctl enable --now upower");
#endif
	start_sysfs();
}

void shutdown() {
#ifdef TIDE_HAS_UPOWER
	Upower::shutdown();
	is_upower = false;
#endif
	close_fd(uevent_fd);
	close_fd(poll_fd);
	current.reset();
}

bool dispatch() {
#ifdef TIDE_HAS_UPOWER
	if(is_upower) {
		const bool has_changed{Upower::dispatch()};
		if(Upower::is_active())
			return has_changed;
		Log::logger(Log::LogLevel::Warning, "SysInfo: lost UPower connection, polling sysfs instead");
		is_upower = false;
		start_sysfs();
		return true;
	}
#endif
	return drain_uevents();
}

bool poll() {
	uint64_t expirations{};
	if(read(poll_fd, &expirations, sizeof expirations) != sizeof expirations)
		return false;
	return refresh();
}

optional<SysInfo::Power> get_power() {
#ifdef TIDE_HAS_UPOWER
	if(is_upower)
		return Upower::get_power();
#endif
	return current;
}

}
