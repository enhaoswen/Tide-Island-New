#pragma once

#include <cstddef>
#include <new>
#include <string>
#include <vector>

#include <sys/mman.h>

namespace PageMemory {

/// @brief Maps `bytes` of zeroed memory; returns nullptr on failure.
[[nodiscard]] inline void* map(std::size_t bytes) noexcept {
	void* const p{mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)};
	return p == MAP_FAILED ? nullptr : p;
}

/// @brief Unmaps a block returned by map; `bytes` must be the size it was mapped with.
inline void unmap(void* p, std::size_t bytes) noexcept {
	if(p)
		munmap(p, bytes);
}

// malloc-style functions for C libraries, which free without passing the size: it is kept in a
// header in front of the block.
inline constexpr std::size_t k_header{alignof(std::max_align_t)};

/// @brief malloc replacement backed by map.
[[nodiscard]] inline void* c_malloc(std::size_t bytes) noexcept {
	auto* const base{static_cast<std::byte*>(map(bytes + k_header))};
	if(!base)
		return nullptr;
	*reinterpret_cast<std::size_t*>(base) = bytes + k_header;
	return base + k_header;
}

/// @brief free replacement for blocks from c_malloc or c_realloc.
inline void c_free(void* p) noexcept {
	if(!p)
		return;
	std::byte* const base{static_cast<std::byte*>(p) - k_header};
	unmap(base, *reinterpret_cast<std::size_t*>(base));
}

/// @brief realloc replacement for blocks from c_malloc or c_realloc.
[[nodiscard]] inline void* c_realloc(void* p, std::size_t bytes) noexcept {
	if(!p)
		return c_malloc(bytes);
	std::byte* const base{static_cast<std::byte*>(p) - k_header};
	void* const      moved{mremap(base, *reinterpret_cast<std::size_t*>(base), bytes + k_header, MREMAP_MAYMOVE)};
	if(moved == MAP_FAILED)
		return nullptr;
	*static_cast<std::size_t*>(moved) = bytes + k_header;
	return static_cast<std::byte*>(moved) + k_header;
}

}

/// @brief Standard allocator backed by PageMemory::map.
template<typename T>
struct PageAllocator {
	using value_type = T; // NOLINT(readability-identifier-naming): name required by the allocator interface

	PageAllocator() = default;

	// Implicit on purpose: containers convert between rebound allocators.
	template<typename U>
	PageAllocator(const PageAllocator<U>& /*other*/) noexcept {
	}

	[[nodiscard]] T* allocate(std::size_t n) {
		void* const p{PageMemory::map(n * sizeof(T))};
		if(!p)
			throw std::bad_alloc{};
		return static_cast<T*>(p);
	}

	void deallocate(T* p, std::size_t n) noexcept {
		PageMemory::unmap(p, n * sizeof(T));
	}

	bool operator==(const PageAllocator&) const = default;
};

/// @brief A vector whose storage lives in its own pages.
template<typename T>
using PageVector = std::vector<T, PageAllocator<T> >;

/// @brief A string whose heap storage lives in its own pages; short strings stay inline as usual.
using PageString = std::basic_string<char, std::char_traits<char>, PageAllocator<char> >;

/// @brief Base that makes `new` of the derived type map its own pages. Delete it as the derived type,
/// never through a base pointer.
struct PageAllocated {
	[[nodiscard]] static void* operator new(std::size_t bytes) {
		void* const p{PageMemory::map(bytes)};
		if(!p)
			throw std::bad_alloc{};
		return p;
	}

	static void operator delete(void* p, std::size_t bytes) noexcept {
		PageMemory::unmap(p, bytes);
	}
};
