#include "utils/page_resource.hpp"

#include <cassert>
#include <ranges>

#include <sys/mman.h>
#include <unistd.h>

#include "utils/log.hpp"

using namespace std;

namespace {

size_t page_size() {
	static const size_t k_page{static_cast<size_t>(sysconf(_SC_PAGESIZE))};
	return k_page;
}

size_t round_to_pages(size_t bytes) {
	const size_t page{page_size()};
	return (bytes + page - 1) / page * page;
}

}

PageResource::~PageResource() {
	release();
}

void PageResource::release() {
	for(const Emplaced& e : views::reverse(emplaced_))
		e.destroy(e.object);
	// Same resource on both sides, so the swap is valid; the old buffer goes back to the pool before it is released.
	pmr::vector<Emplaced>{this}.swap(emplaced_);
	pool_.reset();
}

void* PageResource::do_allocate(size_t bytes, size_t alignment) {
	if(!pool_)
		pool_.emplace(pmr::pool_options{.max_blocks_per_chunk = 0, .largest_required_pool_block = k_pool_limit}, &pages_);
	return pool_->allocate(bytes, alignment);
}

void PageResource::do_deallocate(void* p, size_t bytes, size_t alignment) {
	assert(pool_); // anything freed was allocated, which built the pool
	pool_->deallocate(p, bytes, alignment);
}

void* PageResource::Pages::do_allocate(size_t bytes, size_t alignment) {
	if(alignment > page_size())
		Log::fatal("PageResource: alignment {} exceeds the page size", alignment);
	void* const p{mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)};
	if(p == MAP_FAILED)
		Log::fatal("PageResource: mapping {} bytes failed", bytes);
	mapped_bytes += round_to_pages(bytes);
	return p;
}

void PageResource::Pages::do_deallocate(void* p, size_t bytes, size_t /*alignment*/) {
	munmap(p, bytes);
	mapped_bytes -= round_to_pages(bytes);
}
