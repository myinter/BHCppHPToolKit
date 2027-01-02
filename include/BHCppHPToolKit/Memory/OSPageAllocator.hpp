// SPDX-License-Identifier: MIT
#pragma once

#include "../MultiPlatforms/PlatformMemory.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <utility>
#if defined(__unix__) || defined(__APPLE__)
#include <sys/mman.h>
#include <unistd.h>
#endif
#if defined(__linux__)
#include <fcntl.h>
#endif

namespace bh_pool::detail {

// The allocator's own storage must never call the process allocator. Small
// metadata is recycled in size bins; large metadata and segments use OS pages.
class OSPageAllocator {
public:
    struct Mapping {
        void* base = nullptr;
        std::size_t length = 0;
        void* aligned = nullptr;
        void* arena = nullptr;
    };
#ifdef BH_POOL_TEST_ALLOC_FAILURE
    inline static thread_local std::size_t failMappingAtLeast = 0;
#endif

    // Avoid stream/string allocations while bootstrapping the block pool.
    static std::uint32_t numaNodes() noexcept {
        static const auto count = []() noexcept -> std::uint32_t {
#if defined(__linux__) && defined(SYS_mbind)
            const int fd = ::open("/sys/devices/system/node/online", O_RDONLY);
            if (fd < 0) return 1;
            char text[4096];
            const auto n = ::read(fd, text, sizeof(text));
            ::close(fd);
            std::uint32_t highest = 0, value = 0;
            for (std::ptrdiff_t i = 0; i < n; ++i) {
                if (text[i] >= '0' && text[i] <= '9') {
                    value = value * 10 + static_cast<unsigned>(text[i] - '0');
                    highest = std::max(highest, value);
                } else value = 0;
            }
            return highest + 1;
#elif defined(_WIN32)
            ULONG highest = 0;
            return GetNumaHighestNodeNumber(&highest) ? static_cast<std::uint32_t>(highest + 1) : 1u;
#else
            return 1;
#endif
        }();
        return count;
    }
    static std::uint32_t currentNode() noexcept {
        if (numaNodes() <= 1) return 0;
#if defined(__linux__) && defined(SYS_getcpu)
        unsigned node = 0;
        return ::syscall(SYS_getcpu, nullptr, &node, nullptr) == 0 ? node : 0;
#elif defined(_WIN32)
        PROCESSOR_NUMBER cpu{};
        USHORT node = 0;
        GetCurrentProcessorNumberEx(&cpu);
        return GetNumaProcessorNodeEx(&cpu, &node) ? node : 0;
#else
        return 0;
#endif
    }
    static multi_platforms::NumaPolicy defaultNumaPolicy() noexcept {
        return multi_platforms::supports_numa() && numaNodes() > 1
            ? multi_platforms::NumaPolicy::Preferred : multi_platforms::NumaPolicy::Off;
    }

    static Mapping mapAligned(std::size_t bytes, std::size_t alignment,
                              std::uint32_t node = 0,
                              multi_platforms::NumaPolicy policy = multi_platforms::NumaPolicy::Off,
                              unsigned hugeShift = 0) {
#ifdef BH_POOL_TEST_ALLOC_FAILURE
        if (failMappingAtLeast && bytes >= failMappingAtLeast) {
            failMappingAtLeast = 0;
            throw std::bad_alloc();
        }
#endif
        const auto page = multi_platforms::os_page_size();
#if defined(BH_POOL_TEST_FAKE_HUGE)
        const auto granule = page;
#else
        const auto granule = hugeShift ? (std::size_t{1} << hugeShift) : page;
#endif
        alignment = std::max(alignment, granule);
        if (!bytes || !std::has_single_bit(alignment) ||
            bytes > std::numeric_limits<std::size_t>::max() - (granule - 1))
            throw std::bad_alloc();
        bytes = (bytes + granule - 1) & ~(granule - 1);
        const auto extra = alignment > granule ? alignment : 0;
        if (bytes > std::numeric_limits<std::size_t>::max() - extra) throw std::bad_alloc();
        const auto length = bytes + extra;
#if defined(_WIN32)
#if !defined(BH_POOL_TEST_FAKE_HUGE)
        if (hugeShift) throw std::bad_alloc();
#endif
        void* base = VirtualAlloc(nullptr, length, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!base) throw std::bad_alloc();
#elif defined(__unix__) || defined(__APPLE__)
        int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#if defined(__linux__) && defined(MAP_HUGETLB)
#if !defined(BH_POOL_TEST_FAKE_HUGE)
        if (hugeShift) flags |= MAP_HUGETLB | static_cast<int>(hugeShift << 26);
#endif
#else
#if !defined(BH_POOL_TEST_FAKE_HUGE)
        if (hugeShift) throw std::bad_alloc();
#endif
#endif
        void* base = ::mmap(nullptr, length, PROT_READ | PROT_WRITE, flags, -1, 0);
        if (base == MAP_FAILED) throw std::bad_alloc();
#else
        throw std::bad_alloc();
#endif
#if defined(_WIN32) || defined(__unix__) || defined(__APPLE__)
        const auto addr = reinterpret_cast<std::uintptr_t>(base);
        auto* aligned = reinterpret_cast<void*>((addr + alignment - 1) & ~(alignment - 1));
        std::size_t mapped = length;
#if !defined(_WIN32)
        const auto prefix = reinterpret_cast<std::uintptr_t>(aligned) - addr;
        const auto suffix = length - prefix - bytes;
        if (prefix) ::munmap(base, prefix);
        if (suffix) ::munmap(static_cast<unsigned char*>(aligned) + bytes, suffix);
        base = aligned;
        mapped = bytes;
#endif
        if (policy != multi_platforms::NumaPolicy::Off)
            (void)multi_platforms::bind_memory_to_numa(aligned, bytes, node, policy);
        return {base, mapped, aligned};
#endif
    }
    static void unmap(Mapping m) noexcept {
        if (!m.base) return;
        if (m.arena) { releaseHuge(m); return; }
#if defined(_WIN32)
        VirtualFree(m.base, 0, MEM_RELEASE);
#elif defined(__unix__) || defined(__APPLE__)
        ::munmap(m.base, m.length);
#endif
    }
    // HugeTLB pages are scarce. Suballocate aligned segments from retained
    // huge mappings instead of consuming a whole huge page per small segment.
    static Mapping mapSegment(std::size_t span, std::uint32_t node,
                              multi_platforms::NumaPolicy policy, unsigned shift) {
        if (!shift) return mapAligned(span, span, node, policy);
        const auto wanted = static_cast<unsigned>(std::countr_zero(span));
        const auto chunkOrder = std::max(wanted, shift);
        const auto chunkBytes = std::size_t{1} << chunkOrder;
        Guard guard(hugeLock_);
        HugeChunk* chunk = hugeChunks_;
        unsigned order = 0;
        for (; chunk; chunk = chunk->next) {
            if (chunk->shift != shift || chunk->node != node || chunk->policy != policy) continue;
            for (order = wanted; order <= chunk->order && !chunk->free[order]; ++order) {}
            if (order <= chunk->order) break;
        }
        if (!chunk) {
            auto mapping = mapAligned(chunkBytes, chunkBytes, node, policy, shift);
            try { chunk = create<HugeChunk>(); }
            catch (...) { unmap(mapping); throw; }
            chunk->mapping = mapping;
            chunk->shift = shift;
            chunk->node = node;
            chunk->policy = policy;
            chunk->order = chunkOrder;
            chunk->free[chunkOrder] = static_cast<Free*>(mapping.aligned);
            chunk->free[chunkOrder]->next = nullptr;
            chunk->next = hugeChunks_;
            hugeChunks_ = chunk;
            order = chunkOrder;
        }
        auto* block = chunk->free[order];
        chunk->free[order] = block->next;
        while (order > wanted) {
            --order;
            auto* buddy = reinterpret_cast<Free*>(reinterpret_cast<unsigned char*>(block) + (std::size_t{1} << order));
            buddy->next = chunk->free[order];
            chunk->free[order] = buddy;
        }
        return {block, span, block, chunk};
    }
    // The caller must exclude all users of these whole data pages.
    static bool purge(void* data, std::size_t bytes) noexcept {
        if (!bytes) return false;
#if defined(_WIN32)
        return VirtualAlloc(data, bytes, MEM_RESET, PAGE_READWRITE) != nullptr;
#elif defined(__APPLE__) && defined(MADV_FREE_REUSABLE) && defined(MADV_FREE_REUSE)
        return ::madvise(data, bytes, MADV_FREE_REUSABLE) == 0;
#elif defined(MADV_DONTNEED)
        return ::madvise(data, bytes, MADV_DONTNEED) == 0;
#elif defined(MADV_FREE)
        return ::madvise(data, bytes, MADV_FREE) == 0;
#else
        (void)data;
        return false;
#endif
    }

    // Darwin accounts reusable pages separately until the allocator marks
    // them in use again. Other platforms restore backing on demand.
    static void reuse(void* data, std::size_t bytes) noexcept {
#if defined(__APPLE__) && defined(MADV_FREE_REUSABLE) && defined(MADV_FREE_REUSE)
        while (::madvise(data, bytes, MADV_FREE_REUSE) != 0 && errno == EAGAIN) {}
#else
        (void)data;
        (void)bytes;
#endif
    }

    static void* allocate(std::size_t bytes, std::size_t alignment) {
        const auto minimum = std::max({bytes, alignment, sizeof(void*) * 2});
        constexpr auto highest = std::size_t{1} << (std::numeric_limits<std::size_t>::digits - 1);
        if (minimum > highest) throw std::bad_alloc();
        const auto size = std::bit_ceil(minimum);
        if (size <= kMaxBin) {
            auto& bin = bins_[std::countr_zero(size) - kMinShift];
            Guard guard(bin.lock);
            if (!bin.head) {
                auto m = mapAligned(kSlabBytes, kMaxBin);
                auto* start = static_cast<unsigned char*>(m.aligned);
                // Slabs are kept for reuse for the lifetime of the process.
                for (std::size_t off = 0; off + size <= kSlabBytes; off += size) {
                    auto* item = reinterpret_cast<Free*>(start + off);
                    item->next = bin.head;
                    bin.head = item;
                }
            }
            auto* item = bin.head;
            bin.head = item->next;
            return item;
        }
        if (bytes > std::numeric_limits<std::size_t>::max() - alignment - sizeof(Mapping))
            throw std::bad_alloc();
        auto m = mapAligned(bytes + alignment + sizeof(Mapping), alignment);
        const auto start = reinterpret_cast<std::uintptr_t>(m.aligned) + sizeof(Mapping);
        auto* p = reinterpret_cast<void*>((start + alignment - 1) & ~(alignment - 1));
        std::construct_at(reinterpret_cast<Mapping*>(static_cast<unsigned char*>(p) - sizeof(Mapping)), m);
        return p;
    }
    static void deallocate(void* p, std::size_t bytes, std::size_t alignment) noexcept {
        if (!p) return;
        const auto size = std::bit_ceil(std::max({bytes, alignment, sizeof(void*) * 2}));
        if (size <= kMaxBin) {
            auto& bin = bins_[std::countr_zero(size) - kMinShift];
            Guard guard(bin.lock);
            auto* item = static_cast<Free*>(p);
            item->next = bin.head;
            bin.head = item;
        } else {
            auto m = *reinterpret_cast<Mapping*>(static_cast<unsigned char*>(p) - sizeof(Mapping));
            unmap(m);
        }
    }
    template<class T, class... Args> static T* create(Args&&... args) {
        void* p = allocate(sizeof(T), alignof(T));
        try { return ::new (p) T(std::forward<Args>(args)...); }
        catch (...) { deallocate(p, sizeof(T), alignof(T)); throw; }
    }
    template<class T> static void destroy(T* p) noexcept {
        if (p) { p->~T(); deallocate(p, sizeof(T), alignof(T)); }
    }
private:
    static constexpr std::size_t kMinShift = 4, kMaxBin = 4096, kSlabBytes = 65536;
    struct Free { Free* next; };
    struct Bin {
        std::atomic_flag lock = ATOMIC_FLAG_INIT;
        Free* head;
        Bin() noexcept : head(nullptr) {}
    };
    struct Guard {
        std::atomic_flag& lock;
        explicit Guard(std::atomic_flag& l) : lock(l) {
            while (lock.test_and_set(std::memory_order_acquire)) {}
        }
        ~Guard() { lock.clear(std::memory_order_release); }
    };
    struct HugeChunk {
        Mapping mapping;
        std::array<Free*, std::numeric_limits<std::size_t>::digits> free{};
        HugeChunk* next = nullptr;
        std::uint32_t node = 0;
        unsigned shift = 0, order = 0;
        multi_platforms::NumaPolicy policy = multi_platforms::NumaPolicy::Off;
    };
    static void releaseHuge(Mapping m) noexcept {
        auto* chunk = static_cast<HugeChunk*>(m.arena);
        Guard guard(hugeLock_);
        auto* block = static_cast<unsigned char*>(m.aligned);
        auto* base = static_cast<unsigned char*>(chunk->mapping.aligned);
        unsigned order = static_cast<unsigned>(std::countr_zero(m.length));
        while (order < chunk->order) {
            auto* buddy = base + ((block - base) ^ (std::size_t{1} << order));
            auto** link = &chunk->free[order];
            while (*link && reinterpret_cast<unsigned char*>(*link) != buddy) link = &(*link)->next;
            if (!*link) break;
            *link = (*link)->next;
            if (buddy < block) block = buddy;
            ++order;
        }
        auto* item = reinterpret_cast<Free*>(block);
        item->next = chunk->free[order];
        chunk->free[order] = item;
    }
    inline static std::array<Bin, 9> bins_{};
    inline static std::atomic_flag hugeLock_ = ATOMIC_FLAG_INIT;
    inline static HugeChunk* hugeChunks_ = nullptr;
};

template<class T> class MetaPtr {
    T* p_ = nullptr;
public:
    MetaPtr() = default;
    explicit MetaPtr(T* p) noexcept : p_(p) {}
    MetaPtr(MetaPtr&& o) noexcept : p_(std::exchange(o.p_, nullptr)) {}
    MetaPtr& operator=(MetaPtr&& o) noexcept {
        if (this != &o) { OSPageAllocator::destroy(p_); p_ = std::exchange(o.p_, nullptr); }
        return *this;
    }
    ~MetaPtr() { OSPageAllocator::destroy(p_); }
    T* get() const noexcept { return p_; }
    T* operator->() const noexcept { return p_; }
    T& operator*() const noexcept { return *p_; }
    void reset() noexcept { OSPageAllocator::destroy(std::exchange(p_, nullptr)); }
    explicit operator bool() const noexcept { return p_ != nullptr; }
};

template<class T> class MetaArray {
    T* data_ = nullptr;
    std::size_t size_ = 0;
public:
    explicit MetaArray(std::size_t n = 0) : size_(n) {
        if (!n) return;
        if (n > std::numeric_limits<std::size_t>::max() / sizeof(T)) throw std::bad_alloc();
        data_ = static_cast<T*>(OSPageAllocator::allocate(n * sizeof(T), alignof(T)));
        for (std::size_t i = 0; i < n; ++i) std::construct_at(data_ + i);
    }
    MetaArray(const MetaArray&) = delete;
    MetaArray& operator=(const MetaArray&) = delete;
    ~MetaArray() {
        if (!data_) return;
        for (std::size_t i = 0; i < size_; ++i) std::destroy_at(data_ + i);
        OSPageAllocator::deallocate(data_, size_ * sizeof(T), alignof(T));
    }
    T& operator[](std::size_t i) noexcept { return data_[i]; }
    const T& operator[](std::size_t i) const noexcept { return data_[i]; }
    explicit operator bool() const noexcept { return data_ != nullptr; }
};
} // namespace bh_pool::detail
