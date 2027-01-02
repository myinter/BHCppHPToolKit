// SPDX-License-Identifier: MIT
#define BH_POOL_TEST_FAKE_HUGE 1
#include <BHCppHPToolKit/Memory/BlockMemPool.hpp>
#include <array>
#include <cstdlib>
#include <new>
#if defined(_WIN32)
#include <malloc.h>
#endif

static thread_local bool counting = false;
static thread_local std::size_t calls = 0;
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
void* operator new(std::size_t n, std::align_val_t a) {
    if (counting) ++calls;
    const auto alignment = static_cast<std::size_t>(a);
    n = ((n ? n : 1) + alignment - 1) & ~(alignment - 1);
#if defined(_WIN32)
    if (void* p = _aligned_malloc(n, alignment)) return p;
#else
    if (void* p = std::aligned_alloc(alignment, n)) return p;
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
    using Pages = bh_pool::detail::OSPageAllocator;
    constexpr auto off = multi_platforms::NumaPolicy::Off;
    std::array<Pages::Mapping, 32> parts;
    for (auto& part : parts) {
        part = Pages::mapSegment(65536, 0, off, 21);
        if (reinterpret_cast<std::uintptr_t>(part.aligned) % 65536) return 2;
    }
    for (std::size_t i = 0; i < parts.size(); i += 2) Pages::unmap(parts[i]);
    for (std::size_t i = 1; i < parts.size(); i += 2) Pages::unmap(parts[i]);
    auto whole = Pages::mapSegment(1u << 21, 0, off, 21);
    if (whole.arena != parts[0].arena) return 3;
    Pages::unmap(whole);
    auto& pool = BlockMemPool::global();
    {
        std::array<BlockMemPool::ByteBlock, 80> blocks;
        for (std::size_t i = 0; i < blocks.size(); ++i) blocks[i] = pool.allocate(16 + 37 * i);
        for (auto& block : blocks) block = {};
        std::array<void*, 80> raw{};
        for (std::size_t i = 0; i < raw.size(); ++i) raw[i] = pool.allocateRaw(16 + 37 * i);
        for (auto* pointer : raw) pool.deallocateRaw(pointer);
    }
    BlockMemPool::flushCurrentPoolCache();
    PoolReclaimPolicy policy;
    policy.keepIdleSegments = 0;
    policy.idleCooldownMs = 0;
    policy.maxReclaimPerCall = 0;
    (void)pool.reclaim(poolNowMs(), policy);
    counting = false;
    return calls ? 1 : 0;
}
