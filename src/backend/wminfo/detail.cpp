#include "backend/wminfo/detail.hpp"

#include <array>
#include <cerrno>
#include <cstring>
#include <format>
#include <string>

#include <fcntl.h>
#include <malloc.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include "utils/log.hpp"

using namespace std;

namespace WmInfo::Detail {

namespace {

constexpr timeval k_ipc_timeout{.tv_sec = 1, .tv_usec = 0};

}

void trim_heap() {
#ifdef __GLIBC__
	malloc_trim(0);
#endif
}

Update commit(Monitors& monitors,
	Workspaces&         workspaces,
	int32_t&            active,
	Monitors&&          new_monitors,
	const Workspaces&   new_workspaces,
	int32_t             new_active) {
	const auto focus{[](const Monitor& m) { return pair{m.active_workspace, m.is_focused}; }};
	Update     changed{};
	if(new_monitors != monitors || new_workspaces != workspaces)
		changed = Update::Workspaces;
	if(!ranges::equal(new_monitors, monitors, {}, focus, focus) || new_active != active)
		changed = changed | Update::Active;
	monitors   = std::move(new_monitors);
	workspaces = new_workspaces;
	active     = new_active;
	return changed;
}

int connect_unix(string_view path, string_view tag) {
	sockaddr_un addr{.sun_family = AF_UNIX, .sun_path = {}};
	if(path.size() >= sizeof(addr.sun_path)) {
		Log::logger(Log::LogLevel::Warning, R"_({}: socket path too long, path="{}")_", tag, path);
		return -1;
	}
	ranges::copy(path, addr.sun_path);

	const int fd{socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)};
	if(fd == -1) {
		Log::logger(Log::LogLevel::Warning, "{}: socket failed: {}", tag, strerror(errno));
		return -1;
	}
	if(connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == -1) {
		Log::logger(Log::LogLevel::Warning, R"_({}: connect failed: {}, path="{}")_", tag, strerror(errno), path);
		close(fd);
		return -1;
	}
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &k_ipc_timeout, sizeof(k_ipc_timeout));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &k_ipc_timeout, sizeof(k_ipc_timeout));
	return fd;
}

bool send_all(int fd, string_view data, string_view tag) {
	for(size_t sent{}; sent < data.size();) {
		const ssize_t n{send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL)};
		if(n == -1 && errno == EINTR)
			continue;
		if(n <= 0) {
			Log::logger(Log::LogLevel::Warning, "{}: send failed: {}", tag, strerror(errno));
			return false;
		}
		sent += static_cast<size_t>(n);
	}
	return true;
}

bool set_nonblocking(int fd, string_view tag) {
	if(const int flags{fcntl(fd, F_GETFL)}; flags != -1 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) != -1)
		return true;
	Log::logger(Log::LogLevel::Error, "{}: cannot make the socket non-blocking: {}", tag, strerror(errno));
	return false;
}

bool read_available(int fd, pmr::string& out, string_view tag) {
	array<char, 4096> buf{};
	while(true) {
		const ssize_t n{read(fd, buf.data(), buf.size())};
		if(n > 0) {
			out.append(buf.data(), static_cast<size_t>(n));
			continue;
		}
		if(n == -1 && errno == EINTR)
			continue;
		if(n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK))
			return true;
		Log::logger(Log::LogLevel::Warning,
			"{}: event socket closed{}",
			tag,
			n == 0 ? string{} : format(": {}", strerror(errno)));
		return false;
	}
}

}
