#pragma once

#ifdef __GLIBC__
#include <malloc.h>
#endif

namespace Utils {

/// @brief Frees a container's storage; assigning {} keeps the capacity.
template<typename C>
void release(C& c) {
	C{c.get_allocator()}.swap(c);
}

/// @brief Returns freed heap pages to the system, where the C library supports it.
inline void trim_heap() {
#ifdef __GLIBC__
	malloc_trim(0);
#endif
}

}
