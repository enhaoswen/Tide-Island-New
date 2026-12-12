#pragma once

#include <cstddef>
#include <memory_resource>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

/// @brief Memory for one module, kept in pages of its own outside the malloc heap and returned to the
/// system all at once by release(). Pass it to pmr containers, or construct objects in it with emplace.
/// Blocks freed before release() are reused. Maps nothing until the first request. Single-threaded.
///
/// Requests up to k_pool_limit bytes share pooled pages; larger ones map pages of their own, which go
/// back to the system as soon as they are freed.
class PageResource final : public std::pmr::memory_resource {
public:
	static constexpr std::size_t k_pool_limit{4096};

	PageResource() = default;

	PageResource(const PageResource&) = delete;

	PageResource& operator=(const PageResource&) = delete;

	~PageResource() override;

	/// @brief Constructs a T in this resource and returns it; it lives until release(). Containers in T
	/// that take a pmr allocator draw from this resource too.
	template<typename T, typename... Args>
	T& emplace(Args&&... args);

	/// @brief Destroys every emplaced object, newest first, and unmaps every page. Containers using this
	/// resource must be destroyed before.
	void release();

	/// @brief Returns the bytes currently mapped, rounded up to whole pages.
	[[nodiscard]] std::size_t get_mapped_bytes() const { return pages_.mapped_bytes; }

private:
	struct Pages final : std::pmr::memory_resource {
		std::size_t mapped_bytes{};

		void* do_allocate(std::size_t bytes, std::size_t alignment) override;

		void do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override;

		bool do_is_equal(const memory_resource& other) const noexcept override { return this == &other; }
	};

	struct Emplaced {
		void* object{};

		void (*destroy)(void*){};
	};

	void* do_allocate(std::size_t bytes, std::size_t alignment) override;

	void do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override;

	bool do_is_equal(const memory_resource& other) const noexcept override { return this == &other; }

	// Built on first use: the pool maps its bookkeeping as soon as it exists.
	Pages                                                 pages_;
	std::optional<std::pmr::unsynchronized_pool_resource> pool_;
	std::pmr::vector<Emplaced>                            emplaced_{this};
};

template<typename T, typename... Args>
T& PageResource::emplace(Args&&... args) {
	std::pmr::polymorphic_allocator<T> allocator{this};
	T* const                           object{allocator.template new_object<T>(std::forward<Args>(args)...)};
	if constexpr(!std::is_trivially_destructible_v<T>)
		emplaced_.push_back({object, [](void* p) { static_cast<T*>(p)->~T(); }});
	return *object;
}
