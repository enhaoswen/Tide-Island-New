#include "gpu/driver_probe.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <string_view>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-client.h>

using namespace std;

namespace {

using Clock = chrono::steady_clock;

// Fills out from query() run in a child with env set to manifest (left alone when empty).
bool probe(const DriverProbe::Options& options, const string& manifest, Clock::time_point deadline, span<byte> out) {
	if(Clock::now() >= deadline)
		return false;
	int descriptors[2]{};
	if(pipe2(descriptors, O_CLOEXEC | O_NONBLOCK) != 0)
		return false;
	const auto child{fork()};
	if(child == 0) {
		close(descriptors[0]);
		// A failing candidate should not pollute the application's own log.
		const auto null_fd{open("/dev/null", O_WRONLY | O_CLOEXEC)};
		if(null_fd >= 0) {
			dup2(null_fd, STDERR_FILENO);
			dup2(null_fd, STDOUT_FILENO);
			close(null_fd);
		}
		if(!manifest.empty() && setenv(options.env, manifest.c_str(), 1) != 0)
			_exit(1);
		// _exit releases the driver without running potentially slow destructors.
		if(!options.query(out))
			_exit(1);
		ssize_t written{};
		do {
			written = write(descriptors[1], out.data(), out.size());
		} while(written < 0 && errno == EINTR);
		_exit(written == static_cast<ssize_t>(out.size()) ? 0 : 1);
	}
	close(descriptors[1]);
	if(child < 0) {
		close(descriptors[0]);
		return false;
	}

	size_t received{};
	while(received < out.size()) {
		const auto remaining{chrono::duration_cast<chrono::milliseconds>(deadline - Clock::now())};
		if(remaining.count() <= 0)
			break;
		pollfd     descriptor{descriptors[0], POLLIN, 0};
		const auto ready{poll(&descriptor, 1, static_cast<int>(remaining.count()))};
		if(ready < 0 && errno == EINTR)
			continue;
		if(ready <= 0)
			break;
		const auto count{read(descriptors[0], out.data() + received, out.size() - received)};
		if(count < 0 && (errno == EINTR || errno == EAGAIN))
			continue;
		if(count <= 0)
			break;
		received += static_cast<size_t>(count);
	}
	close(descriptors[0]);

	int   status{};
	pid_t reaped{};
	do {
		reaped = waitpid(child, &status, WNOHANG);
		if(reaped == 0 && Clock::now() < deadline)
			poll(nullptr, 0, 1);
	} while((reaped == 0 && Clock::now() < deadline) || (reaped < 0 && errno == EINTR));
	if(reaped == 0) {
		kill(child, SIGKILL);
		do {
			reaped = waitpid(child, &status, 0);
		} while(reaped < 0 && errno == EINTR);
		return false;
	}
	return reaped == child && WIFEXITED(status) && WEXITSTATUS(status) == 0 && received == out.size();
}

vector<string> manifests(initializer_list<const char*> directories) {
	vector<string> result{};
	for(const auto* directory : directories) {
		error_code                     error{};
		vector<string>                 files{};
		filesystem::directory_iterator entry(directory, error), end;
		while(!error && entry != end) {
			if(entry->is_regular_file(error) && entry->path().extension() == ".json") {
				// A ':' would split the loader's path list.
				if(auto path{entry->path().string()}; !path.contains(':'))
					files.push_back(std::move(path));
			}
			entry.increment(error);
		}
		ranges::sort(files);
		result.insert(result.end(), files.begin(), files.end());
	}
	return result;
}

}

namespace DriverProbe {

optional<string> select(const Options& options) {
	const auto files{manifests(options.directories)};
	if(files.size() < 2)
		return nullopt;

	const auto   deadline{Clock::now() + options.selection_timeout};
	const auto   next_deadline{[&] { return min(deadline, Clock::now() + options.probe_timeout); }};
	vector<byte> original(options.result_size);
	vector<byte> candidate(options.result_size);
	if(!probe(options, {}, next_deadline(), original))
		return nullopt;
	for(const auto& file : files) {
		if(probe(options, file, next_deadline(), candidate) && candidate == original)
			return file;
		if(Clock::now() >= deadline)
			break;
	}
	return nullopt;
}

wl_compositor* bind_compositor(wl_display* display) {
	auto* const registry{wl_display_get_registry(display)};
	if(!registry)
		return nullptr;
	wl_compositor*                 compositor{};
	constexpr wl_registry_listener k_listener{
		.global =
			[](void* data, wl_registry* r, uint32_t name, const char* interface, uint32_t version) {
				auto& out{*static_cast<wl_compositor**>(data)};
				if(!out && string_view(interface) == wl_compositor_interface.name)
					out = static_cast<wl_compositor*>(
						wl_registry_bind(r, name, &wl_compositor_interface, min(version, 1U)));
			},
		.global_remove = [](void*, wl_registry*, uint32_t) {},
	};
	if(wl_registry_add_listener(registry, &k_listener, &compositor) < 0 || wl_display_roundtrip(display) < 0)
		return nullptr;
	return compositor;
}

}
