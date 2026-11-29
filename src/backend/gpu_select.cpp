#include "backend/gpu_select.hpp"

#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include <unistd.h>

#include "utils/log.hpp"

using namespace std;
using GpuSurface::Backend;

namespace {

constexpr const char* k_backend_env{"TIDE_GFX_BACKEND"};

enum class Vendor : uint8_t {
	Unknown,
	Nvidia,
	Amd,
	Intel,
};

string_view backend_name(Backend backend) {
	return backend == Backend::Vulkan ? "vulkan" : "gles";
}

string_view vendor_name(Vendor vendor) {
	switch(vendor) {
		case Vendor::Nvidia:
			return "NVIDIA";
		case Vendor::Amd:
			return "AMD";
		case Vendor::Intel:
			return "Intel";
		case Vendor::Unknown:
			break;
	}
	return "unknown";
}

string read_line(const filesystem::path& path) {
	ifstream stream(path);
	string   line;
	getline(stream, line);
	return line;
}

Vendor vendor_from_pci_id(string_view id) {
	if(id == "0x10de") {
		return Vendor::Nvidia;
	}
	if(id == "0x1002") {
		return Vendor::Amd;
	}
	if(id == "0x8086") {
		return Vendor::Intel;
	}
	return Vendor::Unknown;
}

// The boot VGA device is the one driving the panel on hybrid laptops, so the compositor
// renders there; without one (some desktops, VMs), the lowest-numbered card wins.
Vendor detect_vendor() {
	error_code ec;
	Vendor     fallback{Vendor::Unknown};
	int        fallback_index{-1};
	for(const auto& entry : filesystem::directory_iterator("/sys/class/drm", ec)) {
		const auto name{entry.path().filename().string()};
		if(!name.starts_with("card")) {
			continue;
		}
		int        index{};
		const auto digits{string_view(name).substr(4)};
		const auto [end, error]{from_chars(digits.data(), digits.data() + digits.size(), index)};
		// Skips connectors such as card1-DP-1.
		if(digits.empty() || error != errc{} || end != digits.data() + digits.size()) {
			continue;
		}

		const auto device{entry.path() / "device"};
		const auto vendor{vendor_from_pci_id(read_line(device / "vendor"))};
		if(vendor == Vendor::Unknown) {
			continue;
		}
		if(read_line(device / "boot_vga") == "1") {
			return vendor;
		}
		if(fallback_index < 0 || index < fallback_index) {
			fallback       = vendor;
			fallback_index = index;
		}
	}
	return fallback;
}

optional<Backend> parse_backend(string_view value) {
	if(value == "gles" || value == "gles3") {
		return Backend::Gles;
	}
	if(value == "vulkan" || value == "vk") {
		return Backend::Vulkan;
	}
	if(!value.empty() && value != "auto") {
		Log::logger(Log::LogLevel::Warning,
			R"_({}="{}" is not gles, vulkan or auto; choosing by GPU)_",
			k_backend_env,
			value);
	}
	return nullopt;
}

Backend backend_for(Vendor vendor) {
	// Intel stays on GLES until Vulkan is validated there.
	return vendor == Vendor::Amd ? Backend::Vulkan : Backend::Gles;
}

}

namespace GpuSelect {

void exec_preferred(Backend current, char** argv) {
	const char* const requested{getenv(k_backend_env)};
	auto              wanted{requested ? parse_backend(requested) : nullopt};
	if(!wanted) {
		const auto vendor{detect_vendor()};
		wanted = backend_for(vendor);
		Log::logger(Log::LogLevel::Debug,
			"GPU vendor {}: using the {} backend",
			vendor_name(vendor),
			backend_name(*wanted));
	}
	if(*wanted == current) {
		return;
	}

	error_code ec;
	const auto self{filesystem::read_symlink("/proc/self/exe", ec)};
	if(ec) {
		Log::logger(Log::LogLevel::Warning,
			"Cannot resolve /proc/self/exe ({}); staying on {}",
			ec.message(),
			backend_name(current));
		return;
	}
	const auto target{self.parent_path() / (*wanted == Backend::Vulkan ? TIDE_EXE_VULKAN : TIDE_EXE_GLES)};
	if(access(target.c_str(), X_OK) != 0) {
		Log::logger(Log::LogLevel::Warning,
			R"_({} backend unavailable ("{}" not found); staying on {})_",
			backend_name(*wanted),
			target.string(),
			backend_name(current));
		return;
	}

	// Pin the choice so the new process does not detect again and bounce back.
	const string previous{requested ? requested : ""};
	setenv(k_backend_env, string(backend_name(*wanted)).c_str(), 1);
	// execv discards stdio buffers, which are full-buffered when output is piped.
	static_cast<void>(fflush(nullptr));
	execv(target.c_str(), argv);

	Log::logger(Log::LogLevel::Warning, R"_(execv("{}") failed: {})_", target.string(), strerror(errno));
	if(requested) {
		setenv(k_backend_env, previous.c_str(), 1);
	} else {
		unsetenv(k_backend_env);
	}
}

}
