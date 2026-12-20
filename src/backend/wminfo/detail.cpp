#include "backend/wminfo/detail.hpp"

#include <array>
#include <cerrno>
#include <cstring>
#include <format>
#include <string>

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include "utils/log.hpp"

using namespace std;

namespace WmInfo::Detail {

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
