// SPDX-License-Identifier: MIT
// Copyright (c) 2025 Bighiung
/*
 * SegmentedObjectPool.hpp
 *
 * SegmentedObjectPool 对象池模板 / Segmented Object Pool Template
 *
 * Fixed Aligned Segment + Thread-Exclusive Active Segment architecture:
 * 1. Zero per-object header overhead (no kOwnerPrefix, 100% contiguous slots).
 * 2. O(1) segment lookup via bitmask (addr & ~(kSegSpan - 1)), no sortedSegments or binary search.
 * 3. Thread-exclusive active segment in TLS (no 64-slot cap, no lock/atomic on local fast path).
 * 4. Lock-free intrusive remoteFree stack for cross-thread releases (no capacity cap).
 * 5. Thread-exit abandonment hands whole segments to L3/NUMA domain pools for O(1) adoption.
 * 6. Backed by OSPageAllocator (zero operator new/delete bootstrap, HugeTLB suballocation,
 *    two-level purge -> unmap reclamation).
 */

#pragma once
#include "../Foundations/MathBits.hpp"
#include "OSPageAllocator.hpp"
#include "PoolReclaim.hpp"
#include "PoolThreadContext.hpp"
#include "../MultiPlatforms/PlatformMemory.hpp"
#include "../MultiThreadAndMutex/BHLocks.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <typeinfo>
#include <utility>
#include <vector>

// Forward declaration to avoid pulling BlockMemPool.hpp into SegmentedObjectPool.hpp.
template <typename T>
class PooledVector;

enum class SegmentedObjectPoolHugePageSize : int {
    MiB2 = 21,
    GiB1 = 30
};

enum class SegmentedObjectPoolScope : std::uint8_t {
    Global = 0,
    ThreadLocal = 1
};

struct SegmentedObjectPoolConfig {
    bool useHugePages = false;
    SegmentedObjectPoolHugePageSize hugePageSize = SegmentedObjectPoolHugePageSize::MiB2;
    SegmentedObjectPoolScope scope = SegmentedObjectPoolScope::Global;
    std::size_t minPagesPerSegment = 0;
    double growth = 1.0;
    std::size_t shardCount = 0;
    multi_platforms::NumaPolicy numaPolicy = multi_platforms::default_numa_policy();
};

// Specialize per type T to customize huge-page allocation and default pool scope at compile time.
template <class T>
struct SegmentedObjectPoolTraits {
    static constexpr bool use_huge_pages = false;
    static constexpr SegmentedObjectPoolHugePageSize huge_page_size = SegmentedObjectPoolHugePageSize::MiB2;
    static constexpr SegmentedObjectPoolScope default_scope = SegmentedObjectPoolScope::Global;
    static constexpr std::size_t min_pages_per_segment = 0;
    static constexpr double growth_factor = 1.0;
    static constexpr std::size_t shard_count = 0;  // 0 -> follow global default shard count
};

namespace segmented_pool_detail {

// C++17 compatible traits detection.
template <class T, class = void>
struct HasShardCount : std::false_type {};
template <class T>
struct HasShardCount<T, std::void_t<decltype(T::shard_count)>> : std::true_type {};

template <class T, class = void>
struct HasNumaPolicy : std::false_type {};
template <class T>
struct HasNumaPolicy<T, std::void_t<decltype(T::numa_policy)>> : std::true_type {};

inline constexpr std::size_t kDefaultShards = 8;
inline constexpr std::size_t kMaxShards = 64;

inline std::size_t osPageSize() noexcept {
    static const std::size_t pageSize = multi_platforms::os_page_size();
    return pageSize;
}

inline std::size_t normalizeShardCount(std::size_t count) noexcept {
    if (count <= 1) return 1;
    if (count >= kMaxShards) return kMaxShards;
    return bhcpp_bits::bit_ceil(count);
}

inline std::size_t recommendedShardCount(std::size_t threadCount = 0) noexcept {
    if (threadCount == 0) {
        const auto hw = std::thread::hardware_concurrency();
        threadCount = hw > 0 ? static_cast<std::size_t>(hw) : kDefaultShards;
    }
    return normalizeShardCount(threadCount);
}

inline std::atomic<std::size_t>& globalDefaultShardMask() noexcept {
    static std::atomic<std::size_t> mask{
        std::max(kDefaultShards, recommendedShardCount()) - 1
    };
    return mask;
}

inline std::atomic<std::uint8_t>& globalDefaultNumaPolicy() noexcept {
    static std::atomic<std::uint8_t> policy{
        static_cast<std::uint8_t>(bh_pool::detail::OSPageAllocator::defaultNumaPolicy())
    };
    return policy;
}

inline std::uint64_t nextThreadOwnerId() noexcept {
    static std::atomic<std::uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}

inline std::uint64_t currentThreadOwnerId() noexcept {
    thread_local const std::uint64_t id = nextThreadOwnerId();
    return id;
}

inline constexpr bool hasHugeTLB() noexcept {
#if defined(__linux__) && defined(MAP_HUGETLB)
    return true;
#else
    return false;
#endif
}

} // namespace segmented_pool_detail

inline void configureSegmentedObjectPoolGlobalNumaPolicy(
    multi_platforms::NumaPolicy policy) noexcept {
    const auto effective = multi_platforms::supports_numa()
        ? policy
        : multi_platforms::NumaPolicy::Off;
    segmented_pool_detail::globalDefaultNumaPolicy().store(
        static_cast<std::uint8_t>(effective), std::memory_order_release);
}

inline multi_platforms::NumaPolicy segmentedObjectPoolGlobalNumaPolicy() noexcept {
    return static_cast<multi_platforms::NumaPolicy>(
        segmented_pool_detail::globalDefaultNumaPolicy().load(std::memory_order_relaxed));
}

inline std::size_t configureSegmentedObjectPoolGlobalShards(std::size_t threadCount) noexcept {
    const std::size_t normalized = threadCount == 0
        ? segmented_pool_detail::recommendedShardCount()
        : segmented_pool_detail::normalizeShardCount(threadCount);
    segmented_pool_detail::globalDefaultShardMask().store(
        normalized - 1, std::memory_order_release);
    return normalized;
}

inline std::size_t segmentedObjectPoolGlobalShardCount() noexcept {
    return segmented_pool_detail::globalDefaultShardMask().load(std::memory_order_relaxed) + 1;
}

// ----------------------------
// SegmentedObjectPool 定义 / Definition
// ----------------------------
template <class T>
class SegmentedObjectPool {
#ifdef BH_POOL_TEST_ACCESS
    friend struct PoolLocalityTestAccess;
#endif
    static_assert(!std::is_abstract<T>::value, "T must be a complete, non-abstract type");

    using SpinLock = CompactSmartLock;
    struct LockGuard {
        SpinLock& lock;
        explicit LockGuard(SpinLock& l) : lock(l) { lock.lock(); }
        LockGuard(SpinLock& l, SmartLock::AdoptLock) noexcept : lock(l) {}
        ~LockGuard() { lock.unlock(); }
        LockGuard(const LockGuard&) = delete;
        LockGuard& operator=(const LockGuard&) = delete;
    };

    static constexpr std::size_t kSlotAlign =
        alignof(T) > alignof(void*) ? alignof(T) : alignof(void*);
    static constexpr std::size_t kSlotSize =
        ((sizeof(T) > sizeof(void*) ? sizeof(T) : sizeof(void*)) + alignof(T) - 1) &
        ~(alignof(T) - 1);
    static constexpr std::size_t kMinSegSpan = 65536;  // 64 KiB
    static constexpr std::size_t kMinSlotsPerSeg =
        kSlotSize <= 4096 ? 64 : (kSlotSize <= 65536 ? 8 : 1);
    static constexpr std::size_t kHeaderReserve =
        (256 + kSlotAlign - 1) & ~(kSlotAlign - 1);
    static constexpr std::size_t kSegSpan =
        bhcpp_bits::bit_ceil(
            (kHeaderReserve + kMinSlotsPerSeg * kSlotSize) > kMinSegSpan
                ? (kHeaderReserve + kMinSlotsPerSeg * kSlotSize)
                : kMinSegSpan);
    static constexpr std::uintptr_t kSegMask = ~(static_cast<std::uintptr_t>(kSegSpan) - 1);
    static constexpr std::size_t kDataOffset = kHeaderReserve;
    static constexpr std::uint32_t kSegCapacity =
        static_cast<std::uint32_t>((kSegSpan - kDataOffset) / kSlotSize);

    // Unique thread owner IDs start at 1. Zero is reserved for an uninitialized
    // thread's zero-init TLS slot so it can never match any segment's owner.
    static constexpr std::uint64_t kAbandonedOwner = ~std::uint64_t{0};

    // Fixed-size segment placed at offset 0 of a kSegSpan-aligned OS mapping.
    // Three cache lines separate owner-local hot fields, cross-thread remote
    // free stack, and read-mostly ownership/mapping metadata.
    struct Segment {
        static constexpr std::uint8_t kStateActive = 0;
        static constexpr std::uint8_t kStatePartial = 1;
        static constexpr std::uint8_t kStateFull = 2;
        static constexpr std::uint8_t kStateAbandoned = 3;
        static constexpr std::uint8_t kStateEmpty = 4;
        static constexpr std::uint8_t kStateLocal = 5;

        // Cache line 0: Owner-thread hot fields (no false sharing with remote frees).
        void* localFree = nullptr;
        unsigned char* bump = nullptr;
        unsigned char* end = nullptr;
        std::atomic<std::uint32_t> used{0};
        std::uint32_t capacity = 0;
        std::uint8_t state = kStateEmpty;
        Segment* listPrev = nullptr;
        Segment* listNext = nullptr;

        // Cache line 1: Cross-thread remote free stack (only touched by remote frees / harvest).
        alignas(64) std::atomic<void*> remoteFree{nullptr};
        std::atomic<std::uint32_t> remoteCount{0};
        std::atomic<unsigned char> purged{0};  // 0 = active, 1 = purged, 2 = restoring
        void* remotePending = nullptr;  // owner-only detached remainder

        // Cache line 2: Read-mostly ownership and mapping metadata.
        alignas(64) std::atomic<std::uint64_t> owner{kAbandonedOwner};
        SegmentedObjectPool* pool = nullptr;
        bh_pool::detail::OSPageAllocator::Mapping mapping{};
        Segment* allPrev = nullptr;
        Segment* allNext = nullptr;
        Segment* emptyPrev = nullptr;
        Segment* emptyNext = nullptr;
        std::uint64_t becameEmptyMs = 0;
        std::uint32_t domainIndex = 0;
        std::uint32_t numaNode = 0;
        std::uint32_t ownerShard = 0;
        bool isSentinel = false;
        bool isLocalPool = false;

        Segment() = default;
        explicit Segment(bool sentinel) noexcept : isSentinel(sentinel) {}

        unsigned char* data() noexcept {
            return reinterpret_cast<unsigned char*>(this) + kDataOffset;
        }
        const unsigned char* data() const noexcept {
            return reinterpret_cast<const unsigned char*>(this) + kDataOffset;
        }
        void initFresh(std::uint32_t cap) noexcept {
            localFree = nullptr;
            remotePending = nullptr;
            bump = data();
            end = bump + static_cast<std::size_t>(cap) * kSlotSize;
            used.store(0, std::memory_order_relaxed);
            capacity = cap;
        }
    };
    static_assert(sizeof(Segment) <= kHeaderReserve, "Segment header exceeds kHeaderReserve");

    static Segment* segmentFromPtr(void* slot) noexcept {
        return reinterpret_cast<Segment*>(reinterpret_cast<std::uintptr_t>(slot) & kSegMask);
    }

    static Segment& emptySentinel() noexcept {
        static Segment sentinel(true);
        return sentinel;
    }

public:
    using value_type = T;
    using HugePageSize = SegmentedObjectPoolHugePageSize;
    using Scope = SegmentedObjectPoolScope;
    using Config = SegmentedObjectPoolConfig;
    using NumaPolicy = multi_platforms::NumaPolicy;

    static constexpr std::size_t kDefaultShards = segmented_pool_detail::kDefaultShards;
    static constexpr std::size_t kMaxShards = segmented_pool_detail::kMaxShards;
    static constexpr std::size_t kSegmentSpan = kSegSpan;
    static constexpr std::size_t kSlotsPerSegment = kSegCapacity;
    static constexpr std::size_t kObjectOverheadBytes = 0;

    static constexpr bool supportsNuma() noexcept {
        return multi_platforms::supports_numa();
    }

    static std::uint32_t numaNodeCount() noexcept {
        return bh_pool::detail::OSPageAllocator::numaNodes();
    }

    static std::size_t recommendedShardCount(std::size_t threadCount = 0) noexcept {
        return segmented_pool_detail::recommendedShardCount(threadCount);
    }

    static std::size_t configureGlobalShards(std::size_t threadCount) noexcept {
        return configureSegmentedObjectPoolGlobalShards(threadCount);
    }

    static constexpr bool supportsHugePages() noexcept {
        return segmented_pool_detail::hasHugeTLB();
    }

    static constexpr std::size_t traitShardCount() noexcept {
        if constexpr (segmented_pool_detail::HasShardCount<SegmentedObjectPoolTraits<T>>::value) {
            return static_cast<std::size_t>(SegmentedObjectPoolTraits<T>::shard_count);
        } else {
            return 0;
        }
    }

    static NumaPolicy traitNumaPolicy() noexcept {
        if constexpr (segmented_pool_detail::HasNumaPolicy<SegmentedObjectPoolTraits<T>>::value) {
            const NumaPolicy p = SegmentedObjectPoolTraits<T>::numa_policy;
            return supportsNuma() ? p : NumaPolicy::Off;
        } else {
            return segmentedObjectPoolGlobalNumaPolicy();
        }
    }

    static Config defaultConfig() noexcept {
        Config cfg;
        cfg.useHugePages = SegmentedObjectPoolTraits<T>::use_huge_pages;
        cfg.hugePageSize = SegmentedObjectPoolTraits<T>::huge_page_size;
        cfg.scope = SegmentedObjectPoolTraits<T>::default_scope;
        cfg.minPagesPerSegment = SegmentedObjectPoolTraits<T>::min_pages_per_segment;
        cfg.growth = SegmentedObjectPoolTraits<T>::growth_factor;
        const std::size_t rawShards = traitShardCount();
        cfg.shardCount = rawShards > 0
            ? segmented_pool_detail::normalizeShardCount(rawShards)
            : 0;
        cfg.numaPolicy = traitNumaPolicy();
        return cfg;
    }

    static bool configure(const Config& config) {
        if (config.hugePageSize != HugePageSize::MiB2 &&
            config.hugePageSize != HugePageSize::GiB1) {
            throw std::invalid_argument("unsupported SegmentedObjectPool huge page size");
        }
        Config effective = config;
        if (effective.shardCount > 0) {
            effective.shardCount = segmented_pool_detail::normalizeShardCount(effective.shardCount);
        }
        if (!supportsNuma()) {
            effective.numaPolicy = NumaPolicy::Off;
        }
        bool hugeOk = true;
        if (effective.useHugePages && !supportsHugePages()) {
            effective.useHugePages = false;
            hugeOk = false;
        }
        auto& state = typeConfigState();
        LockGuard g(state.lock);
        state.config = effective;
        if (auto* globalPool = globalInstancePtr().load(std::memory_order_acquire)) {
            globalPool->applyHugePageConfig(effective.useHugePages, effective.hugePageSize);
            globalPool->applyShardCountConfig(effective.shardCount);
            globalPool->setNumaPolicy(effective.numaPolicy);
        }
        return hugeOk;
    }

    static void setDefaultNumaPolicy(NumaPolicy policy) {
        auto cfg = currentConfig();
        cfg.numaPolicy = supportsNuma() ? policy : NumaPolicy::Off;
        (void)configure(cfg);
    }

    static NumaPolicy defaultNumaPolicy() noexcept {
        return currentConfig().numaPolicy;
    }

    static std::size_t setDefaultShardCount(std::size_t shardCount) {
        auto cfg = currentConfig();
        cfg.shardCount = shardCount > 0
            ? segmented_pool_detail::normalizeShardCount(shardCount)
            : 0;
        (void)configure(cfg);
        return defaultShardCount();
    }

    static std::size_t defaultShardCount() noexcept {
        const std::size_t configured = currentConfig().shardCount;
        return configured > 0 ? configured : segmentedObjectPoolGlobalShardCount();
    }

    static bool enableHugePages(HugePageSize size = HugePageSize::MiB2) {
        auto cfg = currentConfig();
        cfg.useHugePages = true;
        cfg.hugePageSize = size;
        return configure(cfg);
    }

    static void setDefaultScope(Scope scope) {
        auto cfg = currentConfig();
        cfg.scope = scope;
        (void)configure(cfg);
    }

    static Config currentConfig() noexcept {
        auto& state = typeConfigState();
        LockGuard g(state.lock);
        return state.config;
    }

    static Scope defaultScope() noexcept {
        return currentConfig().scope;
    }

    inline static SegmentedObjectPool& instance() {
        static auto* const inst = [] {
            auto* pool = bh_pool::detail::OSPageAllocator::create<SegmentedObjectPool>(currentConfig());
            pool->isGlobal_ = true;
            globalInstancePtr().store(pool, std::memory_order_release);
            return pool;
        }();
        return *inst;
    }

    inline static SegmentedObjectPool& thread_local_instance() {
        thread_local SegmentedObjectPool inst(ThreadLocalTag{}, currentConfig());
        return inst;
    }

    inline static SegmentedObjectPool& pool(Scope scope) {
        return scope == Scope::ThreadLocal ? thread_local_instance() : instance();
    }

    inline static SegmentedObjectPool& default_instance() {
        return pool(defaultScope());
    }

    explicit SegmentedObjectPool(const Config& config)
        : ctrl_(bh_pool::detail::OSPageAllocator::create<Control>(
              config.shardCount > 0
                  ? segmented_pool_detail::normalizeShardCount(config.shardCount)
                  : 0)),
          huge_page_size_(static_cast<std::uint8_t>(config.hugePageSize)),
          use_huge_pages_(config.useHugePages && supportsHugePages()),
          numa_policy_(static_cast<std::uint8_t>(
              supportsNuma() ? config.numaPolicy : NumaPolicy::Off)) {}

    explicit SegmentedObjectPool(std::size_t /*min_pages_per_segment*/ = 0,
                                 double /*growth*/ = 1.0,
                                 std::size_t shardCount = 0)
        : ctrl_(bh_pool::detail::OSPageAllocator::create<Control>(
              effectiveInitialShardCount(shardCount) > 0
                  ? segmented_pool_detail::normalizeShardCount(
                        effectiveInitialShardCount(shardCount))
                  : 0)),
          huge_page_size_(static_cast<std::uint8_t>(SegmentedObjectPoolTraits<T>::huge_page_size)),
          use_huge_pages_(SegmentedObjectPoolTraits<T>::use_huge_pages && supportsHugePages()),
          numa_policy_(static_cast<std::uint8_t>(traitNumaPolicy())) {}

    std::size_t shardCount() const noexcept {
        if (!ctrl_) return 1;
        return maxShardLimit();
    }

    std::size_t activeShardCount() const noexcept {
        if (!ctrl_) return 0;
        return ctrl_->activeDomains.load(std::memory_order_acquire);
    }

    std::size_t setShardCount(std::size_t shardCount) noexcept {
        if (!ctrl_) return 1;
        const std::size_t normalized = shardCount == 0
            ? recommendedShardCount()
            : segmented_pool_detail::normalizeShardCount(shardCount);
        ctrl_->localMaxShards.store(
            static_cast<std::uint8_t>(normalized), std::memory_order_release);
        return normalized;
    }

    NumaPolicy numaPolicy() const noexcept {
        return static_cast<NumaPolicy>(numa_policy_.load(std::memory_order_relaxed));
    }

    void setNumaPolicy(NumaPolicy policy) noexcept {
        const NumaPolicy effective = supportsNuma() ? policy : NumaPolicy::Off;
        numa_policy_.store(static_cast<std::uint8_t>(effective), std::memory_order_release);
    }

    bool setHugePages(bool enabled, HugePageSize size = HugePageSize::MiB2) {
        if (enabled && !supportsHugePages()) return false;
        applyHugePageConfig(enabled, size);
        return true;
    }

    bool usingHugePages() const noexcept {
        return use_huge_pages_.load(std::memory_order_acquire);
    }

    HugePageSize hugePageSize() const noexcept {
        return static_cast<HugePageSize>(huge_page_size_.load(std::memory_order_relaxed));
    }

    ~SegmentedObjectPool() {
        clear();
        if (ctrl_) {
            bh_pool::detail::OSPageAllocator::destroy(ctrl_);
            ctrl_ = nullptr;
        }
    }
    SegmentedObjectPool(const SegmentedObjectPool&) = delete;
    SegmentedObjectPool& operator=(const SegmentedObjectPool&) = delete;

    // =============================================================
    // Single-threaded / ThreadLocal pool API (0 atomics, 0 locks)
    // =============================================================
    template <class... Args>
    T* allocate(Args&&... args) {
        auto* slot = takeSlotLocal();
        try {
            auto* object = new (slot) T(std::forward<Args>(args)...);
            object->mark_in_use();
            return object;
        } catch (...) {
            returnSlotLocal(slot);
            throw;
        }
    }

    void deallocate(T* object) noexcept {
        if (!object) return;
        object->~T();
        returnSlotLocal(object);
    }

    T* allocate_storage() {
        return static_cast<T*>(takeSlotLocal());
    }

    void deallocate_storage(T* slot) noexcept {
        if (!slot) return;
        returnSlotLocal(slot);
    }

    // 批量原始槽位分配（单线程 / ThreadLocal 池）
    // Batch raw slot allocation (single-threaded / ThreadLocal pool).
    // maximizeFragmentReuse 为 true（默认）时优先排空 localFree 复用碎片槽位，避免提前创建新段；
    // 为 false 时在 bump 剩余空间足够时优先连续切出。
    // When maximizeFragmentReuse is true (default), drains localFree first to reuse fragmented slots;
    // when false, prefers a contiguous slice from bump..end when available.
    std::size_t allocSlotsBatch(T** out, std::size_t count,
                                           bool maximizeFragmentReuse = true) {
        if (!out || count == 0) return 0;
        std::size_t done = 0;
        try {
            while (done < count) {
                Segment* seg = activeSeg_;
                if (seg->isSentinel) {
                    out[done++] = static_cast<T*>(takeSlotLocalSlow());
                    continue;
                }
                const std::size_t taken =
                    fillFromSegment(seg, out + done, count - done, maximizeFragmentReuse);
                if (taken > 0) {
                    live_count_ += static_cast<std::uint32_t>(taken);
                    done += taken;
                } else {
                    out[done++] = static_cast<T*>(takeSlotLocalSlow());
                }
            }
        } catch (...) {
            if (done > 0) deallocSlotsBatch(out, done);
            throw;
        }
        return done;
    }

    // Batch raw storage release (single-threaded / ThreadLocal pool).
    // Coalesces consecutive slots belonging to the same segment into a single splice.
    void deallocSlotsBatch(T* const* ptrs, std::size_t count) noexcept {
        if (!ptrs || count == 0) return;
        Segment* runSeg = nullptr;
        void* runHead = nullptr;
        void* runTail = nullptr;
        std::uint32_t runCount = 0;
        auto flushRun = [this, &runSeg, &runHead, &runTail, &runCount]() noexcept {
            if (!runSeg) return;
            std::memcpy(runTail, &runSeg->localFree, sizeof(void*));
            runSeg->localFree = runHead;
            const std::uint32_t cur = runSeg->used.load(std::memory_order_relaxed);
            const std::uint32_t newUsed = cur >= runCount ? cur - runCount : 0;
            runSeg->used.store(newUsed, std::memory_order_relaxed);
            live_count_ = live_count_ >= runCount ? live_count_ - runCount : 0;
            if (newUsed == 0 && runSeg != activeSeg_) {
                if (runSeg->state == Segment::kStatePartial) unlinkList(localPartialHead_, runSeg);
                linkEmpty(emptyHead_, emptyTail_, empty_count_, runSeg, poolNowMs());
                if (policy_.autoReclaimOnRelease && empty_count_ > policy_.maxIdleSegments) {
                    Segment* victim = emptyHead_;
                    if (victim && victim->used.load(std::memory_order_relaxed) == 0) {
                        unlinkEmpty(emptyHead_, emptyTail_, empty_count_, victim);
                        unlinkAll(localSegHead_, victim);
                        if (local_seg_count_ > 0) --local_seg_count_;
                        ++reclaimed_segments_;
                        reclaimed_bytes_ += kSegSpan;
                        auto mapping = victim->mapping;
                        bh_pool::detail::OSPageAllocator::unmap(mapping);
                    }
                }
            } else if (runSeg->state == Segment::kStateFull) {
                runSeg->state = Segment::kStatePartial;
                linkList(localPartialHead_, runSeg);
            }
            runSeg = nullptr;
            runHead = nullptr;
            runTail = nullptr;
            runCount = 0;
        };
        for (std::size_t i = 0; i < count; ++i) {
            T* slot = ptrs[i];
            if (!slot) continue;
            Segment* seg = segmentFromPtr(slot);
            if (seg != runSeg) {
                flushRun();
                runSeg = seg;
                runHead = runTail = slot;
                runCount = 1;
            } else {
                std::memcpy(static_cast<void*>(slot), &runHead, sizeof(void*));
                runHead = slot;
                ++runCount;
            }
        }
        flushRun();
    }

    template <class... Args>
    std::size_t allocObjectsBatch(T** out, std::size_t count,
                                    bool maximizeFragmentReuse = true,
                                    const Args&... args) {
        const std::size_t got = allocSlotsBatch(out, count, maximizeFragmentReuse);
        std::size_t constructed = 0;
        try {
            for (; constructed < got; ++constructed) {
                auto* obj = new (out[constructed]) T(args...);
                obj->mark_in_use();
            }
        } catch (...) {
            for (std::size_t i = 0; i < constructed; ++i) out[i]->~T();
            deallocSlotsBatch(out, got);
            throw;
        }
        return got;
    }

    template <std::size_t N, class... Args>
    std::size_t allocObjectsBatch(std::array<T*, N>& out,
                                    bool maximizeFragmentReuse = true,
                                    const Args&... args) {
        return allocObjectsBatch(out.data(), N, maximizeFragmentReuse, args...);
    }

    template <class... Args>
    std::size_t allocObjectsBatch(PooledVector<T*>& out, std::size_t count,
                                  bool maximizeFragmentReuse = true,
                                  const Args&... args) {
        out.clear();
        if (count == 0) return 0;
        out.reserve(count);
        static constexpr std::size_t kChunk = 64;
        T* chunk[kChunk];
        std::size_t done = 0;
        try {
            while (done < count) {
                const std::size_t n = std::min(count - done, kChunk);
                const std::size_t got = allocObjectsBatch(chunk, n, maximizeFragmentReuse, args...);
                for (std::size_t i = 0; i < got; ++i) out.push_back(chunk[i]);
                done += got;
                if (got < n) break;
            }
        } catch (...) {
            deallocObjectsBatch(out);
            throw;
        }
        return done;
    }

    void deallocObjectsBatch(T* const* ptrs, std::size_t count) noexcept {
        if (!ptrs || count == 0) return;
        for (std::size_t i = 0; i < count; ++i) {
            if (ptrs[i]) ptrs[i]->~T();
        }
        deallocSlotsBatch(ptrs, count);
    }

    template <std::size_t N>
    void deallocObjectsBatch(std::array<T*, N>& ptrs) noexcept {
        deallocObjectsBatch(ptrs.data(), N);
        ptrs.fill(nullptr);
    }

    void deallocObjectsBatch(PooledVector<T*>& ptrs) noexcept {
        deallocObjectsBatch(ptrs.data(), ptrs.size());
        ptrs.clear();
    }

    // =============================================================
    // Multi-threaded API:
    //   Global singleton: TLS exclusive active Segment (~3-4 insns, 0 atomics, 0 locks)
    //   Cross-thread free: bitmask O(1) segment lookup + lock-free remoteFree CAS
    // =============================================================
    T* atomic_allocate_storage() {
        if (__builtin_expect(isGlobal_, 1)) {
            return atomic_allocate_storage_global();
        }
        if (!ctrl_) {
            LockGuard g(lock_);
            return static_cast<T*>(takeSlotLocal());
        }
        return static_cast<T*>(explicitAtomicAllocate());
    }

    static inline T* atomic_allocate_storage_global() {
        Segment* seg = hotTls_.active;
        if (__builtin_expect(seg != nullptr, 1)) {
            void* p = seg->localFree;
            if (__builtin_expect(p != nullptr, 1)) {
                std::memcpy(&seg->localFree, p, sizeof(void*));
                seg->used.store(seg->used.load(std::memory_order_relaxed) + 1,
                                std::memory_order_relaxed);
                return static_cast<T*>(p);
            }
            if (__builtin_expect(seg->bump < seg->end, 1)) {
                p = seg->bump;
                seg->bump += kSlotSize;
                seg->used.store(seg->used.load(std::memory_order_relaxed) + 1,
                                std::memory_order_relaxed);
                return static_cast<T*>(p);
            }
        }
        return instance().slowGlobalAllocate();
    }

    inline void atomic_deallocate_storage(T* slot) noexcept {
        if (!slot) return;
        Segment* seg = segmentFromPtr(slot);
        if (__builtin_expect(
                seg->owner.load(std::memory_order_relaxed) == hotTls_.ownerId, 1)) {
            freeLocalSlot(seg, slot);
            return;
        }
        freeRemoteSlot(seg, slot);
    }

    static inline void atomic_deallocate_storage_global(T* slot) noexcept {
        if (!slot) return;
        Segment* seg = segmentFromPtr(slot);
        if (__builtin_expect(
                seg->owner.load(std::memory_order_relaxed) == hotTls_.ownerId, 1)) {
            freeLocalSlot(seg, slot);
            return;
        }
        freeRemoteSlot(seg, slot);
    }

    template <class... Args>
    T* atomic_allocate(Args&&... args) {
        void* slot = atomic_allocate_storage();
        try {
            auto* object = new (slot) T(std::forward<Args>(args)...);
            object->mark_in_use();
            return object;
        } catch (...) {
            atomic_deallocate_storage(static_cast<T*>(slot));
            throw;
        }
    }

    void atomic_deallocate(T* p) noexcept {
        if (!p) return;
        p->~T();
        atomic_deallocate_storage(p);
    }

    // 批量原始槽位分配（线程安全 / Thread-safe）
    // Batch raw slot allocation (thread-safe).
    // maximizeFragmentReuse 为 true（默认）时优先排空 localFree 复用碎片槽位，避免提前创建新段。
    // When maximizeFragmentReuse is true (default), drains localFree first to reuse fragmented slots.
    std::size_t atomicAllocSlotsBatch(T** out, std::size_t count,
                                                 bool maximizeFragmentReuse = true) {
        if (__builtin_expect(isGlobal_, 1)) {
            return atomicAllocSlotsBatchGlobal(out, count, maximizeFragmentReuse);
        }
        if (!out || count == 0) return 0;
        if (!ctrl_) {
            LockGuard g(lock_);
            return allocSlotsBatch(out, count, maximizeFragmentReuse);
        }
        std::size_t done = 0;
        try {
            while (done < count) {
                out[done++] = static_cast<T*>(explicitAtomicAllocate());
            }
        } catch (...) {
            if (done > 0) atomicFreeSlotsBatch(out, done);
            throw;
        }
        return done;
    }

    static std::size_t atomicAllocSlotsBatchGlobal(T** out, std::size_t count,
                                                             bool maximizeFragmentReuse = true) {
        if (!out || count == 0) return 0;
        auto& tls = hotTls_;
        std::size_t done = 0;
        try {
            while (done < count) {
                Segment* seg = tls.active;
                if (__builtin_expect(seg != nullptr, 1)) {
                    const std::size_t taken =
                        fillFromSegment(seg, out + done, count - done, maximizeFragmentReuse);
                    if (__builtin_expect(taken > 0, 1)) {
                        done += taken;
                        continue;
                    }
                }
                out[done++] = instance().slowGlobalAllocate();
            }
        } catch (...) {
            if (done > 0) atomicFreeSlotsBatchGlobal(out, done);
            throw;
        }
        return done;
    }

    inline void atomicFreeSlotsBatch(T* const* ptrs, std::size_t count) noexcept {
        atomicFreeSlotsBatchGlobal(ptrs, count);
    }

    // 批量原始槽位释放（线程安全 / Thread-safe）
    // Batch raw slot release (thread-safe).
    // 按连续同段归并（全寄存器驻留，无栈表初始化与访存开销）：
    //   - 本地段：一次 O(1) 拼接至 localFree + 一次 used 更新
    //   - 远端段：单次无锁 CAS 挂入 remoteFree + 一次 remoteCount add
    // Coalesces consecutive same-segment slots (fully register-resident, zero stack table overhead):
    //   - local segment: single O(1) splice onto localFree + single used update
    //   - remote segment: single lock-free CAS onto remoteFree + single remoteCount add
    static void atomicFreeSlotsBatchGlobal(T* const* ptrs, std::size_t count) noexcept {
        if (!ptrs || count == 0) return;
        const std::uint64_t myId = hotTls_.ownerId;
        Segment* runSeg = nullptr;
        void* runHead = nullptr;
        void* runTail = nullptr;
        std::uint32_t runCount = 0;

        auto flushRun = [myId, &runSeg, &runHead, &runTail, &runCount]() noexcept {
            if (!runSeg) return;
            if (__builtin_expect(
                    runSeg->owner.load(std::memory_order_relaxed) == myId, 1)) {
                std::memcpy(runTail, &runSeg->localFree, sizeof(void*));
                runSeg->localFree = runHead;
                const std::uint32_t cur = runSeg->used.load(std::memory_order_relaxed);
                const std::uint32_t newUsed = cur >= runCount ? cur - runCount : 0;
                runSeg->used.store(newUsed, std::memory_order_relaxed);
                if (runSeg->isLocalPool) {
                    if (runSeg->pool) {
                        auto* pool = runSeg->pool;
                        pool->live_count_ =
                            pool->live_count_ >= runCount ? pool->live_count_ - runCount : 0;
                        if (newUsed == 0 && runSeg != pool->activeSeg_) {
                            if (runSeg->state == Segment::kStatePartial)
                                unlinkList(pool->localPartialHead_, runSeg);
                            linkEmpty(pool->emptyHead_, pool->emptyTail_, pool->empty_count_,
                                      runSeg, poolNowMs());
                            if (pool->policy_.autoReclaimOnRelease &&
                                pool->empty_count_ > pool->policy_.maxIdleSegments) {
                                Segment* victim = pool->emptyHead_;
                                if (victim && victim->used.load(std::memory_order_relaxed) == 0) {
                                    unlinkEmpty(pool->emptyHead_, pool->emptyTail_,
                                                pool->empty_count_, victim);
                                    unlinkAll(pool->localSegHead_, victim);
                                    if (pool->local_seg_count_ > 0) --pool->local_seg_count_;
                                    ++pool->reclaimed_segments_;
                                    pool->reclaimed_bytes_ += kSegSpan;
                                    auto mapping = victim->mapping;
                                    bh_pool::detail::OSPageAllocator::unmap(mapping);
                                }
                            }
                        } else if (runSeg->state == Segment::kStateFull) {
                            runSeg->state = Segment::kStatePartial;
                            linkList(pool->localPartialHead_, runSeg);
                        }
                    }
                } else if (__builtin_expect(runSeg != hotTls_.active, 0)) {
                    freeLocalSlotSlow(runSeg, newUsed);
                }
            } else {
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
                // Publishing can allow immediate harvesting and unmapping.
                // Finish all segment accesses before the successful CAS.
                runSeg->remoteCount.fetch_add(runCount, std::memory_order_relaxed);
                if (runSeg->pool && runSeg->pool->ctrl_) {
                    const std::size_t slotIdx = runSeg->domainIndex % kMaxDomains;
                    if (auto* d = runSeg->pool->ctrl_->domains[slotIdx].load(std::memory_order_acquire)) {
                        d->counters.releases.fetch_add(runCount, std::memory_order_relaxed);
                        d->counters.remoteFrees.fetch_add(runCount, std::memory_order_relaxed);
                    }
                }
#endif
                void* head = runSeg->remoteFree.load(std::memory_order_relaxed);
                do {
                    std::memcpy(runTail, &head, sizeof(void*));
                } while (!runSeg->remoteFree.compare_exchange_weak(
                    head, runHead, std::memory_order_release, std::memory_order_relaxed));
            }
            runSeg = nullptr;
            runHead = nullptr;
            runTail = nullptr;
            runCount = 0;
        };

        for (std::size_t i = 0; i < count; ++i) {
            T* slot = ptrs[i];
            if (!slot) continue;
            Segment* seg = segmentFromPtr(slot);
            if (__builtin_expect(seg == runSeg, 1)) {
                std::memcpy(static_cast<void*>(slot), &runHead, sizeof(void*));
                runHead = slot;
                ++runCount;
            } else {
                flushRun();
                runSeg = seg;
                runHead = runTail = slot;
                runCount = 1;
            }
        }
        flushRun();
    }

    template <class... Args>
    std::size_t atomicAllocObjectsBatch(T** out, std::size_t count,
                                          bool maximizeFragmentReuse = true,
                                          const Args&... args) {
        const std::size_t got =
            atomicAllocSlotsBatch(out, count, maximizeFragmentReuse);
        std::size_t constructed = 0;
        try {
            for (; constructed < got; ++constructed) {
                auto* obj = new (out[constructed]) T(args...);
                obj->mark_in_use();
            }
        } catch (...) {
            for (std::size_t i = 0; i < constructed; ++i) out[i]->~T();
            atomicFreeSlotsBatch(out, got);
            throw;
        }
        return got;
    }

    template <std::size_t N, class... Args>
    std::size_t atomicAllocObjectsBatch(std::array<T*, N>& out,
                                          bool maximizeFragmentReuse = true,
                                          const Args&... args) {
        return atomicAllocObjectsBatch(out.data(), N, maximizeFragmentReuse, args...);
    }

    template <class... Args>
    std::size_t atomicAllocObjectsBatch(PooledVector<T*>& out, std::size_t count,
                                        bool maximizeFragmentReuse = true,
                                        const Args&... args) {
        out.clear();
        if (count == 0) return 0;
        out.reserve(count);
        static constexpr std::size_t kChunk = 64;
        T* chunk[kChunk];
        std::size_t done = 0;
        try {
            while (done < count) {
                const std::size_t n = std::min(count - done, kChunk);
                const std::size_t got =
                    atomicAllocObjectsBatch(chunk, n, maximizeFragmentReuse, args...);
                for (std::size_t i = 0; i < got; ++i) out.push_back(chunk[i]);
                done += got;
                if (got < n) break;
            }
        } catch (...) {
            atomicFreeObjectsBatch(out);
            throw;
        }
        return done;
    }

    void atomicFreeObjectsBatch(T* const* ptrs, std::size_t count) noexcept {
        if (!ptrs || count == 0) return;
        for (std::size_t i = 0; i < count; ++i) {
            if (ptrs[i]) ptrs[i]->~T();
        }
        atomicFreeSlotsBatch(ptrs, count);
    }

    template <std::size_t N>
    void atomicFreeObjectsBatch(std::array<T*, N>& ptrs) noexcept {
        atomicFreeObjectsBatch(ptrs.data(), N);
        ptrs.fill(nullptr);
    }

    void atomicFreeObjectsBatch(PooledVector<T*>& ptrs) noexcept {
        atomicFreeObjectsBatch(ptrs.data(), ptrs.size());
        ptrs.clear();
    }

    // Abandon this thread's owned segments back to their L3/NUMA domain pools.
    void flushCurrentPoolCache() noexcept {
        if (isGlobal_) {
            abandonGlobalTls();
        }
    }

#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
    std::vector<bh_pool::PoolShardSample> localityStats() const {
        std::vector<bh_pool::PoolShardSample> result;
        if (!ctrl_) return result;
        for (std::size_t i = 0; i < kMaxDomains; ++i) {
            if (auto* d = ctrl_->domains[i].load(std::memory_order_acquire)) {
                result.push_back(d->counters.sample(i));
            }
        }
        return result;
    }
#endif

    void setReclaimPolicy(const PoolReclaimPolicy& policy) noexcept {
        LockGuard g(lock_);
        policy_ = policy;
        if (ctrl_) {
            ctrl_->autoReclaimMaxIdle.store(policy.maxIdleSegments, std::memory_order_relaxed);
            ctrl_->autoReclaimEnabled.store(policy.autoReclaimOnRelease, std::memory_order_release);
        }
    }

    PoolReclaimPolicy reclaimPolicy() const noexcept {
        LockGuard g(lock_);
        return policy_;
    }

    PoolStats stats() const noexcept {
        PoolStats out;
        out.liveObjects = live_count_;
        out.totalSegments = local_seg_count_;
        out.emptySegments = empty_count_;
        out.reclaimedSegments = reclaimed_segments_;
        out.reclaimedBytes = reclaimed_bytes_;
        out.reservedBytes = static_cast<std::uint64_t>(local_seg_count_) * kSegSpan;
        if (ctrl_) {
            for (std::size_t i = 0; i < kMaxDomains; ++i) {
                auto* d = ctrl_->domains[i].load(std::memory_order_acquire);
                if (!d) continue;
                out.reclaimedSegments += d->reclaimedSegments.load(std::memory_order_relaxed);
                out.reclaimedBytes += d->reclaimedBytes.load(std::memory_order_relaxed);
                for (Segment* s = d->allHead; s; s = s->allNext) {
                    const std::uint32_t u = s->used.load(std::memory_order_relaxed);
                    const std::uint32_t r = s->remoteCount.load(std::memory_order_relaxed);
                    out.liveObjects += (u > r) ? (u - r) : 0;
                    ++out.totalSegments;
                    out.reservedBytes += kSegSpan;
                    if (s->state == Segment::kStateEmpty) ++out.emptySegments;
                }
            }
        }
        return out;
    }

    PoolStats atomic_stats() noexcept {
        PoolStats out;
        {
            LockGuard g(lock_);
            out.liveObjects = live_count_;
            out.totalSegments = local_seg_count_;
            out.emptySegments = empty_count_;
            out.reclaimedSegments = reclaimed_segments_;
            out.reclaimedBytes = reclaimed_bytes_;
            out.reservedBytes = static_cast<std::uint64_t>(local_seg_count_) * kSegSpan;
        }
        if (ctrl_) {
            for (std::size_t i = 0; i < kMaxDomains; ++i) {
                auto* d = ctrl_->domains[i].load(std::memory_order_acquire);
                if (!d) continue;
                LockGuard dg(d->lock);
                out.reclaimedSegments += d->reclaimedSegments.load(std::memory_order_relaxed);
                out.reclaimedBytes += d->reclaimedBytes.load(std::memory_order_relaxed);
                out.emptySegments += d->emptyCount;
                for (Segment* s = d->allHead; s; s = s->allNext) {
                    const std::uint32_t u = s->used.load(std::memory_order_relaxed);
                    const std::uint32_t r = s->remoteCount.load(std::memory_order_relaxed);
                    out.liveObjects += (u > r) ? (u - r) : 0;
                    ++out.totalSegments;
                    out.reservedBytes += kSegSpan;
                }
            }
        }
        return out;
    }

    PoolReclaimResult reclaim(std::uint64_t nowMs = poolNowMs()) noexcept {
        return reclaim(nowMs, policy_);
    }

    PoolReclaimResult reclaim(std::uint64_t nowMs, const PoolReclaimPolicy& policy) noexcept {
        PoolReclaimResult result;
        VictimList victims;
        collectEmptyLocal(nowMs, policy, victims, result);
        unmapVictims(victims);
        return result;
    }

    PoolReclaimResult atomic_reclaim(std::uint64_t nowMs = poolNowMs()) noexcept {
        PoolReclaimPolicy policyCopy;
        {
            LockGuard g(lock_);
            policyCopy = policy_;
        }
        return atomic_reclaim(nowMs, policyCopy);
    }

    PoolReclaimResult atomic_reclaim(std::uint64_t nowMs, const PoolReclaimPolicy& policy) noexcept {
        PoolReclaimResult result;
        VictimList victims;
        {
            LockGuard g(lock_);
            collectEmptyLocal(nowMs, policy, victims, result);
        }
        if (ctrl_) {
            const auto purgeDelay = std::min<std::uint64_t>(1000, policy.idleCooldownMs);
            for (std::size_t i = 0; i < kMaxDomains; ++i) {
                auto* d = ctrl_->domains[i].load(std::memory_order_acquire);
                if (!d) continue;
                LockGuard dg(d->lock);
                // First harvest remote frees on domain-owned abandoned segments so
                // completely freed segments transition to empty and can be reclaimed.
                Segment* ab = d->abandonedHead;
                while (ab) {
                    Segment* next = ab->listNext;
                    harvestAllRemote(ab);
                    if (ab->used.load(std::memory_order_relaxed) == 0) {
                        unlinkList(d->abandonedHead, ab);
                        linkEmpty(d->emptyHead, d->emptyTail, d->emptyCount, ab, nowMs);
                    }
                    ab = next;
                }
                // Level 2: unmap empty segments beyond keepIdleSegments past idleCooldownMs.
                Segment* seg = d->emptyHead;
                while (seg) {
                    Segment* next = seg->emptyNext;
                    if (policy.maxReclaimPerCall > 0 && result.segments >= policy.maxReclaimPerCall) break;
                    const bool pastUnmap = (policy.idleCooldownMs == 0) ||
                        (nowMs >= seg->becameEmptyMs && nowMs - seg->becameEmptyMs >= policy.idleCooldownMs);
                    if (d->emptyCount > policy.keepIdleSegments && pastUnmap &&
                        seg->used.load(std::memory_order_relaxed) == 0) {
                        unlinkEmpty(d->emptyHead, d->emptyTail, d->emptyCount, seg);
                        unlinkAll(d->allHead, seg);
                        d->reclaimedSegments.fetch_add(1, std::memory_order_relaxed);
                        d->reclaimedBytes.fetch_add(kSegSpan, std::memory_order_relaxed);
                        ++result.segments;
                        result.bytes += kSegSpan;
                        victims.push(seg->mapping);
                        seg = next;
                        continue;
                    }
                    // Level 1: purge physical pages of cooling empty segments.
                    if (!seg->purged.load(std::memory_order_relaxed) &&
                        seg->used.load(std::memory_order_relaxed) == 0 &&
                        nowMs >= seg->becameEmptyMs &&
                        nowMs - seg->becameEmptyMs >= purgeDelay) {
                        (void)purgeSegmentData(*seg);
                    }
                    seg = next;
                }
            }
        }
        unmapVictims(victims);
        return result;
    }

    PoolReclaimResult reclaimIdle() noexcept {
        PoolReclaimPolicy allIdle;
        allIdle.keepIdleSegments = 0;
        allIdle.idleCooldownMs = 0;
        allIdle.maxReclaimPerCall = 0;
        return reclaim(poolNowMs(), allIdle);
    }

    PoolReclaimResult atomic_reclaimIdle() noexcept {
        PoolReclaimPolicy allIdle;
        allIdle.keepIdleSegments = 0;
        allIdle.idleCooldownMs = 0;
        allIdle.maxReclaimPerCall = 0;
        return atomic_reclaim(poolNowMs(), allIdle);
    }

    void atomic_clear() noexcept {
        LockGuard g(lock_);
        clear();
    }

    // Reclaim all empty segments. For global multi-threaded pools, live segments
    // still owned by other threads are left intact.
    void clear() noexcept {
        if (isGlobal_) {
            abandonGlobalTls();
        }
        VictimList victims;
        for (Segment* seg = localSegHead_; seg;) {
            Segment* next = seg->allNext;
            victims.push(seg->mapping);
            seg = next;
        }
        activeSeg_ = &emptySentinel();
        localSegHead_ = nullptr;
        localPartialHead_ = nullptr;
        emptyHead_ = nullptr;
        emptyTail_ = nullptr;
        live_count_ = 0;
        local_seg_count_ = 0;
        empty_count_ = 0;

        if (ctrl_) {
            const std::uint64_t nowMs = poolNowMs();
            for (std::size_t i = 0; i < kMaxDomains; ++i) {
                auto* d = ctrl_->domains[i].load(std::memory_order_acquire);
                if (!d) continue;
                LockGuard dg(d->lock);
                Segment* ab = d->abandonedHead;
                while (ab) {
                    Segment* next = ab->listNext;
                    harvestAllRemote(ab);
                    if (ab->used.load(std::memory_order_relaxed) == 0) {
                        unlinkList(d->abandonedHead, ab);
                        linkEmpty(d->emptyHead, d->emptyTail, d->emptyCount, ab, nowMs);
                    }
                    ab = next;
                }
                Segment* seg = d->emptyHead;
                while (seg) {
                    Segment* next = seg->emptyNext;
                    unlinkEmpty(d->emptyHead, d->emptyTail, d->emptyCount, seg);
                    unlinkAll(d->allHead, seg);
                    d->reclaimedSegments.fetch_add(1, std::memory_order_relaxed);
                    d->reclaimedBytes.fetch_add(kSegSpan, std::memory_order_relaxed);
                    victims.push(seg->mapping);
                    seg = next;
                }
            }
        }
        unmapVictims(victims);
    }

    std::uint32_t live() const noexcept { return live_count_; }
    std::uint32_t segments() const noexcept { return local_seg_count_; }
    std::size_t capacity_total() const noexcept {
        return static_cast<std::size_t>(local_seg_count_) * kSegCapacity;
    }

private:
    static constexpr std::size_t kMaxDomains = kMaxShards;

    struct ThreadLocalTag {};

    struct VictimNode {
        bh_pool::detail::OSPageAllocator::Mapping mapping;
        VictimNode* next;
    };

    // Unmap victim mappings after releasing pool/domain locks.
    // To avoid any heap allocation, we temporarily reuse the start of the
    // mapping payload (which is guaranteed empty and >= sizeof(VictimList)).
    struct VictimList {
        bh_pool::detail::OSPageAllocator::Mapping* head = nullptr;
        void push(const bh_pool::detail::OSPageAllocator::Mapping& m) noexcept {
            // Link using the mapping's own memory? Wait: for a kSegSpan segment,
            // Segment header sits at m.aligned. We can just store the next pointer
            // in Segment::emptyNext!
            auto* seg = static_cast<Segment*>(m.aligned);
            seg->emptyNext = reinterpret_cast<Segment*>(head);
            head = reinterpret_cast<bh_pool::detail::OSPageAllocator::Mapping*>(seg);
        }
    };

    static void unmapVictims(VictimList& victims) noexcept {
        auto* seg = reinterpret_cast<Segment*>(victims.head);
        victims.head = nullptr;
        while (seg) {
            Segment* next = seg->emptyNext;
            auto mapping = seg->mapping;
            bh_pool::detail::OSPageAllocator::unmap(mapping);
            seg = next;
        }
    }

    // Per-L3/NUMA domain abandoned + empty segment pools.
    // Never touched on the hot alloc/free path — only on segment exhaustion,
    // thread exit, or explicit reclaim/clear.
    struct alignas(64) Domain {
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
        bh_pool::PoolShardCounters counters;
#endif
        SpinLock lock;
        Segment* allHead = nullptr;
        Segment* abandonedHead = nullptr;  // owner == 0, has live objects
        Segment* emptyHead = nullptr;      // owner == 0, used == 0
        Segment* emptyTail = nullptr;
        std::uint32_t emptyCount = 0;
        std::uint32_t numaNode = 0;
        std::atomic<std::uint32_t> reclaimedSegments{0};
        std::atomic<std::uint64_t> reclaimedBytes{0};

        explicit Domain(std::uint32_t node = 0) noexcept : numaNode(node) {}
    };

    struct Control {
        std::array<std::atomic<Domain*>, kMaxDomains> domains{};
        std::atomic<std::uint32_t> autoReclaimMaxIdle{32};
        std::atomic<std::uint8_t> activeDomains{0};
        std::atomic<std::uint8_t> localMaxShards{0};
        std::atomic<bool> autoReclaimEnabled{true};
        SpinLock growLock;

        explicit Control(std::size_t localLimit) noexcept
            : localMaxShards(static_cast<std::uint8_t>(localLimit)) {
            for (auto& d : domains) d.store(nullptr, std::memory_order_relaxed);
        }

        ~Control() {
            for (std::size_t i = 0; i < kMaxDomains; ++i) {
                if (auto* d = domains[i].load(std::memory_order_relaxed)) {
                    for (Segment* seg = d->allHead; seg;) {
                        Segment* next = seg->allNext;
                        auto mapping = seg->mapping;
                        bh_pool::detail::OSPageAllocator::unmap(mapping);
                        seg = next;
                    }
                    bh_pool::detail::OSPageAllocator::destroy(d);
                }
            }
        }
    };

    struct ThreadGlobalState {
        Segment* active = &emptySentinel();
        Segment* partialHead = nullptr;
        Segment* fullHead = nullptr;
        bool registered = false;
        std::uint32_t domainSlot = 0;
        std::uint32_t domainIndex = 0;
        std::uint32_t ownerShard = 0;
        std::uint32_t numaNode = 0;

        ~ThreadGlobalState() {
            if (active != &emptySentinel() || partialHead || fullHead) {
                SegmentedObjectPool::abandonGlobalTls();
            }
        }
    };

    struct HotTls {
        Segment* active = nullptr;
        std::uint64_t ownerId = 0;
    };
    // Single trivial zero-init POD TLS struct: cuts _tlv_get_addr calls in half on macOS/iOS
    // and keeps active + ownerId in one cache line with zero dynamic init guard.
#if defined(__ELF__) && !defined(BH_BMALLOC_DYNAMIC_TLS) && !defined(BH_POOL_DYNAMIC_TLS)
    __attribute__((tls_model("initial-exec")))
#endif
    inline static thread_local HotTls hotTls_{};

    static ThreadGlobalState& tlsGlobalState() noexcept {
        thread_local ThreadGlobalState state;
        return state;
    }

    static bh_pool::PoolThreadExitHook& tlsExitHook() noexcept {
        thread_local bh_pool::PoolThreadExitHook hook(&abandonGlobalTls);
        return hook;
    }

    explicit SegmentedObjectPool(ThreadLocalTag, const Config& config)
        : ctrl_(nullptr),
          huge_page_size_(static_cast<std::uint8_t>(config.hugePageSize)),
          use_huge_pages_(config.useHugePages && supportsHugePages()),
          numa_policy_(static_cast<std::uint8_t>(
              supportsNuma() ? config.numaPolicy : NumaPolicy::Off)) {}

    static constexpr std::size_t effectiveInitialShardCount(std::size_t explicitCount) noexcept {
        return explicitCount > 0 ? explicitCount : traitShardCount();
    }

    void applyShardCountConfig(std::size_t shardCount) noexcept {
        if (!ctrl_) return;
        const std::size_t limit = shardCount > 0
            ? segmented_pool_detail::normalizeShardCount(shardCount)
            : 0;
        ctrl_->localMaxShards.store(
            static_cast<std::uint8_t>(limit), std::memory_order_release);
    }

    void applyHugePageConfig(bool enabled, HugePageSize size) noexcept {
        LockGuard g(lock_);
        huge_page_size_.store(static_cast<std::uint8_t>(size), std::memory_order_relaxed);
        use_huge_pages_.store(enabled && supportsHugePages(), std::memory_order_release);
    }

    std::size_t maxShardLimit() const noexcept {
        const std::size_t local = ctrl_->localMaxShards.load(std::memory_order_relaxed);
        return local > 0 ? local : segmentedObjectPoolGlobalShardCount();
    }

    unsigned activeHugeShift() const noexcept {
        if (!use_huge_pages_.load(std::memory_order_acquire)) return 0u;
        return static_cast<unsigned>(huge_page_size_.load(std::memory_order_relaxed));
    }

    Segment* mapFreshSegment(std::uint32_t numaNode, std::uint32_t domainIndex,
                             std::uint32_t ownerShard, bool isLocalPool) {
        const auto policy = numaPolicy();
        const unsigned shift = activeHugeShift();
        auto mapping = bh_pool::detail::OSPageAllocator::mapSegment(
            kSegSpan, numaNode, policy, shift);
        auto* seg = ::new (mapping.aligned) Segment();
        seg->mapping = mapping;
        seg->pool = this;
        seg->domainIndex = domainIndex;
        seg->numaNode = numaNode;
        seg->ownerShard = ownerShard;
        seg->isLocalPool = isLocalPool;
        seg->initFresh(kSegCapacity);
        return seg;
    }

    Domain* getOrCreateDomain(std::size_t slot, std::uint32_t numaNode) {
        slot %= kMaxDomains;
        if (auto* d = ctrl_->domains[slot].load(std::memory_order_acquire)) return d;
        LockGuard gg(ctrl_->growLock);
        if (auto* d = ctrl_->domains[slot].load(std::memory_order_relaxed)) return d;
        auto* created = bh_pool::detail::OSPageAllocator::create<Domain>(numaNode);
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
        created->counters.attach(slot, 0, typeid(T).name());
#endif
        ctrl_->domains[slot].store(created, std::memory_order_release);
        ctrl_->activeDomains.fetch_add(1, std::memory_order_release);
        return created;
    }

    // ---- List helpers ----
    static void linkAll(Segment*& head, Segment* seg) noexcept {
        seg->allPrev = nullptr;
        seg->allNext = head;
        if (head) head->allPrev = seg;
        head = seg;
    }

    static void unlinkAll(Segment*& head, Segment* seg) noexcept {
        if (seg->allPrev) seg->allPrev->allNext = seg->allNext;
        else head = seg->allNext;
        if (seg->allNext) seg->allNext->allPrev = seg->allPrev;
        seg->allPrev = nullptr;
        seg->allNext = nullptr;
    }

    static void linkList(Segment*& head, Segment* seg) noexcept {
        seg->listPrev = nullptr;
        seg->listNext = head;
        if (head) head->listPrev = seg;
        head = seg;
    }

    static void unlinkList(Segment*& head, Segment* seg) noexcept {
        if (seg->listPrev) seg->listPrev->listNext = seg->listNext;
        else head = seg->listNext;
        if (seg->listNext) seg->listNext->listPrev = seg->listPrev;
        seg->listPrev = nullptr;
        seg->listNext = nullptr;
    }

    static void linkEmpty(Segment*& head, Segment*& tail, std::uint32_t& count,
                          Segment* seg, std::uint64_t nowMs) noexcept {
        seg->state = Segment::kStateEmpty;
        seg->becameEmptyMs = nowMs;
        seg->emptyPrev = tail;
        seg->emptyNext = nullptr;
        if (tail) tail->emptyNext = seg;
        else head = seg;
        tail = seg;
        ++count;
    }

    static void unlinkEmpty(Segment*& head, Segment*& tail, std::uint32_t& count,
                            Segment* seg) noexcept {
        if (seg->emptyPrev) seg->emptyPrev->emptyNext = seg->emptyNext;
        else head = seg->emptyNext;
        if (seg->emptyNext) seg->emptyNext->emptyPrev = seg->emptyPrev;
        else tail = seg->emptyPrev;
        seg->emptyPrev = nullptr;
        seg->emptyNext = nullptr;
        if (count > 0) --count;
    }

    // ---- Two-level physical page purge/reuse (never purges header page) ----
    static bool purgeSegmentData(Segment& seg) noexcept {
        if (seg.purged.load(std::memory_order_relaxed)) return false;
        const std::size_t pageSize = segmented_pool_detail::osPageSize();
        const auto base = reinterpret_cast<std::uintptr_t>(&seg);
        const auto dataStart = base + kDataOffset;
        const auto alignedStart = (dataStart + pageSize - 1) & ~(pageSize - 1);
        const auto segEnd = base + kSegSpan;
        if (alignedStart >= segEnd) return false;
        const std::size_t purgeBytes = (segEnd - alignedStart) & ~(pageSize - 1);
        if (!purgeBytes) return false;
        if (bh_pool::detail::OSPageAllocator::purge(reinterpret_cast<void*>(alignedStart), purgeBytes)) {
            seg.purged.store(1, std::memory_order_release);
            return true;
        }
        return false;
    }

    static void restoreSegmentData(Segment& seg) noexcept {
        unsigned char state = seg.purged.load(std::memory_order_acquire);
        if (state == 0) return;
        const std::size_t pageSize = segmented_pool_detail::osPageSize();
        const auto base = reinterpret_cast<std::uintptr_t>(&seg);
        const auto dataStart = base + kDataOffset;
        const auto alignedStart = (dataStart + pageSize - 1) & ~(pageSize - 1);
        const auto segEnd = base + kSegSpan;
        const std::size_t purgeBytes =
            (alignedStart < segEnd) ? ((segEnd - alignedStart) & ~(pageSize - 1)) : 0;
        if (state == 1 && seg.purged.compare_exchange_strong(
                state, 2, std::memory_order_acq_rel, std::memory_order_acquire)) {
            if (purgeBytes) {
                bh_pool::detail::OSPageAllocator::reuse(
                    reinterpret_cast<void*>(alignedStart), purgeBytes);
            }
            seg.initFresh(kSegCapacity);
            seg.purged.store(0, std::memory_order_release);
            return;
        }
        while (seg.purged.load(std::memory_order_acquire) != 0) {}
    }

    // ---- Lock-free remoteFree harvest ----
    static constexpr std::uint32_t kRemoteHarvestBatch = 32;
    static std::uint32_t harvestRemote(Segment* seg) noexcept {
        void* batch = seg->remotePending;
        if (!batch) batch = seg->remoteFree.exchange(nullptr, std::memory_order_acquire);
        if (!batch) return 0;
        void* tail = batch;
        std::uint32_t count = 1;
        void* next = nullptr;
        for (;;) {
            std::memcpy(&next, tail, sizeof(void*));
            if (!next || count == kRemoteHarvestBatch) break;
            tail = next;
            ++count;
        }
        seg->remotePending = next;
        std::memcpy(tail, &seg->localFree, sizeof(void*));
        seg->localFree = batch;
        seg->remoteCount.fetch_sub(count, std::memory_order_relaxed);
        const std::uint32_t cur = seg->used.load(std::memory_order_relaxed);
        seg->used.store(cur >= count ? cur - count : 0, std::memory_order_relaxed);
        return count;
    }

    static void harvestAllRemote(Segment* seg) noexcept {
        while (harvestRemote(seg) != 0) {}
    }

    static bool hasLocalOrBump(const Segment* seg) noexcept {
        return seg->localFree != nullptr || seg->bump < seg->end;
    }

    static void* popFromSegment(Segment* seg) noexcept {
        void* p = seg->localFree;
        if (p) {
            std::memcpy(&seg->localFree, p, sizeof(void*));
        } else {
            p = seg->bump;
            seg->bump += kSlotSize;
        }
        seg->used.store(seg->used.load(std::memory_order_relaxed) + 1,
                        std::memory_order_relaxed);
        return p;
    }

    // Fill up to maxCount slots from a single segment with a single used update.
    // When maximizeFragmentReuse is true (default), drains localFree first to reuse
    // fragmented slots and avoid creating new segments; when false, prefers a
    // contiguous slice from bump..end when available.
    static std::size_t fillFromSegment(Segment* seg, T** out, std::size_t maxCount,
                                       bool maximizeFragmentReuse = true) noexcept {
        if (maxCount == 0) return 0;
        const std::size_t bumpAvail = (seg->bump < seg->end)
            ? static_cast<std::size_t>(seg->end - seg->bump) / kSlotSize
            : 0;
        std::size_t taken = 0;
        if (!maximizeFragmentReuse && bumpAvail >= maxCount) {
            unsigned char* cur = seg->bump;
            for (std::size_t i = 0; i < maxCount; ++i) {
                out[i] = reinterpret_cast<T*>(cur);
                cur += kSlotSize;
            }
            seg->bump = cur;
            taken = maxCount;
        } else {
            void* freeHead = seg->localFree;
            while (taken < maxCount && freeHead) {
                out[taken++] = static_cast<T*>(freeHead);
                std::memcpy(&freeHead, freeHead, sizeof(void*));
            }
            seg->localFree = freeHead;
            if (taken < maxCount && bumpAvail > 0) {
                const std::size_t takeBump = std::min(maxCount - taken, bumpAvail);
                unsigned char* cur = seg->bump;
                for (std::size_t i = 0; i < takeBump; ++i) {
                    out[taken + i] = reinterpret_cast<T*>(cur);
                    cur += kSlotSize;
                }
                seg->bump = cur;
                taken += takeBump;
            }
        }
        if (taken > 0) {
            seg->used.store(
                seg->used.load(std::memory_order_relaxed) + static_cast<std::uint32_t>(taken),
                std::memory_order_relaxed);
        }
        return taken;
    }

    // ---- Remote free (lock-free CAS push, zero lock, no capacity cap) ----
    static void freeRemoteSlot(Segment* seg, void* slot) noexcept {
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
        // Count before publishing. The owner may harvest the slot and reclaim
        // the segment immediately after the successful CAS.
        seg->remoteCount.fetch_add(1, std::memory_order_relaxed);
        if (seg->pool && seg->pool->ctrl_) {
            const std::size_t slotIdx = seg->domainIndex % kMaxDomains;
            if (auto* d = seg->pool->ctrl_->domains[slotIdx].load(std::memory_order_acquire)) {
                d->counters.releases.fetch_add(1, std::memory_order_relaxed);
                d->counters.remoteFrees.fetch_add(1, std::memory_order_relaxed);
            }
        }
#endif
        void* head = seg->remoteFree.load(std::memory_order_relaxed);
        do {
            std::memcpy(slot, &head, sizeof(void*));
        } while (!seg->remoteFree.compare_exchange_weak(
            head, slot, std::memory_order_release, std::memory_order_relaxed));
    }

    // ---- Local free (0 atomics on freelist, handles active/partial/full/local) ----
    static void freeLocalSlot(Segment* seg, void* slot) noexcept {
        std::memcpy(slot, &seg->localFree, sizeof(void*));
        seg->localFree = slot;
        const std::uint32_t newUsed = seg->used.load(std::memory_order_relaxed) - 1;
        seg->used.store(newUsed, std::memory_order_relaxed);

        // Hot path: active segment stays hot even when emptied (avoids noinline slow path on depth=1 reuse).
        if (__builtin_expect(seg == hotTls_.active, 1)) {
            return;
        }
        if (seg->isLocalPool) {
            if (seg->pool) seg->pool->onLocalPoolFree(seg, newUsed);
            return;
        }
        freeLocalSlotSlow(seg, newUsed);
    }

    [[gnu::noinline]] static void freeLocalSlotSlow(Segment* seg, std::uint32_t newUsed) noexcept {
        auto& tls = tlsGlobalState();
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
        if (seg->pool && seg->pool->ctrl_) {
            const std::size_t slotIdx = seg->domainIndex % kMaxDomains;
            if (auto* d = seg->pool->ctrl_->domains[slotIdx].load(std::memory_order_acquire)) {
                d->counters.releases.fetch_add(1, std::memory_order_relaxed);
            }
        }
#endif
        if (seg->state == Segment::kStateActive) {
            // Keep the active segment hot even when emptied.
            return;
        }
        if (newUsed == 0) {
            // Completely empty non-active segment: return to domain empty pool
            // (and unmap if above maxIdleSegments).
            if (seg->state == Segment::kStatePartial) unlinkList(tls.partialHead, seg);
            else if (seg->state == Segment::kStateFull) unlinkList(tls.fullHead, seg);
            seg->owner.store(kAbandonedOwner, std::memory_order_release);
            bool unmapNow = false;
            bh_pool::detail::OSPageAllocator::Mapping mapping{};
            if (seg->pool && seg->pool->ctrl_) {
                auto* ctrl = seg->pool->ctrl_;
                const std::size_t slotIdx = seg->domainIndex % kMaxDomains;
                if (auto* d = ctrl->domains[slotIdx].load(std::memory_order_acquire)) {
                    LockGuard dg(d->lock);
                    linkEmpty(d->emptyHead, d->emptyTail, d->emptyCount, seg, poolNowMs());
                    const bool autoReclaim = ctrl->autoReclaimEnabled.load(std::memory_order_acquire);
                    const std::uint32_t maxIdle = ctrl->autoReclaimMaxIdle.load(std::memory_order_relaxed);
                    if (autoReclaim && d->emptyCount > maxIdle) {
                        Segment* victim = d->emptyHead;
                        if (victim && victim->used.load(std::memory_order_relaxed) == 0) {
                            unlinkEmpty(d->emptyHead, d->emptyTail, d->emptyCount, victim);
                            unlinkAll(d->allHead, victim);
                            d->reclaimedSegments.fetch_add(1, std::memory_order_relaxed);
                            d->reclaimedBytes.fetch_add(kSegSpan, std::memory_order_relaxed);
                            mapping = victim->mapping;
                            unmapNow = true;
                        }
                    }
                }
            }
            if (unmapNow) {
                bh_pool::detail::OSPageAllocator::unmap(mapping);
            }
            return;
        }
        if (seg->state == Segment::kStateFull) {
            unlinkList(tls.fullHead, seg);
            seg->state = Segment::kStatePartial;
            linkList(tls.partialHead, seg);
        }
    }

    // ---- Global TLS slow path: harvest -> partial -> full(remote) -> abandoned -> empty -> mapSegment ----
    [[gnu::noinline]] T* slowGlobalAllocate() {
        auto& tls = tlsGlobalState();
        if (!tls.registered) {
            (void)tlsExitHook();
            tls.registered = true;
        }
        const auto& ctx = bh_pool::poolThreadContext();
        const std::uint32_t domainIndex = ctx.bound
            ? static_cast<std::uint32_t>(ctx.clusterIndex)
            : 0u;
        const std::uint32_t domainSlot = domainIndex % kMaxDomains;
        const std::uint32_t ownerShard = ctx.bound
            ? static_cast<std::uint32_t>(ctx.localShardId)
            : 0u;
        const std::uint32_t numaNode = ctx.bound
            ? ctx.numaNode
            : ((numaPolicy() != NumaPolicy::Off && bh_pool::detail::OSPageAllocator::numaNodes() > 1)
                   ? bh_pool::detail::OSPageAllocator::currentNode()
                   : 0u);
        tls.domainSlot = domainSlot;
        tls.domainIndex = domainIndex;
        tls.ownerShard = ownerShard;
        tls.numaNode = numaNode;

        if (!hotTls_.ownerId) {
            hotTls_.ownerId = segmented_pool_detail::currentThreadOwnerId();
        }
        const std::uint64_t myId = hotTls_.ownerId;

        // 1. Harvest remote frees on current active segment.
        Segment* active = tls.active;
        if (!active->isSentinel) {
            (void)harvestRemote(active);
            if (hasLocalOrBump(active)) {
                hotTls_.active = active;
                return static_cast<T*>(popFromSegment(active));
            }
            // Active segment is completely full; park it on fullHead.
            active->state = Segment::kStateFull;
            linkList(tls.fullHead, active);
            tls.active = &emptySentinel();
            hotTls_.active = nullptr;
        }

        // 2. Check thread's partial segments (prefer same domain).
        for (Segment* s = tls.partialHead; s; s = s->listNext) {
            if (!hasLocalOrBump(s)) (void)harvestRemote(s);
            if (hasLocalOrBump(s)) {
                unlinkList(tls.partialHead, s);
                s->state = Segment::kStateActive;
                tls.active = s;
                hotTls_.active = s;
                return static_cast<T*>(popFromSegment(s));
            }
        }

        // 3. Probe fullHead for segments that have received remote frees.
        for (Segment* s = tls.fullHead; s;) {
            Segment* next = s->listNext;
            if (s->remotePending || s->remoteFree.load(std::memory_order_relaxed) != nullptr) {
                (void)harvestRemote(s);
                if (hasLocalOrBump(s)) {
                    unlinkList(tls.fullHead, s);
                    s->state = Segment::kStateActive;
                    tls.active = s;
                    hotTls_.active = s;
                    return static_cast<T*>(popFromSegment(s));
                }
            }
            s = next;
        }

        // 4. Adopt an abandoned or empty segment from this L3/NUMA domain.
        Domain* domain = getOrCreateDomain(domainSlot, numaNode);
        {
            LockGuard dg(domain->lock);
            // Prefer abandoned segment matching exact domainIndex.
            for (Segment* s = domain->abandonedHead; s;) {
                Segment* next = s->listNext;
                if (s->domainIndex == domainIndex) {
                    (void)harvestRemote(s);
                    if (s->used.load(std::memory_order_relaxed) == 0) {
                        unlinkList(domain->abandonedHead, s);
                        s->owner.store(myId, std::memory_order_release);
                        s->state = Segment::kStateActive;
                        restoreSegmentData(*s);
                        tls.active = s;
                        hotTls_.active = s;
                        return static_cast<T*>(popFromSegment(s));
                    }
                    if (hasLocalOrBump(s)) {
                        unlinkList(domain->abandonedHead, s);
                        s->owner.store(myId, std::memory_order_release);
                        s->state = Segment::kStateActive;
                        tls.active = s;
                        hotTls_.active = s;
                        return static_cast<T*>(popFromSegment(s));
                    }
                }
                s = next;
            }
            // Reuse an empty segment from this domain.
            if (domain->emptyHead) {
                Segment* s = domain->emptyHead;
                unlinkEmpty(domain->emptyHead, domain->emptyTail, domain->emptyCount, s);
                s->domainIndex = domainIndex;
                s->ownerShard = ownerShard;
                s->owner.store(myId, std::memory_order_release);
                s->state = Segment::kStateActive;
                restoreSegmentData(*s);
                tls.active = s;
                hotTls_.active = s;
                return static_cast<T*>(popFromSegment(s));
            }
        }

        // 5. Map a fresh kSegSpan-aligned segment outside domain lock.
        Segment* fresh = mapFreshSegment(numaNode, domainIndex, ownerShard, false);
        fresh->owner.store(myId, std::memory_order_release);
        fresh->state = Segment::kStateActive;
        {
            LockGuard dg(domain->lock);
            linkAll(domain->allHead, fresh);
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
            domain->counters.allocations.fetch_add(1, std::memory_order_relaxed);
#endif
        }
        tls.active = fresh;
        hotTls_.active = fresh;
        return static_cast<T*>(popFromSegment(fresh));
    }

    // ---- Thread exit / unbind: abandon all owned segments back to domain pools ----
    static void abandonGlobalTls() noexcept {
        auto& tls = tlsGlobalState();
        const std::uint64_t nowMs = poolNowMs();

        auto abandonOne = [nowMs](Segment* seg) noexcept {
            if (!seg || seg->isSentinel) return;
            harvestAllRemote(seg);
            seg->owner.store(kAbandonedOwner, std::memory_order_release);
            if (!seg->pool || !seg->pool->ctrl_) return;
            const std::size_t slotIdx = seg->domainIndex % kMaxDomains;
            auto* d = seg->pool->ctrl_->domains[slotIdx].load(std::memory_order_acquire);
            if (!d) return;
            LockGuard dg(d->lock);
            if (seg->used.load(std::memory_order_relaxed) == 0) {
                linkEmpty(d->emptyHead, d->emptyTail, d->emptyCount, seg, nowMs);
            } else {
                seg->state = Segment::kStateAbandoned;
                linkList(d->abandonedHead, seg);
            }
        };

        Segment* active = tls.active;
        tls.active = &emptySentinel();
        hotTls_.active = nullptr;
        abandonOne(active);

        Segment* s = tls.partialHead;
        tls.partialHead = nullptr;
        while (s) {
            Segment* next = s->listNext;
            s->listPrev = s->listNext = nullptr;
            abandonOne(s);
            s = next;
        }

        s = tls.fullHead;
        tls.fullHead = nullptr;
        while (s) {
            Segment* next = s->listNext;
            s->listPrev = s->listNext = nullptr;
            abandonOne(s);
            s = next;
        }
    }

    // ---- Explicit (non-singleton) multi-threaded pool allocation ----
    void* explicitAtomicAllocate() {
        const auto& ctx = bh_pool::poolThreadContext();
        const std::uint32_t domainIndex = ctx.bound
            ? static_cast<std::uint32_t>(ctx.clusterIndex)
            : 0u;
        const std::uint32_t domainSlot = domainIndex % kMaxDomains;
        const std::uint32_t ownerShard = ctx.bound
            ? static_cast<std::uint32_t>(ctx.localShardId)
            : 0u;
        const std::uint32_t numaNode = ctx.bound
            ? ctx.numaNode
            : ((numaPolicy() != NumaPolicy::Off && bh_pool::detail::OSPageAllocator::numaNodes() > 1)
                   ? bh_pool::detail::OSPageAllocator::currentNode()
                   : 0u);
        Domain* domain = getOrCreateDomain(domainSlot, numaNode);
        {
            LockGuard dg(domain->lock);
            for (Segment* s = domain->abandonedHead; s;) {
                Segment* next = s->listNext;
                if (!hasLocalOrBump(s)) (void)harvestRemote(s);
                if (hasLocalOrBump(s)) {
                    return popFromSegment(s);
                }
                s = next;
            }
            if (domain->emptyHead) {
                Segment* s = domain->emptyHead;
                unlinkEmpty(domain->emptyHead, domain->emptyTail, domain->emptyCount, s);
                restoreSegmentData(*s);
                s->state = Segment::kStateAbandoned;
                linkList(domain->abandonedHead, s);
                return popFromSegment(s);
            }
        }
        Segment* fresh = mapFreshSegment(numaNode, domainIndex, ownerShard, false);
        fresh->owner.store(kAbandonedOwner, std::memory_order_release);
        fresh->state = Segment::kStateAbandoned;
        void* p = popFromSegment(fresh);
        {
            LockGuard dg(domain->lock);
            linkAll(domain->allHead, fresh);
            linkList(domain->abandonedHead, fresh);
        }
        return p;
    }

    // ---- Single-threaded / ThreadLocal pool fast path ----
    void* takeSlotLocal() {
        Segment* seg = activeSeg_;
        void* p = seg->localFree;
        if (__builtin_expect(p != nullptr, 1)) {
            std::memcpy(&seg->localFree, p, sizeof(void*));
            seg->used.store(seg->used.load(std::memory_order_relaxed) + 1,
                            std::memory_order_relaxed);
            ++live_count_;
            return p;
        }
        if (__builtin_expect(seg->bump < seg->end, 1)) {
            p = seg->bump;
            seg->bump += kSlotSize;
            seg->used.store(seg->used.load(std::memory_order_relaxed) + 1,
                            std::memory_order_relaxed);
            ++live_count_;
            return p;
        }
        return takeSlotLocalSlow();
    }

    [[gnu::noinline]] void* takeSlotLocalSlow() {
        Segment* active = activeSeg_;
        if (!active->isSentinel) {
            (void)harvestRemote(active);
            if (hasLocalOrBump(active)) {
                ++live_count_;
                return popFromSegment(active);
            }
            active->state = Segment::kStateFull;
        }
        // Check partial segments.
        if (localPartialHead_) {
            Segment* s = localPartialHead_;
            unlinkList(localPartialHead_, s);
            s->state = Segment::kStateActive;
            activeSeg_ = s;
            ++live_count_;
            return popFromSegment(s);
        }
        // Reuse an empty segment.
        if (emptyHead_) {
            Segment* s = emptyHead_;
            unlinkEmpty(emptyHead_, emptyTail_, empty_count_, s);
            restoreSegmentData(*s);
            s->state = Segment::kStateActive;
            activeSeg_ = s;
            ++live_count_;
            return popFromSegment(s);
        }
        // Map a fresh segment.
        const std::uint32_t node = (numaPolicy() != NumaPolicy::Off &&
                                    bh_pool::detail::OSPageAllocator::numaNodes() > 1)
            ? bh_pool::detail::OSPageAllocator::currentNode()
            : 0u;
        Segment* fresh = mapFreshSegment(node, 0, 0, true);
        fresh->owner.store(segmented_pool_detail::currentThreadOwnerId(), std::memory_order_release);
        fresh->state = Segment::kStateActive;
        linkAll(localSegHead_, fresh);
        ++local_seg_count_;
        activeSeg_ = fresh;
        ++live_count_;
        return popFromSegment(fresh);
    }

    void returnSlotLocal(void* slot) noexcept {
        Segment* seg = segmentFromPtr(slot);
        std::memcpy(slot, &seg->localFree, sizeof(void*));
        seg->localFree = slot;
        const std::uint32_t newUsed = seg->used.load(std::memory_order_relaxed) - 1;
        seg->used.store(newUsed, std::memory_order_relaxed);
        onLocalPoolFree(seg, newUsed);
    }

    void onLocalPoolFree(Segment* seg, std::uint32_t newUsed) noexcept {
        if (live_count_ > 0) --live_count_;
        if (newUsed == 0 && seg != activeSeg_) {
            if (seg->state == Segment::kStatePartial) unlinkList(localPartialHead_, seg);
            linkEmpty(emptyHead_, emptyTail_, empty_count_, seg, poolNowMs());
            if (policy_.autoReclaimOnRelease && empty_count_ > policy_.maxIdleSegments) {
                Segment* victim = emptyHead_;
                if (victim && victim->used.load(std::memory_order_relaxed) == 0) {
                    unlinkEmpty(emptyHead_, emptyTail_, empty_count_, victim);
                    unlinkAll(localSegHead_, victim);
                    if (local_seg_count_ > 0) --local_seg_count_;
                    ++reclaimed_segments_;
                    reclaimed_bytes_ += kSegSpan;
                    auto mapping = victim->mapping;
                    bh_pool::detail::OSPageAllocator::unmap(mapping);
                }
            }
            return;
        }
        if (seg->state == Segment::kStateFull) {
            seg->state = Segment::kStatePartial;
            linkList(localPartialHead_, seg);
        }
    }

    void collectEmptyLocal(std::uint64_t nowMs,
                           const PoolReclaimPolicy& policy,
                           VictimList& victims,
                           PoolReclaimResult& result) noexcept {
        // Count an empty activeSeg_ toward emptyHead_ when reclaiming so
        // keepIdleSegments accurately bounds total idle segments.
        if (activeSeg_ && !activeSeg_->isSentinel &&
            activeSeg_->used.load(std::memory_order_relaxed) == 0) {
            Segment* s = activeSeg_;
            activeSeg_ = &emptySentinel();
            linkEmpty(emptyHead_, emptyTail_, empty_count_, s, nowMs);
        }
        const auto purgeDelay = std::min<std::uint64_t>(1000, policy.idleCooldownMs);
        Segment* seg = emptyHead_;
        while (seg) {
            Segment* next = seg->emptyNext;
            if (policy.maxReclaimPerCall > 0 && result.segments >= policy.maxReclaimPerCall) break;
            const bool pastUnmap = (policy.idleCooldownMs == 0) ||
                (nowMs >= seg->becameEmptyMs && nowMs - seg->becameEmptyMs >= policy.idleCooldownMs);
            if (empty_count_ > policy.keepIdleSegments && pastUnmap &&
                seg->used.load(std::memory_order_relaxed) == 0) {
                unlinkEmpty(emptyHead_, emptyTail_, empty_count_, seg);
                unlinkAll(localSegHead_, seg);
                if (local_seg_count_ > 0) --local_seg_count_;
                ++reclaimed_segments_;
                reclaimed_bytes_ += kSegSpan;
                ++result.segments;
                result.bytes += kSegSpan;
                victims.push(seg->mapping);
                seg = next;
                continue;
            }
            if (!seg->purged.load(std::memory_order_relaxed) &&
                seg->used.load(std::memory_order_relaxed) == 0 &&
                nowMs >= seg->becameEmptyMs &&
                nowMs - seg->becameEmptyMs >= purgeDelay) {
                (void)purgeSegmentData(*seg);
            }
            seg = next;
        }
    }

    struct TypeConfigState {
        SpinLock lock;
        Config config = defaultConfig();
    };

    static TypeConfigState& typeConfigState() {
        static auto* const state = bh_pool::detail::OSPageAllocator::create<TypeConfigState>();
        return *state;
    }

    static std::atomic<SegmentedObjectPool*>& globalInstancePtr() noexcept {
        static std::atomic<SegmentedObjectPool*> ptr{nullptr};
        return ptr;
    }

private:
    // Cache line 0 (64 bytes): hot single-thread fields + control pointer.
    Segment* activeSeg_ = &emptySentinel();
    Segment* localSegHead_ = nullptr;
    Segment* localPartialHead_ = nullptr;
    Segment* emptyHead_ = nullptr;
    Segment* emptyTail_ = nullptr;
    Control* ctrl_ = nullptr;
    std::uint32_t live_count_ = 0;
    std::uint32_t local_seg_count_ = 0;
    std::uint32_t empty_count_ = 0;
    bool isGlobal_ = false;

    // Cache line 1 (64 bytes): cold policy/stats/config metadata.
    std::uint64_t reclaimed_bytes_ = 0;
    PoolReclaimPolicy policy_;
    std::uint32_t reclaimed_segments_ = 0;
    std::atomic<std::uint8_t> huge_page_size_{static_cast<std::uint8_t>(HugePageSize::MiB2)};
    std::atomic<bool> use_huge_pages_{false};
    std::atomic<std::uint8_t> numa_policy_{
        static_cast<std::uint8_t>(bh_pool::detail::OSPageAllocator::defaultNumaPolicy())
    };
    mutable SpinLock lock_;
};

// ----------------------------
// PooledObject 基类 / Base class for pooled objects
// ----------------------------
template <class T>
class PooledSharedPtr;

template <class Derived>
struct PooledObject {
    virtual ~PooledObject() = default;
    virtual void reset() {}

    template <class... Args>
    static Derived* create(Args&&... args) {
        return create_in(SegmentedObjectPool<Derived>::defaultScope(), std::forward<Args>(args)...);
    }

    template <class... Args>
    static Derived* create_in(SegmentedObjectPoolScope scope, Args&&... args) {
        if (scope == SegmentedObjectPoolScope::ThreadLocal) {
            return create_local(std::forward<Args>(args)...);
        }
        auto* obj = SegmentedObjectPool<Derived>::instance().allocate(std::forward<Args>(args)...);
        obj->owner_pool_ = &SegmentedObjectPool<Derived>::instance();
        obj->thread_local_owned_ = false;
        return obj;
    }

    template <class... Args>
    static Derived* create_local(Args&&... args) {
        auto& localPool = SegmentedObjectPool<Derived>::thread_local_instance();
        auto* obj = localPool.allocate(std::forward<Args>(args)...);
        obj->owner_pool_ = &localPool;
        obj->thread_local_owned_ = true;
        return obj;
    }

    template <class... Args>
    static Derived* atomic_create(Args&&... args) {
        auto* obj = SegmentedObjectPool<Derived>::instance().atomic_allocate(std::forward<Args>(args)...);
        obj->owner_pool_ = &SegmentedObjectPool<Derived>::instance();
        obj->thread_local_owned_ = false;
        return obj;
    }

    // ---- Batch object creation / release (CRTP) ----
    template <class... Args>
    static std::size_t allocObjectsBatch(Derived** out, std::size_t count,
                                           bool maximizeFragmentReuse = true,
                                           const Args&... args) {
        if (SegmentedObjectPool<Derived>::defaultScope() == SegmentedObjectPoolScope::ThreadLocal) {
            return allocLocalObjectsBatch(out, count, maximizeFragmentReuse, args...);
        }
        auto& pool = SegmentedObjectPool<Derived>::instance();
        const std::size_t got = pool.allocObjectsBatch(out, count, maximizeFragmentReuse, args...);
        for (std::size_t i = 0; i < got; ++i) {
            out[i]->owner_pool_ = &pool;
            out[i]->thread_local_owned_ = false;
        }
        return got;
    }

    template <std::size_t N, class... Args>
    static std::size_t allocObjectsBatch(std::array<Derived*, N>& out,
                                           bool maximizeFragmentReuse = true,
                                           const Args&... args) {
        return allocObjectsBatch(out.data(), N, maximizeFragmentReuse, args...);
    }

    template <class... Args>
    static std::size_t allocObjectsBatch(PooledVector<Derived*>& out, std::size_t count,
                                           bool maximizeFragmentReuse = true,
                                           const Args&... args) {
        out.resize(count, nullptr);
        try {
            return allocObjectsBatch(out.data(), count, maximizeFragmentReuse, args...);
        } catch (...) {
            out.clear();
            throw;
        }
    }

    template <class... Args>
    static std::size_t allocLocalObjectsBatch(Derived** out, std::size_t count,
                                                bool maximizeFragmentReuse = true,
                                                const Args&... args) {
        auto& localPool = SegmentedObjectPool<Derived>::thread_local_instance();
        const std::size_t got = localPool.allocObjectsBatch(out, count, maximizeFragmentReuse, args...);
        for (std::size_t i = 0; i < got; ++i) {
            out[i]->owner_pool_ = &localPool;
            out[i]->thread_local_owned_ = true;
        }
        return got;
    }

    template <std::size_t N, class... Args>
    static std::size_t allocLocalObjectsBatch(std::array<Derived*, N>& out,
                                                bool maximizeFragmentReuse = true,
                                                const Args&... args) {
        return allocLocalObjectsBatch(out.data(), N, maximizeFragmentReuse, args...);
    }

    template <class... Args>
    static std::size_t allocLocalObjectsBatch(PooledVector<Derived*>& out, std::size_t count,
                                                bool maximizeFragmentReuse = true,
                                                const Args&... args) {
        out.resize(count, nullptr);
        try {
            return allocLocalObjectsBatch(out.data(), count, maximizeFragmentReuse, args...);
        } catch (...) {
            out.clear();
            throw;
        }
    }

    template <class... Args>
    static std::size_t atomicAllocObjectsBatch(Derived** out, std::size_t count,
                                                 bool maximizeFragmentReuse = true,
                                                 const Args&... args) {
        auto& pool = SegmentedObjectPool<Derived>::instance();
        const std::size_t got = pool.atomicAllocObjectsBatch(out, count, maximizeFragmentReuse, args...);
        for (std::size_t i = 0; i < got; ++i) {
            out[i]->owner_pool_ = &pool;
            out[i]->thread_local_owned_ = false;
        }
        return got;
    }

    template <std::size_t N, class... Args>
    static std::size_t atomicAllocObjectsBatch(std::array<Derived*, N>& out,
                                                 bool maximizeFragmentReuse = true,
                                                 const Args&... args) {
        return atomicAllocObjectsBatch(out.data(), N, maximizeFragmentReuse, args...);
    }

    template <class... Args>
    static std::size_t atomicAllocObjectsBatch(PooledVector<Derived*>& out, std::size_t count,
                                                 bool maximizeFragmentReuse = true,
                                                 const Args&... args) {
        out.resize(count, nullptr);
        try {
            return atomicAllocObjectsBatch(out.data(), count, maximizeFragmentReuse, args...);
        } catch (...) {
            out.clear();
            throw;
        }
    }

    static void deallocObjectsBatch(Derived* const* ptrs, std::size_t count) noexcept {
        if (!ptrs || count == 0) return;
        for (std::size_t i = 0; i < count; ++i) {
            if (ptrs[i]) {
                ptrs[i]->reset();
                ptrs[i]->recycled_ = true;
            }
        }
        if (SegmentedObjectPool<Derived>::defaultScope() == SegmentedObjectPoolScope::ThreadLocal) {
            SegmentedObjectPool<Derived>::thread_local_instance().deallocObjectsBatch(ptrs, count);
        } else {
            SegmentedObjectPool<Derived>::instance().deallocObjectsBatch(ptrs, count);
        }
    }

    template <std::size_t N>
    static void deallocObjectsBatch(std::array<Derived*, N>& ptrs) noexcept {
        deallocObjectsBatch(ptrs.data(), N);
        ptrs.fill(nullptr);
    }

    static void deallocObjectsBatch(PooledVector<Derived*>& ptrs) noexcept {
        deallocObjectsBatch(ptrs.data(), ptrs.size());
        ptrs.clear();
    }

    static void atomicFreeObjectsBatch(Derived* const* ptrs, std::size_t count) noexcept {
        if (!ptrs || count == 0) return;
        for (std::size_t i = 0; i < count; ++i) {
            if (ptrs[i]) {
                ptrs[i]->reset();
                ptrs[i]->recycled_ = true;
            }
        }
        SegmentedObjectPool<Derived>::instance().atomicFreeObjectsBatch(ptrs, count);
    }

    template <std::size_t N>
    static void atomicFreeObjectsBatch(std::array<Derived*, N>& ptrs) noexcept {
        atomicFreeObjectsBatch(ptrs.data(), N);
        ptrs.fill(nullptr);
    }

    static void atomicFreeObjectsBatch(PooledVector<Derived*>& ptrs) noexcept {
        atomicFreeObjectsBatch(ptrs.data(), ptrs.size());
        ptrs.clear();
    }

    inline void recycle() {
        this->reset();
        recycled_ = true;
        auto* pool = owner_pool_ ? owner_pool_ : &SegmentedObjectPool<Derived>::instance();
        pool->deallocate(static_cast<Derived*>(this));
    }

    inline void atomic_recycle() {
        this->reset();
        recycled_ = true;
        if (thread_local_owned_ && owner_pool_) {
            owner_pool_->deallocate(static_cast<Derived*>(this));
        } else {
            auto* pool = owner_pool_ ? owner_pool_ : &SegmentedObjectPool<Derived>::instance();
            pool->atomic_deallocate(static_cast<Derived*>(this));
        }
    }

    inline bool is_recycled() const noexcept { return recycled_; }
    inline bool is_thread_local() const noexcept { return thread_local_owned_; }
    inline void mark_in_use() noexcept { recycled_ = false; }

private:
    SegmentedObjectPool<Derived>* owner_pool_ = nullptr;
    bool thread_local_owned_ = false;
    bool recycled_ = false;
};

// ----------------------------
// PooledSharedPtr 智能指针 / Smart pointer for pooled shared objects
// ----------------------------
template <class T>
class PooledSharedPtr {
public:
    typedef T element_type;

    PooledSharedPtr() noexcept : ptr_(nullptr) {}
    PooledSharedPtr(std::nullptr_t) noexcept : ptr_(nullptr) {}

    PooledSharedPtr(const PooledSharedPtr& other) noexcept : ptr_(other.ptr_) {
        add_ref_if_needed();
    }

    template <class U>
    PooledSharedPtr(const PooledSharedPtr<U>& other,
                    typename std::enable_if<std::is_convertible<U*, T*>::value>::type* = nullptr) noexcept
        : ptr_(other.get()) {
        add_ref_if_needed();
    }

    PooledSharedPtr(PooledSharedPtr&& other) noexcept : ptr_(other.ptr_) {
        other.ptr_ = nullptr;
    }

    template <class U>
    PooledSharedPtr(PooledSharedPtr<U>&& other,
                    typename std::enable_if<std::is_convertible<U*, T*>::value>::type* = nullptr) noexcept
        : ptr_(other.get()) {
        other.reset_without_release();
    }

    ~PooledSharedPtr() {
        release_ref_if_needed();
    }

    PooledSharedPtr& operator=(const PooledSharedPtr& other) noexcept {
        if (this != &other) {
            PooledSharedPtr temp(other);
            swap(temp);
        }
        return *this;
    }

    PooledSharedPtr& operator=(PooledSharedPtr&& other) noexcept {
        if (this != &other) {
            release_ref_if_needed();
            ptr_ = other.ptr_;
            other.ptr_ = nullptr;
        }
        return *this;
    }

    void reset() noexcept {
        release_ref_if_needed();
    }

    template <class U>
    void reset(U* ptr,
               typename std::enable_if<std::is_convertible<U*, T*>::value>::type* = nullptr) {
        if (ptr_ == ptr) return;
        PooledSharedPtr temp = adopt(ptr);
        swap(temp);
    }

    void swap(PooledSharedPtr& other) noexcept {
        T* temp = ptr_;
        ptr_ = other.ptr_;
        other.ptr_ = temp;
    }

    T* get() const noexcept { return ptr_; }
    T& operator*() const noexcept { return *ptr_; }
    T* operator->() const noexcept { return ptr_; }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }
    bool operator==(const PooledSharedPtr& other) const noexcept { return ptr_ == other.ptr_; }
    bool operator!=(const PooledSharedPtr& other) const noexcept { return ptr_ != other.ptr_; }

    std::size_t use_count() const noexcept {
        return ptr_ ? ptr_->use_count() : 0u;
    }

    bool unique() const noexcept {
        return use_count() == 1u;
    }

    static PooledSharedPtr adopt(T* ptr) noexcept {
        return PooledSharedPtr(ptr, false);
    }

private:
    template <class U>
    friend class PooledSharedPtr;

    explicit PooledSharedPtr(T* ptr, bool add_ref) noexcept : ptr_(ptr) {
        if (add_ref) {
            add_ref_if_needed();
        }
    }

    void add_ref_if_needed() noexcept {
        if (ptr_) {
            ptr_->add_ref();
        }
    }

    void release_ref_if_needed() noexcept {
        if (ptr_) {
            ptr_->release_ref();
            ptr_ = nullptr;
        }
    }

    void reset_without_release() noexcept {
        ptr_ = nullptr;
    }

    T* ptr_;
};

template <class T>
inline void swap(PooledSharedPtr<T>& lhs, PooledSharedPtr<T>& rhs) noexcept {
    lhs.swap(rhs);
}

// ----------------------------
// 引用计数池化对象基类 / Ref-counted base class for pooled objects
// ----------------------------
template <class Derived>
struct RefCountedPooledObject {
    virtual ~RefCountedPooledObject() {}
    virtual void reset() {}

    template <class... Args>
    static PooledSharedPtr<Derived> make_shared(Args&&... args) {
        return make_shared_in(SegmentedObjectPool<Derived>::defaultScope(), std::forward<Args>(args)...);
    }

    template <class... Args>
    static PooledSharedPtr<Derived> make_shared_in(SegmentedObjectPoolScope scope, Args&&... args) {
        if (scope == SegmentedObjectPoolScope::ThreadLocal) {
            return make_shared_local(std::forward<Args>(args)...);
        }
        return atomic_make_shared(std::forward<Args>(args)...);
    }

    template <class... Args>
    static PooledSharedPtr<Derived> make_shared_local(Args&&... args) {
        auto& localPool = SegmentedObjectPool<Derived>::thread_local_instance();
        Derived* obj = localPool.allocate(std::forward<Args>(args)...);
        obj->owner_pool_ = &localPool;
        obj->thread_local_owned_ = true;
        obj->init_shared_owner_count_();
        return PooledSharedPtr<Derived>::adopt(obj);
    }

    template <class... Args>
    static PooledSharedPtr<Derived> atomic_make_shared(Args&&... args) {
        Derived* obj = SegmentedObjectPool<Derived>::instance().atomic_allocate(std::forward<Args>(args)...);
        obj->owner_pool_ = &SegmentedObjectPool<Derived>::instance();
        obj->thread_local_owned_ = false;
        obj->init_shared_owner_count_();
        return PooledSharedPtr<Derived>::adopt(obj);
    }

    PooledSharedPtr<Derived> shared_from_this() {
        add_ref();
        return PooledSharedPtr<Derived>::adopt(static_cast<Derived*>(this));
    }

    void add_ref() noexcept {
        ref_count_.fetch_add(1u, std::memory_order_relaxed);
    }

    void release_ref() noexcept {
        const unsigned int previous = ref_count_.fetch_sub(1u, std::memory_order_acq_rel);
        assert(previous > 0u);
        if (previous == 1u) {
            this->reset();
            recycled_ = true;
            if (thread_local_owned_ && owner_pool_) {
                owner_pool_->deallocate(static_cast<Derived*>(this));
            } else {
                auto* pool = owner_pool_ ? owner_pool_ : &SegmentedObjectPool<Derived>::instance();
                pool->atomic_deallocate(static_cast<Derived*>(this));
            }
        }
    }

    std::size_t use_count() const noexcept {
        return static_cast<std::size_t>(ref_count_.load(std::memory_order_acquire));
    }

    bool unique() const noexcept {
        return use_count() == 1u;
    }

    bool is_recycled() const noexcept { return recycled_; }
    bool is_thread_local() const noexcept { return thread_local_owned_; }

    void mark_in_use() noexcept {
        recycled_ = false;
        ref_count_.store(0u, std::memory_order_release);
    }

private:
    friend class PooledSharedPtr<Derived>;

    void init_shared_owner_count_() noexcept {
        ref_count_.store(1u, std::memory_order_release);
    }

    SegmentedObjectPool<Derived>* owner_pool_ = nullptr;
    bool thread_local_owned_ = false;
    std::atomic<unsigned int> ref_count_{0u};
    bool recycled_ = false;
};

template <class T, class... Args>
inline PooledSharedPtr<T> make_pooled_shared(Args&&... args) {
    static_assert(std::is_base_of<RefCountedPooledObject<T>, T>::value,
                  "T must derive from RefCountedPooledObject<T>");
    return T::make_shared(std::forward<Args>(args)...);
}

template <class T, class... Args>
inline PooledSharedPtr<T> make_pooled_shared_local(Args&&... args) {
    static_assert(std::is_base_of<RefCountedPooledObject<T>, T>::value,
                  "T must derive from RefCountedPooledObject<T>");
    return T::make_shared_local(std::forward<Args>(args)...);
}

template <class T, class... Args>
inline PooledSharedPtr<T> atomic_make_pooled_shared(Args&&... args) {
    static_assert(std::is_base_of<RefCountedPooledObject<T>, T>::value,
                  "T must derive from RefCountedPooledObject<T>");
    return T::atomic_make_shared(std::forward<Args>(args)...);
}
