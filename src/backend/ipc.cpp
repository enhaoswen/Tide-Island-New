#include "backend/ipc.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>

#include <unistd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>

#include "utils/log.hpp"

using namespace std;

namespace Ipc {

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
	constexpr timeval k_timeout{.tv_sec = 1, .tv_usec = 0};
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &k_timeout, sizeof(k_timeout));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &k_timeout, sizeof(k_timeout));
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

bool read_exact(int fd, char* out, size_t size, string_view tag) {
	for(size_t got{}; got < size;) {
		const ssize_t n{read(fd, out + got, size - got)};
		if(n == -1 && errno == EINTR)
			continue;
		if(n <= 0) {
			Log::logger(Log::LogLevel::Warning,
				"{}: read failed: {}",
				tag,
				n == 0 ? "connection closed" : strerror(errno));
			return false;
		}
		got += static_cast<size_t>(n);
	}
	return true;
}

}

namespace Ipc::I3 {

string frame(uint32_t type, string_view payload) {
	string     out(k_header_size + payload.size(), '\0');
	const auto length{static_cast<uint32_t>(payload.size())};
	ranges::copy(k_magic, out.begin());
	memcpy(out.data() + k_magic.size(), &length, sizeof(length));
	memcpy(out.data() + k_magic.size() + sizeof(length), &type, sizeof(type));
	ranges::copy(payload, out.begin() + static_cast<ptrdiff_t>(k_header_size));
	return out;
}

optional<Header> parse_header(string_view bytes, string_view tag) {
	if(bytes.size() < k_header_size || !bytes.starts_with(k_magic)) {
		Log::logger(Log::LogLevel::Warning, "{}: bad message header", tag);
		return nullopt;
	}
	Header header{};
	memcpy(&header.length, bytes.data() + k_magic.size(), sizeof(header.length));
	memcpy(&header.type, bytes.data() + k_magic.size() + sizeof(header.length), sizeof(header.type));
	if(header.length > k_max_message) {
		Log::logger(Log::LogLevel::Warning, "{}: message of {} bytes is too long", tag, header.length);
		return nullopt;
	}
	return header;
}

optional<string> request(int fd, uint32_t type, string_view payload, string_view tag) {
	array<char, k_header_size> bytes{};
	if(!send_all(fd, frame(type, payload), tag) || !read_exact(fd, bytes.data(), bytes.size(), tag))
		return nullopt;
	const auto header{parse_header({bytes.data(), bytes.size()}, tag)};
	if(!header)
		return nullopt;
	string reply(header->length, '\0');
	if(!read_exact(fd, reply.data(), reply.size(), tag))
		return nullopt;
	return reply;
}

}
