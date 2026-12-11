#pragma once

#include <cstddef>
#include <new>
#include <vector>

#include <sys/mman.h>

/// @brief Allocator that maps every block as its own anonymous pages, outside the malloc heap.
/// Freeing unmaps the pages, so they return to the system at once instead of staying pinned by
/// small heap objects around them. Meant for large, short-lived buffers; each block costs whole pages.
template<typename T>
struct PageAllocator {
	using value_type = T; // NOLINT(readability-identifier-naming): name required by the allocator interface

	PageAllocator() = default;

	// Implicit on purpose: containers convert between rebound allocators.
	template<typename U>
	PageAllocator(const PageAllocator<U>& /*other*/) noexcept {
	}

	[[nodiscard]] T* allocate(std::size_t n) {
		void* const p{mmap(nullptr, n * sizeof(T), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)};
		if(p == MAP_FAILED)
			throw std::bad_alloc{};
		return static_cast<T*>(p);
	}

	void deallocate(T* p, std::size_t n) noexcept {
		munmap(p, n * sizeof(T));
	}

	bool operator==(const PageAllocator&) const = default;
};

/// @brief A vector whose storage lives in its own pages; see PageAllocator.
template<typename T>
using PageVector = std::vector<T, PageAllocator<T> >;
