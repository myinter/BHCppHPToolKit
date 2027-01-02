// SPDX-License-Identifier: MIT
#define BH_POOL_TEST_ALLOC_FAILURE 1
#include <BHCppHPToolKit/Memory/Bmalloc.hpp>
#include <cstdlib>
#include <new>
#if defined(_WIN32)
#include <malloc.h>
#endif

static thread_local bool counting = false;
static thread_local unsigned calls = 0;
void* operator new(std::size_t n) {
    if (counting) ++calls;
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t n) { return ::operator new(n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void* operator new(std::size_t n, std::align_val_t alignment) {
    if (counting) ++calls;
    const auto a = static_cast<std::size_t>(alignment);
    n = ((n ? n : 1) + a - 1) & ~(a - 1);
#if defined(_WIN32)
    if (void* p = _aligned_malloc(n, a)) return p;
#else
    if (void* p = std::aligned_alloc(a, n)) return p;
#endif
    throw std::bad_alloc();
}
void* operator new[](std::size_t n, std::align_val_t a) { return ::operator new(n, a); }
static void freeAligned(void* p) noexcept {
#if defined(_WIN32)
    _aligned_free(p);
#else
    std::free(p);
#endif
}
void operator delete(void* p, std::align_val_t) noexcept { freeAligned(p); }
void operator delete[](void* p, std::align_val_t) noexcept { freeAligned(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { freeAligned(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { freeAligned(p); }

int main() {
    counting = true;
    if (!bmalloc::initialize()) return 2;
    using Pages = bh_pool::detail::OSPageAllocator;
    Pages::failMappingAtLeast = bmalloc::detail::segmentBytes;
    if (bmalloc::malloc(16)) return 4;
    auto* original = static_cast<unsigned char*>(bmalloc::malloc(16));
    if (!original) return 5;
    original[0] = 42;
    Pages::failMappingAtLeast = 1024 * 1024;
    if (bmalloc::realloc(original, 1024 * 1024) || original[0] != 42) return 6;
    bmalloc::free(original);
    for (std::size_t n = 1; n <= 1024 * 1024; n *= 2) {
        void* p = bmalloc::malloc(n);
        if (!p) return 3;
        bmalloc::free(p);
    }
    bmalloc::collect(0, 0, 0);
    counting = false;
    return calls ? 1 : 0;
}
