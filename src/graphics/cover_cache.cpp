#include "graphics/cover_cache.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <system_error>

#include <sys/stat.h>

#include "utils/log.hpp"

using namespace std;

namespace {

constexpr uint32_t k_version{1};

// The start of a cache file; the path and the RGBA pixels follow.
struct Header {
	uint32_t version{k_version};
	uint32_t path_size{};
	int64_t  image_size{};
	int64_t  modified_s{};
	int64_t  modified_ns{};
	int32_t  width{};
	int32_t  height{};

	bool operator==(const Header&) const = default;
};

static_assert(has_unique_object_representations_v<Header>);

// Describes the image as it is now, without the size of its cover.
optional<Header> describe(const string& path) {
	struct stat status{};
	if(stat(path.c_str(), &status) == -1)
		return nullopt;
	return Header{
		.path_size   = static_cast<uint32_t>(path.size()),
		.image_size  = status.st_size,
		.modified_s  = status.st_mtim.tv_sec,
		.modified_ns = status.st_mtim.tv_nsec,
	};
}

filesystem::path get_file(int width, int height) {
	filesystem::path directory{};
	if(const char* const cache{getenv("XDG_CACHE_HOME")}; cache && *cache == '/')
		directory = cache;
	else if(const char* const home{getenv("HOME")}; home && *home == '/')
		directory = filesystem::path{home} / ".cache";
	else
		return {};
	return directory / "tide-island-new" / format("cover-{}x{}", width, height);
}

void store(const Header& image, const string& path, const Image::Pixels& pixels, const filesystem::path& file) {
	Header header{image};
	header.width  = pixels.width_;
	header.height = pixels.height_;

	error_code error{};
	filesystem::create_directories(file.parent_path(), error);
	// Renamed when complete, so that a reader never sees half a file.
	filesystem::path unfinished{file};
	unfinished += ".tmp";
	ofstream out{unfinished, ios::binary | ios::trunc};
	out.write(reinterpret_cast<const char*>(&header), sizeof(header));
	out.write(path.data(), static_cast<streamsize>(path.size()));
	out.write(reinterpret_cast<const char*>(pixels.data_.data()), static_cast<streamsize>(pixels.data_.size()));
	out.close();
	if(out)
		filesystem::rename(unfinished, file, error);
	if(!out || error) {
		Log::logger(Log::LogLevel::Warning, R"_(Cannot cache an image at "{}")_", file.string());
		filesystem::remove(unfinished, error);
	}
}

}

namespace CoverCache {

optional<Image::Pixels> find(const string& path, int width, int height) {
	const auto image{describe(path)};
	const auto file{get_file(width, height)};
	if(!image || file.empty())
		return nullopt;

	ifstream in{file, ios::binary};
	Header   header{};
	if(!in.read(reinterpret_cast<char*>(&header), sizeof(header)))
		return nullopt;
	Header expected{*image};
	expected.width  = header.width;
	expected.height = header.height;
	// A small image keeps its own resolution, but no cover is larger than asked for.
	if(header != expected || header.width <= 0 || header.height <= 0 || header.width > width || header.height > height)
		return nullopt;

	string cached_path(path.size(), '\0');
	if(!in.read(cached_path.data(), static_cast<streamsize>(cached_path.size())) || cached_path != path)
		return nullopt;
	Image::Pixels pixels{header.width,
		header.height,
		Texture::Format::RGBA8,
		PageVector<uint8_t>(static_cast<size_t>(header.width) * static_cast<size_t>(header.height) * 4)};
	if(!in.read(reinterpret_cast<char*>(pixels.data_.data()), static_cast<streamsize>(pixels.data_.size())))
		return nullopt;
	return pixels;
}

optional<Image::Pixels> load(const string& path, int width, int height) {
	const auto image{describe(path)}; // before decoding: a change meanwhile makes the entry stale, not wrong
	auto       pixels{Image::load_cover(path.c_str(), width, height)};
	const auto file{get_file(width, height)};
	if(image && pixels && !file.empty())
		store(*image, path, *pixels, file);
	return pixels;
}

}
