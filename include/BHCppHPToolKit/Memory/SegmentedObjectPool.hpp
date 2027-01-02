// SPDX-License-Identifier: MIT
// Copyright (c) 2025 Bighiung
/*
 * SegmentedObjectPool.hpp
 *
 * SegmentedObjectPool 对象池模板 / Segmented Object Pool Template
 *
 * 功能 / Features:
 * 1. 统一分配对象 / Unified object allocation
 * 2. 避免对象反复申请释放 / Avoid frequent allocation/deallocation
 * 3. 对象在内存中连续地址分配 / Objects allocated in contiguous memory
 * 4. 对象连续分配，极大提高遍历对象过程中的缓存命中率 / Continuous object allocation significantly reduces cache misses during traversal.
 * 5. 使用数组索引代替链表管理可用对象，提高内存局部性 / Use array indices instead of linked lists to manage free objects, improving memory locality.
 * 6. 申请空间大小依据操作系统内存页面大小，并以分段方式动态扩容 / Segment size follows OS page size and grows dynamically by segments.
 * 7. 适用于即时消息、高频交易系统、游戏数据等性能敏感场景 / Suitable for IM, HFT, game data, and other performance-sensitive scenarios.
 * 8. 带有 Atomic APIs，可用于并发环境中的创建和回收 / Provides atomic APIs for concurrent allocation and reclamation.
 */

#pragma once
#include "../Foundations/MathBits.hpp"
#include "HugePageArena.hpp"
#include "PoolReclaim.hpp"
#include "PoolThreadContext.hpp"
#include "PoolLocalCache.hpp"
#include "../MultiPlatforms/PlatformMemory.hpp"
#include <cstddef>
#include <cstdint>
#include <new>
#include <vector>
#include <memory>
#include <type_traits>
#include <cassert>
#include <utility>
#include <iostream>
#include <algorithm>
#include <array>
#include <atomic>
#include <BHCppHPToolKit/Foundations/BitCompat.hpp>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <thread>
#include <typeinfo>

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

// C++17 兼容的 traits 成员探测（替代 C++20 requires 表达式）。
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
        static_cast<std::uint8_t>(multi_platforms::default_numa_policy())
    };
    return policy;
}

inline block_pool_detail::NumaHugePageArenaSet* sharedHugePageArenaSet(
    SegmentedObjectPoolHugePageSize size) {
    if (size != SegmentedObjectPoolHugePageSize::MiB2 &&
        size != SegmentedObjectPoolHugePageSize::GiB1) {
        throw std::invalid_argument("unsupported SegmentedObjectPool huge page size");
    }
    if (!block_pool_detail::hasHugeTLB) {
        return nullptr;
    }
    if (size == SegmentedObjectPoolHugePageSize::MiB2) {
        static auto* const arena2m = new block_pool_detail::NumaHugePageArenaSet(
            static_cast<int>(SegmentedObjectPoolHugePageSize::MiB2));
        (void)arena2m->arenaFor(0, multi_platforms::default_numa_policy());
        return arena2m;
    }
    static auto* const arena1g = new block_pool_detail::NumaHugePageArenaSet(
        static_cast<int>(SegmentedObjectPoolHugePageSize::GiB1));
    (void)arena1g->arenaFor(0, multi_platforms::default_numa_policy());
    return arena1g;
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
    struct CacheTag {};
    using LocalCache = bh_pool::detail::PoolLocalCache<CacheTag, void*, 1, sizeof(T)>;

    struct Segment {
        block_pool_detail::HugePageExtent extent;
        unsigned char* heap_data = nullptr;           // 普通堆内存块 / Heap memory block
        unsigned char* data = nullptr;                // 有效起始地址 / Effective memory base
        void* freeHead = nullptr;                     // 本段空闲槽链表 / Per-segment intrusive freelist
        std::size_t storageBytes = 0;                 // 段总字节数 / Total segment bytes
        std::uint64_t becameEmptyMs = 0;              // 变为全空的时间戳 / Timestamp when emptied
        Segment* availPrev = nullptr;
        Segment* availNext = nullptr;
        Segment* emptyPrev = nullptr;
        Segment* emptyNext = nullptr;
        Segment* reclaimNext = nullptr;
        std::uint32_t capacity = 0;                   // 可容纳对象数 / Number of objects
        std::uint32_t next_uninit = 0;                // 尚未构造的下一个索引 / Next uninitialized index
        std::uint32_t usedCount = 0;                  // 本段存活对象数 / Live objects in segment
        bool inAvailList = false;
        bool inEmptyList = false;
        bool numaMapped = false;

        Segment() = default;
        Segment(unsigned char* heap, std::uint32_t cap, std::size_t bytes, bool numa = false) noexcept
            : heap_data(heap), data(heap), storageBytes(bytes), capacity(cap), numaMapped(numa) {}
        Segment(block_pool_detail::HugePageExtent ext, std::uint32_t cap, std::size_t bytes) noexcept
            : extent(std::move(ext)), heap_data(nullptr), data(extent.data()), storageBytes(bytes), capacity(cap) {}
        Segment(const Segment&) = delete;
        Segment& operator=(const Segment&) = delete;
    };

    // Pool shards share the same lock implementation as the rest of the toolkit.
    using SpinLock = CompactSmartLock;
    struct LockGuard {
        SpinLock& lock;
        explicit LockGuard(SpinLock& l) : lock(l) { lock.lock(); }
        LockGuard(SpinLock& l, SmartLock::AdoptLock) noexcept : lock(l) {}
        ~LockGuard() { lock.unlock(); }
        LockGuard(const LockGuard&) = delete;
        LockGuard& operator=(const LockGuard&) = delete;
    };

public:
    using value_type = T;
    using HugePageSize = SegmentedObjectPoolHugePageSize;
    using Scope = SegmentedObjectPoolScope;
    using Config = SegmentedObjectPoolConfig;
    using NumaPolicy = multi_platforms::NumaPolicy;

    static constexpr std::size_t kDefaultShards = segmented_pool_detail::kDefaultShards;
    static constexpr std::size_t kMaxShards = segmented_pool_detail::kMaxShards;

    static constexpr bool supportsNuma() noexcept {
        return multi_platforms::supports_numa();
    }

    static std::uint32_t numaNodeCount() noexcept {
        return multi_platforms::numa_node_count();
    }

    static std::size_t recommendedShardCount(std::size_t threadCount = 0) noexcept {
        return segmented_pool_detail::recommendedShardCount(threadCount);
    }

    static std::size_t configureGlobalShards(std::size_t threadCount) noexcept {
        return configureSegmentedObjectPoolGlobalShards(threadCount);
    }

    static constexpr bool supportsHugePages() noexcept {
        return block_pool_detail::hasHugeTLB;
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

    // Configure per-type defaults (huge pages, huge page size, shard count, NUMA policy, and scope).
    // Returns true if huge pages are active (or not requested), false if huge pages were requested
    // on a platform without HugeTLB support.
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
        block_pool_detail::NumaHugePageArenaSet* arenaSet = nullptr;
        bool hugeOk = true;
        if (effective.useHugePages) {
            arenaSet = segmented_pool_detail::sharedHugePageArenaSet(effective.hugePageSize);
            if (!arenaSet) {
                effective.useHugePages = false;
                hugeOk = false;
            }
        }
        auto& state = typeConfigState();
        LockGuard g(state.lock);
        state.config = effective;
        state.arenaSet = arenaSet;
        // Also update the global singleton if it has already been constructed.
        if (auto* globalPool = globalInstancePtr().load(std::memory_order_acquire)) {
            globalPool->applyHugePageConfig(effective.useHugePages, effective.hugePageSize, arenaSet);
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

    // Configure shard count specifically for type T (0 restores following the global default).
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
        // Static caches can outlive a lazily initialized per-type pool.
        // Match SegmentedShared: keep singleton storage until process exit.
        // Explicitly constructed pools still release their segments via RAII.
        static auto* const inst = [] {
            auto* pool = new SegmentedObjectPool(currentConfig());
            if (pool->shardCtrl_) {
                pool->shardCtrl_->useTlsCache = true;
            }
            globalInstancePtr().store(pool, std::memory_order_release);
            return pool;
        }();
        return *inst;
    }

    // Thread-local pool for lock-free per-thread allocation of T.
    // Objects allocated from this pool must be destroyed on the same thread before thread exit.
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
        : shardCtrl_(std::make_unique<ShardControl>(
              config.shardCount > 0
                  ? segmented_pool_detail::normalizeShardCount(config.shardCount)
                  : 0)),
          pages_per_segment_base_(compute_min_pages(config.minPagesPerSegment)),
          growth_factor_(static_cast<float>(config.growth > 1.0 ? config.growth : 1.0)),
          huge_page_size_(static_cast<std::uint8_t>(config.hugePageSize)),
          numa_policy_(static_cast<std::uint8_t>(
              supportsNuma() ? config.numaPolicy : NumaPolicy::Off)) {
        if (config.useHugePages) {
            auto* arenaSet = segmented_pool_detail::sharedHugePageArenaSet(config.hugePageSize);
            if (arenaSet) {
                huge_arena_set_.store(arenaSet, std::memory_order_release);
            }
        }
    }

    explicit SegmentedObjectPool(std::size_t min_pages_per_segment = 0,
                                 double growth = 1.0,
                                 std::size_t shardCount = 0)
        : shardCtrl_(std::make_unique<ShardControl>(
              effectiveInitialShardCount(shardCount) > 0
                  ? segmented_pool_detail::normalizeShardCount(
                        effectiveInitialShardCount(shardCount))
                  : 0)),
          pages_per_segment_base_(compute_min_pages(min_pages_per_segment)),
          growth_factor_(static_cast<float>(growth > 1.0 ? growth : 1.0)),
          huge_page_size_(static_cast<std::uint8_t>(SegmentedObjectPoolTraits<T>::huge_page_size)),
          numa_policy_(static_cast<std::uint8_t>(traitNumaPolicy())) {
        if constexpr (SegmentedObjectPoolTraits<T>::use_huge_pages) {
            auto* arenaSet = segmented_pool_detail::sharedHugePageArenaSet(
                SegmentedObjectPoolTraits<T>::huge_page_size);
            if (arenaSet) {
                huge_arena_set_.store(arenaSet, std::memory_order_release);
            }
        }
    }

    // Configured maximum shard limit (kShards ceiling) for this pool.
    std::size_t shardCount() const noexcept {
        if (!shardCtrl_) return 1;
        return maxShardLimit();
    }

    // Number of shards actually materialized on demand due to contention so far.
    std::size_t activeShardCount() const noexcept {
        if (!shardCtrl_) return 0;
        return shardCtrl_->activeShards.load(std::memory_order_acquire);
    }

    // Dynamically adjusts shard limit for this pool instance (rounded up to a power of two
    // within [1, kMaxShards]; 0 selects recommendedShardCount()). Safe to call concurrently.
    std::size_t setShardCount(std::size_t shardCount) noexcept {
        if (!shardCtrl_) return 1;
        const std::size_t normalized = shardCount == 0
            ? recommendedShardCount()
            : segmented_pool_detail::normalizeShardCount(shardCount);
        shardCtrl_->localMaxShards.store(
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
        block_pool_detail::NumaHugePageArenaSet* arenaSet = nullptr;
        if (enabled) {
            arenaSet = segmented_pool_detail::sharedHugePageArenaSet(size);
            if (!arenaSet) return false;
        }
        applyHugePageConfig(enabled, size, arenaSet);
        return true;
    }

    bool usingHugePages() const noexcept {
        return huge_arena_set_.load(std::memory_order_acquire) != nullptr;
    }

    HugePageSize hugePageSize() const noexcept {
        return static_cast<HugePageSize>(huge_page_size_);
    }

    ~SegmentedObjectPool() { clear(); }
    SegmentedObjectPool(const SegmentedObjectPool&) = delete;
    SegmentedObjectPool& operator=(const SegmentedObjectPool&) = delete;

    template <class... Args>
    T* allocate(Args&&... args) {
        auto* slot = takeSlot();
        try {
            auto* object = new (slot) T(std::forward<Args>(args)...);
            object->mark_in_use();
            return object;
        } catch (...) {
            if (auto* victim = returnSlot(slot)) destroySegment(victim);
            throw;
        }
    }

    void deallocate(T* object) noexcept {
        if (!object) return;
        object->~T();
        if (auto* victim = returnSlot(object)) destroySegment(victim);
    }

    T* allocate_storage() {
        return static_cast<T*>(takeSlot());
    }

    void deallocate_storage(T* slot) noexcept {
        if (!slot) return;
        if (auto* victim = returnSlot(slot)) destroySegment(victim);
    }

    // Raw slots let allocate_shared construct and destroy its control block
    // outside the pool lock, including callbacks that may re-enter this pool.
    T* atomic_allocate_storage() {
        if (!shardCtrl_) {
            LockGuard g(lock_);
            return static_cast<T*>(takeSlot());
        }
        const auto& context = bh_pool::poolThreadContext();
        const auto mode = shardCtrl_->useTlsCache && context.bound
            ? bh_pool::poolLocalityMode() : bh_pool::PoolLocalityMode::Legacy;
        if (mode != bh_pool::PoolLocalityMode::Legacy) {
            if (mode == bh_pool::PoolLocalityMode::LocalCache) {
                auto* owner = LocalCache::owner(this, &returnCached, context.localShardId);
                if (owner) {
                    void* slot = nullptr;
                    // The owner already pins this lane. Resolve its shared
                    // shard only on refill or when collecting diagnostics.
                    if (LocalCache::pop(owner, 0, slot)) {
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
                        return recordLocalAllocation(localShard(context), slot);
#else
                        return static_cast<T*>(slot);
#endif
                    }
                    auto* shard = localShard(context);
                    if (!shard->lock.try_lock()) {
                        if (auto* borrowed = tryBorrow(context)) return borrowed;
                        shard->lock.lock();
                    }
                    LockGuard g(shard->lock, SmartLock::adopt);
                    typename LocalCache::Reservation reservation{owner, 0};
                    for (std::size_t i = 0; i < LocalCache::refill(0); ++i) {
                        void* reserved = takeSlotFromShard(*shard);
                        setSlotOwner(reserved, reinterpret_cast<std::uintptr_t>(owner));
                        reservation.push(reserved);
                    }
                    (void)LocalCache::pop(owner, 0, slot);
                    return recordLocalAllocation(shard, slot);
                }
            }
            Shard* shard = localShard(context);
            if (!shard->lock.try_lock()) {
                if (auto* borrowed = tryBorrow(context)) return borrowed;
                shard->lock.lock();
            }
            LockGuard g(shard->lock, SmartLock::adopt);
            void* slot = takeSlotFromShard(*shard);
            // Direct topology allocations have no cache owner. Record the
            // original CPU even if the freeing thread changes mode or unbinds.
            setSlotOwner(slot, (shard->ownerShard << 1) | 1);
            return recordLocalAllocation(shard, slot);
        }
        if (shardCtrl_->useTlsCache) {
            auto& cache = tlsCache();
            const std::uint32_t epoch = shardCtrl_->clearEpoch.load(std::memory_order_acquire);
            if (cache.epoch != epoch) {
                cache.count = 0;
                cache.epoch = epoch;
            }
            if (cache.count > 0) {
                return static_cast<T*>(cache.slots[--cache.count]);
            }
            cache.owner = this;
            cache.epoch = epoch;
            refillTlsCache(cache);
            if (cache.count > 0) {
                return static_cast<T*>(cache.slots[--cache.count]);
            }
        }
        return static_cast<T*>(atomicTakeFromShards());
    }

    void atomic_deallocate_storage(T* slot) noexcept {
        if (!slot) return;
        if (!shardCtrl_) {
            Segment* victim = nullptr;
            {
                LockGuard g(lock_);
                victim = returnSlot(slot);
            }
            if (victim) destroySegment(victim);
            return;
        }
        if (shardCtrl_->useTlsCache) {
            const auto tag = slotOwner(slot);
            if (tag & 1) {
                returnLocalSlot(slot, tag >> 1, false);
                return;
            }
#ifdef BH_POOL_EXPERIMENTAL_UNBOUND
            // Every slot leaving a singleton shard has a tag, including
            // index zero. Non-singleton pools never enter this branch.
            assert(tag != 0);
            if (!(tag & kLegacyTag)) {
#else
            if (tag) {
#endif
                auto* owner = reinterpret_cast<typename LocalCache::Owner*>(tag);
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
                auto* local = shardCtrl_->localShards.load(std::memory_order_acquire);
                auto* shard = local->slots[owner->shard].load(std::memory_order_acquire);
                const auto& context = bh_pool::poolThreadContext();
                shard->counters.releases.fetch_add(1, std::memory_order_relaxed);
                if (owner != LocalCache::current() &&
                    (!context.bound || context.localShardId != owner->shard))
                    shard->counters.remoteFrees.fetch_add(1, std::memory_order_relaxed);
#endif
                LocalCache::recycle(owner, 0, slot);
                return;
            }
#ifdef BH_POOL_EXPERIMENTAL_UNBOUND
            // Legacy slots stay in the unbound TLS stack until overflow or exit.
#else
            // Zero denotes legacy storage, even in a mixed-mode process.
#endif
            auto& cache = tlsCache();
            const std::uint32_t epoch = shardCtrl_->clearEpoch.load(std::memory_order_acquire);
            if (cache.epoch != epoch) {
                cache.count = 0;
                cache.epoch = epoch;
            }
            cache.owner = this;
            if (cache.count < kTlsMax) {
                cache.slots[cache.count++] = slot;
                return;
            }
            flushTlsBatch(cache, kTlsBatch);
            cache.slots[cache.count++] = slot;
            return;
        }
        atomicReturnToShards(slot);
    }

    // =============================================================
    // 🔒 线程安全 API（L2 分片锁 + L3 全局单例 TLS 批量栈）
    // Construct and destroy outside the pool lock to avoid re-entrancy deadlocks.
    // =============================================================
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

    void flushCurrentPoolCache() noexcept { LocalCache::flushCurrent(this); }

#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
    std::vector<bh_pool::PoolShardSample> localityStats() const {
        std::vector<bh_pool::PoolShardSample> result;
        if (shardCtrl_) forEachLocalShard([&](Shard* s) {
            result.push_back(s->counters.sample(s->ownerCluster));
        });
        return result;
    }
#endif

    void setReclaimPolicy(const PoolReclaimPolicy& policy) noexcept {
        LockGuard g(lock_);
        policy_ = policy;
        if (shardCtrl_) {
            shardCtrl_->autoReclaimMaxIdle.store(policy.maxIdleSegments, std::memory_order_relaxed);
            shardCtrl_->autoReclaimEnabled.store(policy.autoReclaimOnRelease, std::memory_order_release);
        }
    }

    PoolReclaimPolicy reclaimPolicy() const noexcept {
        LockGuard g(lock_);
        return policy_;
    }

    PoolStats stats() const noexcept {
        PoolStats out;
        out.liveObjects = live_count_;
        out.totalSegments = static_cast<std::uint32_t>(sortedSegments_.size());
        out.emptySegments = empty_count_;
        out.reclaimedSegments = reclaimed_segments_;
        out.reclaimedBytes = reclaimed_bytes_;
        for (const Segment* seg : sortedSegments_) out.reservedBytes += seg->storageBytes;
        if (shardCtrl_) {
            const std::size_t upper = shardCtrl_->activeShards.load(std::memory_order_acquire);
            for (std::size_t s = 0; s < upper; ++s) {
                const auto* shard = shardCtrl_->shards[s].load(std::memory_order_acquire);
                if (!shard) continue;
                out.liveObjects += shard->liveCount;
                out.totalSegments += static_cast<std::uint32_t>(shard->sortedSegments.size());
                out.emptySegments += shard->emptyCount;
                out.reclaimedSegments += shard->reclaimedSegments;
                out.reclaimedBytes += shard->reclaimedBytes;
                for (const Segment* seg : shard->sortedSegments) out.reservedBytes += seg->storageBytes;
            }
            forEachLocalShard([&](Shard* shard) {
                out.liveObjects += shard->liveCount;
                out.totalSegments += static_cast<std::uint32_t>(shard->sortedSegments.size());
                out.emptySegments += shard->emptyCount;
                out.reclaimedSegments += shard->reclaimedSegments;
                out.reclaimedBytes += shard->reclaimedBytes;
                for (const Segment* seg : shard->sortedSegments) out.reservedBytes += seg->storageBytes;
            });
        }
        return out;
    }

    PoolStats atomic_stats() noexcept {
        PoolStats out;
        {
            LockGuard g(lock_);
            out.liveObjects += live_count_;
            out.totalSegments += static_cast<std::uint32_t>(sortedSegments_.size());
            out.emptySegments += empty_count_;
            out.reclaimedSegments += reclaimed_segments_;
            out.reclaimedBytes += reclaimed_bytes_;
            for (const Segment* seg : sortedSegments_) out.reservedBytes += seg->storageBytes;
        }
        if (shardCtrl_) {
            const std::size_t upper = shardCtrl_->activeShards.load(std::memory_order_acquire);
            for (std::size_t s = 0; s < upper; ++s) {
                auto* shard = shardCtrl_->shards[s].load(std::memory_order_acquire);
                if (!shard) continue;
                LockGuard sg(shard->lock);
                out.liveObjects += shard->liveCount;
                out.totalSegments += static_cast<std::uint32_t>(shard->sortedSegments.size());
                out.emptySegments += shard->emptyCount;
                out.reclaimedSegments += shard->reclaimedSegments;
                out.reclaimedBytes += shard->reclaimedBytes;
                for (const Segment* seg : shard->sortedSegments) out.reservedBytes += seg->storageBytes;
            }
            forEachLocalShard([&](Shard* shard) {
                LockGuard sg(shard->lock);
                out.liveObjects += shard->liveCount;
                out.totalSegments += static_cast<std::uint32_t>(shard->sortedSegments.size());
                out.emptySegments += shard->emptyCount;
                out.reclaimedSegments += shard->reclaimedSegments;
                out.reclaimedBytes += shard->reclaimedBytes;
                for (const Segment* seg : shard->sortedSegments) out.reservedBytes += seg->storageBytes;
            });
        }
        return out;
    }

    PoolReclaimResult reclaim(std::uint64_t nowMs = poolNowMs()) noexcept {
        return reclaim(nowMs, policy_);
    }

    PoolReclaimResult reclaim(std::uint64_t nowMs, const PoolReclaimPolicy& policy) noexcept {
        PoolReclaimResult result;
        Segment* toDeleteHead = nullptr;
        collectEmptyLocked(nowMs, policy, toDeleteHead, result);
        destroySegmentList(toDeleteHead);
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
        Segment* toDeleteHead = nullptr;
        {
            LockGuard g(lock_);
            collectEmptyLocked(nowMs, policy, toDeleteHead, result);
        }
        if (shardCtrl_) {
            const std::size_t upper = shardCtrl_->activeShards.load(std::memory_order_acquire);
            if (upper > 0) {
                const std::size_t startShard =
                    shardCtrl_->reclaimCursor.fetch_add(1, std::memory_order_relaxed) % upper;
                for (std::size_t offset = 0; offset < upper; ++offset) {
                    if (policy.maxReclaimPerCall > 0 && result.segments >= policy.maxReclaimPerCall) break;
                    auto* shard = shardCtrl_->shards[(startShard + offset) % upper].load(std::memory_order_acquire);
                    if (!shard || shard->segmentCount.load(std::memory_order_acquire) == 0) continue;
                    LockGuard sg(shard->lock);
                    collectEmptyShardLocked(*shard, nowMs, policy, toDeleteHead, result);
                }
            }
            forEachLocalShard([&](Shard* shard) {
                if (policy.maxReclaimPerCall > 0 && result.segments >= policy.maxReclaimPerCall) return;
                LockGuard sg(shard->lock);
                collectEmptyShardLocked(*shard, nowMs, policy, toDeleteHead, result);
            });
        }
        destroySegmentList(toDeleteHead);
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

    // 清空池子 / Clear all memory (only when no live objects remain)
    void clear() noexcept {
        if (shardCtrl_ && shardCtrl_->useTlsCache) LocalCache::flushCurrent(this);
        for (Segment* seg : sortedSegments_) {
            destroySegment(seg);
        }
        sortedSegments_.clear();
        availHead_ = nullptr;
        emptyHead_ = nullptr;
        emptyTail_ = nullptr;
        live_count_ = 0;
        empty_count_ = 0;
        next_pages_hint_ = pages_per_segment_base_;
        if (shardCtrl_) {
            const std::size_t upper = shardCtrl_->activeShards.load(std::memory_order_acquire);
            for (std::size_t s = 0; s < upper; ++s) {
                auto* shard = shardCtrl_->shards[s].load(std::memory_order_acquire);
                if (!shard) continue;
                LockGuard sg(shard->lock);
                for (Segment* seg : shard->sortedSegments) destroySegment(seg);
                shard->sortedSegments.clear();
                shard->segmentCount.store(0, std::memory_order_release);
                shard->availHead = nullptr;
                shard->emptyHead = nullptr;
                shard->emptyTail = nullptr;
                shard->liveCount = 0;
                shard->emptyCount = 0;
                shard->nextPagesHint = pages_per_segment_base_;
            }
            forEachLocalShard([&](Shard* shard) {
                LockGuard sg(shard->lock);
                // Other threads may still hold reserved slots in their local
                // caches. Reclaim only empty segments; their reservations
                // drain on thread exit or an explicit per-thread flush.
                PoolReclaimPolicy allIdle;
                allIdle.keepIdleSegments = 0;
                allIdle.idleCooldownMs = 0;
                allIdle.maxReclaimPerCall = 0;
                Segment* victims = nullptr;
                PoolReclaimResult result;
                collectEmptyShardLocked(*shard, poolNowMs(), allIdle, victims, result);
                destroySegmentList(victims);
            });
            shardCtrl_->clearEpoch.fetch_add(1, std::memory_order_release);
        }
    }

    std::uint32_t live() const noexcept { return live_count_; }
    std::uint32_t segments() const noexcept { return static_cast<std::uint32_t>(sortedSegments_.size()); }
    std::size_t capacity_total() const noexcept {
        std::size_t c = 0;
        for (const Segment* s : sortedSegments_) c += s->capacity;
        return c;
    }

private:
    static constexpr std::size_t kSlotSize =
        ((sizeof(T) > sizeof(void*) ? sizeof(T) : sizeof(void*)) + alignof(T) - 1) &
        ~(alignof(T) - 1);
    static constexpr std::size_t kOwnerPrefix =
        (sizeof(void*) + alignof(T) - 1) & ~(alignof(T) - 1);
    std::size_t slotPrefix() const noexcept {
        return shardCtrl_ && shardCtrl_->useTlsCache ? kOwnerPrefix : 0;
    }
    std::size_t slotStride() const noexcept { return kSlotSize + slotPrefix(); }
#ifdef BH_POOL_EXPERIMENTAL_UNBOUND
    // Prefix: low bits 10 encode a stable legacy shard index, 00 an Owner,
    // zero an unassigned slot. Check odd topology tags before kLegacyTag.
    static constexpr std::uintptr_t kLegacyTag = 2;
    static_assert(alignof(typename LocalCache::Owner) >= 4);
#else
    // Prefix: zero for legacy, aligned Owner pointer for cached slots,
    // odd encoded shard index for uncached topology slots.
    static_assert(alignof(typename LocalCache::Owner) >= 2);
#endif
    static_assert(sizeof(std::uintptr_t) == sizeof(void*));
    static std::uintptr_t slotOwner(void* slot) noexcept {
        std::uintptr_t owner = 0;
        std::memcpy(&owner, static_cast<unsigned char*>(slot) - kOwnerPrefix, sizeof(owner));
        return owner;
    }
    static void setSlotOwner(void* slot, std::uintptr_t owner) noexcept {
        std::memcpy(static_cast<unsigned char*>(slot) - kOwnerPrefix, &owner, sizeof(owner));
    }
    void* initializeSlot(Segment& seg) noexcept {
        auto* base = seg.data + static_cast<std::size_t>(seg.next_uninit++) * slotStride();
        void* slot = base + slotPrefix();
        if (slotPrefix()) setSlotOwner(slot, 0);
        return slot;
    }
    static void returnCached(void* pool, void* slot) noexcept {
        auto* self = static_cast<SegmentedObjectPool*>(pool);
        auto* owner = reinterpret_cast<typename LocalCache::Owner*>(slotOwner(slot));
        self->returnLocalSlot(slot, owner->shard, true);
    }
    void returnLocalSlot(void* slot, std::size_t index, [[maybe_unused]] bool cached) noexcept {
        auto* local = shardCtrl_->localShards.load(std::memory_order_acquire);
        auto* shard = local->slots[index].load(std::memory_order_acquire);
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
        // Cached releases were counted at recycle time.
        if (!cached) {
            shard->counters.releases.fetch_add(1, std::memory_order_relaxed);
            const auto& context = bh_pool::poolThreadContext();
            if (!context.bound || context.localShardId != shard->ownerShard)
                shard->counters.remoteFrees.fetch_add(1, std::memory_order_relaxed);
        }
#endif
        Segment* victim = nullptr;
        {
            LockGuard guard(shard->lock);
            auto* seg = findSegmentIn(shard->sortedSegments, slot);
            setSlotOwner(slot, 0);
            if (seg) victim = returnSlotToShard(*shard, seg, slot);
        }
        if (victim) destroySegment(victim);
    }
    static constexpr std::uint32_t kTlsMax = 32;
    static constexpr std::uint32_t kTlsBatch = 8;

    struct ThreadLocalTag {};

    explicit SegmentedObjectPool(ThreadLocalTag, const Config& config)
        : shardCtrl_(nullptr),
          pages_per_segment_base_(compute_min_pages(config.minPagesPerSegment)),
          growth_factor_(static_cast<float>(config.growth > 1.0 ? config.growth : 1.0)),
          huge_page_size_(static_cast<std::uint8_t>(config.hugePageSize)),
          numa_policy_(static_cast<std::uint8_t>(
              supportsNuma() ? config.numaPolicy : NumaPolicy::Off)) {
        if (config.useHugePages) {
            auto* arenaSet = segmented_pool_detail::sharedHugePageArenaSet(config.hugePageSize);
            if (arenaSet) {
                huge_arena_set_.store(arenaSet, std::memory_order_release);
            }
        }
    }

    // Hot fields packed into the first 64B cache line.
    struct alignas(64) Shard {
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
        bh_pool::PoolShardCounters counters;
#endif
        explicit Shard(std::uint32_t node = 0) noexcept : numaNode(node) {}

        SpinLock lock;
        std::atomic<std::uint32_t> segmentCount{0};
        Segment* availHead = nullptr;
        std::vector<Segment*> sortedSegments;
        Segment* emptyHead = nullptr;
        Segment* emptyTail = nullptr;
        std::uint32_t liveCount = 0;
        std::uint32_t emptyCount = 0;
        std::uint64_t reclaimedBytes = 0;
        std::uint32_t nextPagesHint = 0;
        std::uint32_t reclaimedSegments = 0;
        std::uint32_t numaNode = 0;
        std::size_t ownerCluster = std::numeric_limits<std::size_t>::max();
        std::size_t ownerShard = 0;
    };

    // Separate from the legacy shard limit: one slot per allowed CPU, with
    // stable addresses for the lifetime of the shared pool.
    struct LocalShards {
        explicit LocalShards(std::size_t n)
            : count(n), slots(std::make_unique<std::atomic<Shard*>[]>(n)) {
            for (std::size_t i = 0; i < n; ++i) slots[i].store(nullptr, std::memory_order_relaxed);
        }
        ~LocalShards() {
            for (std::size_t i = 0; i < count; ++i) delete slots[i].load(std::memory_order_relaxed);
        }
        const std::size_t count;
        std::unique_ptr<std::atomic<Shard*>[]> slots;
    };

    struct ShardControl {
        explicit ShardControl(std::size_t localLimit) noexcept
            : localMaxShards(static_cast<std::uint8_t>(localLimit)) {
            for (auto& s : shards) s.store(nullptr, std::memory_order_relaxed);
        }

        ~ShardControl() {
            const std::size_t n = activeShards.load(std::memory_order_acquire);
            for (std::size_t i = 0; i < n; ++i) {
                delete shards[i].load(std::memory_order_relaxed);
            }
            delete localShards.load(std::memory_order_relaxed);
        }

        std::array<std::atomic<Shard*>, kMaxShards> shards{};
        std::atomic<LocalShards*> localShards{nullptr};
        std::atomic<std::uint32_t> clearEpoch{0};
        std::atomic<std::uint32_t> autoReclaimMaxIdle{32};
        std::atomic<std::uint8_t> activeShards{0};
        std::atomic<std::uint8_t> localMaxShards{0};  // 0 -> follow global default
        std::atomic<std::uint8_t> reclaimCursor{0};
        std::atomic<bool> autoReclaimEnabled{true};
        bool useTlsCache = false;
        SpinLock growLock;
    };

    struct LockedShard {
        Shard* shard = nullptr;
        std::size_t index = 0;
        LockedShard() = default;
        LockedShard(Shard* s, std::size_t idx) noexcept : shard(s), index(idx) {}
        ~LockedShard() {
            if (shard) shard->lock.unlock();
        }
        LockedShard(const LockedShard&) = delete;
        LockedShard& operator=(const LockedShard&) = delete;
        LockedShard(LockedShard&& o) noexcept : shard(o.shard), index(o.index) { o.shard = nullptr; }
    };

    static constexpr std::size_t effectiveInitialShardCount(std::size_t explicitCount) noexcept {
        return explicitCount > 0 ? explicitCount : traitShardCount();
    }

    void applyShardCountConfig(std::size_t shardCount) noexcept {
        if (!shardCtrl_) return;
        const std::size_t limit = shardCount > 0
            ? segmented_pool_detail::normalizeShardCount(shardCount)
            : 0;
        shardCtrl_->localMaxShards.store(
            static_cast<std::uint8_t>(limit), std::memory_order_release);
    }

    std::size_t maxShardLimit() const noexcept {
        const std::size_t local = shardCtrl_->localMaxShards.load(std::memory_order_relaxed);
        return local > 0 ? local : segmentedObjectPoolGlobalShardCount();
    }

    template<class Fn>
    void forEachLocalShard(Fn&& fn) const noexcept {
        auto* local = shardCtrl_->localShards.load(std::memory_order_acquire);
        if (!local) return;
        for (std::size_t i = 0; i < local->count; ++i)
            if (auto* shard = local->slots[i].load(std::memory_order_acquire)) fn(shard);
    }

    static T* recordLocalAllocation(Shard* shard, void* slot) noexcept {
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
        shard->counters.allocations.fetch_add(1, std::memory_order_relaxed);
#else
        (void)shard;
#endif
        return static_cast<T*>(slot);
    }

    // Borrow one existing slot from a sibling only when the preferred shard
    // is busy. The slot records the actual shard, so its release is synchronous
    // and never depends on the requesting thread's cache lifetime.
    T* tryBorrow(const bh_pool::PoolThreadContext& context) noexcept {
        if (!bh_pool::poolSiblingBorrowing()) return nullptr;
        auto* local = shardCtrl_->localShards.load(std::memory_order_acquire);
        if (!local) return nullptr;
        for (std::size_t i = 0; i < context.siblingCount; ++i) {
            const auto index = context.siblingShards[i];
            if (index >= local->count) continue;
            auto* shard = local->slots[index].load(std::memory_order_acquire);
            if (!shard || shard->ownerCluster != context.clusterIndex || !shard->lock.try_lock()) continue;
            void* slot = nullptr;
            if (shard->availHead) {
                slot = takeSlotFromShard(*shard);
                setSlotOwner(slot, (shard->ownerShard << 1) | 1);
            }
            shard->lock.unlock();
            if (slot) {
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
                shard->counters.borrowedAllocations.fetch_add(1, std::memory_order_relaxed);
#endif
                return recordLocalAllocation(shard, slot);
            }
        }
        return nullptr;
    }

    Shard* localShard(const bh_pool::PoolThreadContext& context) {
        struct Cached { SegmentedObjectPool* pool = nullptr; std::size_t id = 0; Shard* shard = nullptr; };
        thread_local Cached cached;
        if (cached.pool == this && cached.id == context.localShardId) return cached.shard;
        auto& ctrl = *shardCtrl_;
        auto* local = ctrl.localShards.load(std::memory_order_acquire);
        if (!local || context.localShardId >= local->count ||
            !local->slots[context.localShardId].load(std::memory_order_acquire)) {
            LockGuard guard(ctrl.growLock);
            local = ctrl.localShards.load(std::memory_order_relaxed);
            if (!local) {
                local = new LocalShards(context.shardCount);
                ctrl.localShards.store(local, std::memory_order_release);
            }
            if (context.localShardId >= local->count) throw std::invalid_argument("invalid pool shard");
            if (!local->slots[context.localShardId].load(std::memory_order_relaxed)) {
                auto* shard = new Shard(context.numaNode);
                shard->ownerCluster = context.clusterIndex;
                shard->ownerShard = context.localShardId;
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
                shard->counters.attach(context.clusterIndex, 0, typeid(T).name());
#endif
                local->slots[context.localShardId].store(shard, std::memory_order_release);
            }
        }
        auto* shard = local->slots[context.localShardId].load(std::memory_order_acquire);
        cached = {this, context.localShardId, shard};
        return shard;
    }

    struct TlsCache {
        void* slots[kTlsMax]{};
        std::uint32_t count = 0;
        std::uint32_t epoch = 0;
        SegmentedObjectPool* owner = nullptr;
        ~TlsCache() {
            if (owner && owner->shardCtrl_ && count > 0 &&
                epoch == owner->shardCtrl_->clearEpoch.load(std::memory_order_acquire)) {
                owner->flushTlsBatch(*this, count);
            }
        }
    };

    static std::size_t tlsShard() noexcept {
        static std::atomic<std::size_t> next{0};
        thread_local const std::size_t id = next.fetch_add(1, std::memory_order_relaxed);
        return id;
    }

    static std::size_t& tlsPreferredShard() noexcept {
        thread_local std::size_t preferred = 0;
        return preferred;
    }

    static TlsCache& tlsCache() noexcept {
        thread_local TlsCache cache;
        return cache;
    }

    // Contention-driven lazy shard acquisition (NUMA-affinity aware on multi-NUMA hosts):
    // 1. Try-lock this thread's sticky preferred shard (must match local NUMA node when NUMA is active).
    // 2. On contention, probe other active shards (matching local NUMA node when NUMA is active)
    //    with try_lock and migrate sticky affinity.
    // 3. Only when all matching active shards are busy (or none exist yet) and active < limit,
    //    lazily materialize a new Shard bound to the current core's NUMA node.
    // 4. Once at limit and all matching shards are busy, block on a matching shard (or fallback).
    LockedShard acquireShardForAlloc() {
        auto& ctrl = *shardCtrl_;
        const std::size_t limit = maxShardLimit();
        const NumaPolicy policy = numaPolicy();
        const bool numaActive = (policy != NumaPolicy::Off) && multi_platforms::has_multiple_numa_nodes();
        const std::uint16_t myNode = numaActive
            ? static_cast<std::uint16_t>(multi_platforms::current_numa_node())
            : std::uint16_t{0};
        std::size_t& preferred = tlsPreferredShard();
        std::size_t active = ctrl.activeShards.load(std::memory_order_acquire);

        if (active > 0) {
            const std::size_t span = std::min(active, limit);
            const std::size_t start = preferred < span ? preferred : (tlsShard() % span);
            if (auto* s = ctrl.shards[start].load(std::memory_order_acquire);
                s && (!numaActive || s->numaNode == myNode) && s->lock.try_lock()) {
                preferred = start;
                return LockedShard(s, start);
            }
            for (std::size_t offset = 1; offset < span; ++offset) {
                const std::size_t idx = (start + offset) % span;
                if (auto* s = ctrl.shards[idx].load(std::memory_order_acquire);
                    s && (!numaActive || s->numaNode == myNode) && s->lock.try_lock()) {
                    preferred = idx;
                    return LockedShard(s, idx);
                }
            }
        }

        if (active < limit) {
            LockGuard gg(ctrl.growLock);
            active = ctrl.activeShards.load(std::memory_order_acquire);
            if (active < limit) {
                Shard* created = new Shard(myNode);
                created->lock.lock();
                ctrl.shards[active].store(created, std::memory_order_release);
                ctrl.activeShards.store(
                    static_cast<std::uint8_t>(active + 1), std::memory_order_release);
                preferred = active;
                return LockedShard(created, active);
            }
        }

        const std::size_t span = std::min(
            static_cast<std::size_t>(ctrl.activeShards.load(std::memory_order_acquire)), limit);
        std::size_t fallback = preferred < span ? preferred : (tlsShard() % span);
        if (numaActive) {
            auto* cur = ctrl.shards[fallback].load(std::memory_order_acquire);
            if (!cur || cur->numaNode != myNode) {
                for (std::size_t offset = 0; offset < span; ++offset) {
                    const std::size_t idx = (fallback + offset) % span;
                    if (auto* s = ctrl.shards[idx].load(std::memory_order_acquire);
                        s && s->numaNode == myNode) {
                        fallback = idx;
                        break;
                    }
                }
            }
        }
        Shard* s = ctrl.shards[fallback].load(std::memory_order_acquire);
        s->lock.lock();
        preferred = fallback;
        return LockedShard(s, fallback);
    }

#ifdef BH_POOL_EXPERIMENTAL_UNBOUND
    void refillTlsCache(TlsCache& cache) {
        auto locked = acquireShardForAlloc();
        while (cache.count < kTlsBatch) {
            auto* slot = takeSlotFromShard(*locked.shard);
            setSlotOwner(slot, (locked.index << 2) | kLegacyTag);
            cache.slots[cache.count++] = slot;
        }
    }

    // Legacy shards remain allocated for the singleton lifetime. The original
    // index survives TLS transfer and changes to the active allocation limit.
    void flushTlsBatch(TlsCache& cache, std::uint32_t n) noexcept {
        const auto end = cache.count - std::min(n, cache.count);
        Segment* victims = nullptr;
        while (cache.count > end) {
            const auto tag = slotOwner(cache.slots[cache.count - 1]);
            assert((tag & 3) == kLegacyTag && (tag >> 2) < kMaxShards);
            auto* shard = shardCtrl_->shards[tag >> 2].load(std::memory_order_acquire);
            // Avoid starting the spin timer for an uncontended batch.
            if (!shard->lock.try_lock()) shard->lock.lock();
            LockGuard guard(shard->lock, SmartLock::adopt);
            do {
                void* slot = cache.slots[--cache.count];
                auto* seg = findSegmentIn(shard->sortedSegments, slot);
                assert(seg);
                if (auto* victim = returnSlotToShard(*shard, seg, slot)) {
                    victim->reclaimNext = victims;
                    victims = victim;
                }
            } while (cache.count > end && slotOwner(cache.slots[cache.count - 1]) == tag);
        }
        destroySegmentList(victims);
    }

#else
    void refillTlsCache(TlsCache& cache) {
        auto locked = acquireShardForAlloc();
        while (cache.count < kTlsBatch) {
            cache.slots[cache.count++] = takeSlotFromShard(*locked.shard);
        }
    }

    static std::size_t& tlsLastReturnShard() noexcept {
        thread_local std::size_t last = 0;
        return last;
    }

    void flushTlsBatch(TlsCache& cache, std::uint32_t n) noexcept {
        auto& ctrl = *shardCtrl_;
        const std::uint32_t count = std::min(n, cache.count);
        Segment* victimsHead = nullptr;
        std::size_t& hintShard = tlsLastReturnShard();
        const std::size_t active = ctrl.activeShards.load(std::memory_order_acquire);
        const std::size_t prefRaw = tlsPreferredShard();
        const std::size_t preferred = active > 0 ? (prefRaw < active ? prefRaw : 0) : 0;
        std::uint32_t i = 0;
        while (i < count) {
            const std::size_t first = (active > 0 && hintShard < active) ? hintShard : preferred;
            if (active > 0) {
                if (auto* shard = ctrl.shards[first].load(std::memory_order_acquire);
                    shard && shard->segmentCount.load(std::memory_order_acquire) > 0) {
                    LockGuard sg(shard->lock);
                    while (i < count) {
                        void* slot = cache.slots[cache.count - 1];
                        auto* seg = findSegmentIn(shard->sortedSegments, slot);
                        if (!seg) break;
                        --cache.count;
                        ++i;
                        if (auto* victim = returnSlotToShard(*shard, seg, slot)) {
                            victim->reclaimNext = victimsHead;
                            victimsHead = victim;
                        }
                    }
                }
            }
            if (i >= count) break;
            void* slot = cache.slots[--cache.count];
            ++i;
            Segment* victim = nullptr;
            bool returned = false;
            if (active > 0 && preferred != first) {
                if (auto* shard = ctrl.shards[preferred].load(std::memory_order_acquire);
                    shard && shard->segmentCount.load(std::memory_order_acquire) > 0) {
                    LockGuard sg(shard->lock);
                    if (auto* seg = findSegmentIn(shard->sortedSegments, slot)) {
                        victim = returnSlotToShard(*shard, seg, slot);
                        hintShard = preferred;
                        returned = true;
                    }
                }
            }
            if (!returned) {
                const std::size_t upper = ctrl.activeShards.load(std::memory_order_acquire);
                for (std::size_t s = 0; s < upper; ++s) {
                    if (s == first || s == preferred) continue;
                    auto* shard = ctrl.shards[s].load(std::memory_order_acquire);
                    if (!shard || shard->segmentCount.load(std::memory_order_acquire) == 0) continue;
                    LockGuard sg(shard->lock);
                    if (auto* seg = findSegmentIn(shard->sortedSegments, slot)) {
                        victim = returnSlotToShard(*shard, seg, slot);
                        hintShard = s;
                        returned = true;
                        break;
                    }
                }
            }
            if (!returned) {
                LockGuard g(lock_);
                victim = returnSlot(slot);
            }
            if (victim) {
                victim->reclaimNext = victimsHead;
                victimsHead = victim;
            }
        }
        destroySegmentList(victimsHead);
    }

#endif
    static Segment* findSegmentIn(const std::vector<Segment*>& sorted, void* slot) noexcept {
        const auto* addr = static_cast<const unsigned char*>(slot);
        auto it = std::upper_bound(
            sorted.begin(), sorted.end(), addr,
            [](const unsigned char* a, const Segment* s) { return a < s->data; });
        if (it == sorted.begin()) return nullptr;
        --it;
        Segment* seg = *it;
        if (addr >= seg->data && addr < seg->data + seg->storageBytes) return seg;
        return nullptr;
    }

    static void linkAvailIn(Segment*& head, Segment& seg) noexcept {
        if (seg.inAvailList) return;
        seg.availPrev = nullptr;
        seg.availNext = head;
        if (head) head->availPrev = &seg;
        head = &seg;
        seg.inAvailList = true;
    }

    static void unlinkAvailIn(Segment*& head, Segment& seg) noexcept {
        if (!seg.inAvailList) return;
        if (seg.availPrev) seg.availPrev->availNext = seg.availNext;
        else head = seg.availNext;
        if (seg.availNext) seg.availNext->availPrev = seg.availPrev;
        seg.availPrev = nullptr;
        seg.availNext = nullptr;
        seg.inAvailList = false;
    }

    static void linkEmptyIn(Segment*& head, Segment*& tail, std::uint32_t& count,
                            Segment& seg, std::uint64_t nowMs) noexcept {
        if (seg.inEmptyList) return;
        seg.becameEmptyMs = nowMs;
        seg.emptyPrev = tail;
        seg.emptyNext = nullptr;
        if (tail) tail->emptyNext = &seg;
        else head = &seg;
        tail = &seg;
        seg.inEmptyList = true;
        ++count;
    }

    static void unlinkEmptyIn(Segment*& head, Segment*& tail, std::uint32_t& count,
                              Segment& seg) noexcept {
        if (!seg.inEmptyList) return;
        if (seg.emptyPrev) seg.emptyPrev->emptyNext = seg.emptyNext;
        else head = seg.emptyNext;
        if (seg.emptyNext) seg.emptyNext->emptyPrev = seg.emptyPrev;
        else tail = seg.emptyPrev;
        seg.emptyPrev = nullptr;
        seg.emptyNext = nullptr;
        seg.inEmptyList = false;
        if (count > 0) --count;
    }

    static void removeFromSortedIn(std::vector<Segment*>& sorted, Segment* seg) noexcept {
        auto it = std::lower_bound(
            sorted.begin(), sorted.end(), seg->data,
            [](const Segment* s, const unsigned char* addr) { return s->data < addr; });
        if (it != sorted.end() && *it == seg) sorted.erase(it);
    }

    Segment* allocateSegmentLocked(std::vector<Segment*>& sorted,
                                   std::uint32_t& nextPagesHint,
                                   std::uint32_t numaNode) {
        const std::size_t pageSize = segmented_pool_detail::osPageSize();
        const std::size_t basePages = pages_per_segment_base_;
        std::size_t nextPages = basePages;
        if (!sorted.empty() && growth_factor_ > 1.0f) {
            if (nextPagesHint == 0) nextPagesHint = pages_per_segment_base_;
            double target = static_cast<double>(nextPagesHint) * static_cast<double>(growth_factor_);
            constexpr double maxU32 = static_cast<double>(std::numeric_limits<std::uint32_t>::max());
            std::size_t pages = target >= maxU32
                ? std::numeric_limits<std::uint32_t>::max()
                : static_cast<std::size_t>(target);
            if (pages < nextPagesHint) pages = nextPagesHint;
            if (pages < basePages) pages = basePages;
            std::size_t rem = pages % basePages;
            if (rem && pages <= std::numeric_limits<std::uint32_t>::max() - (basePages - rem)) {
                pages += (basePages - rem);
            }
            nextPages = pages;
        }
        if (nextPages > std::numeric_limits<std::size_t>::max() / pageSize) {
            throw std::bad_alloc();
        }
        const std::size_t seg_bytes = nextPages * pageSize;
        const auto capacity = static_cast<std::uint32_t>(seg_bytes / slotStride());
        const NumaPolicy policy = numaPolicy();
        Segment* seg = nullptr;
        auto* arenaSet = huge_arena_set_.load(std::memory_order_acquire);
        if (arenaSet && alignof(T) <= pageSize) {
            if (auto* arena = arenaSet->arenaFor(numaNode, policy)) {
                auto extent = arena->allocate(seg_bytes);
                seg = new Segment(std::move(extent), capacity, seg_bytes);
            }
        }
        if (!seg && policy != NumaPolicy::Off && alignof(T) <= pageSize) {
            if (auto* mapped = static_cast<unsigned char*>(
                    multi_platforms::numa_alloc_pages(seg_bytes, numaNode, policy))) {
                try {
                    seg = new Segment(mapped, capacity, seg_bytes, true);
                } catch (...) {
                    multi_platforms::numa_free_pages(mapped, seg_bytes);
                    throw;
                }
            }
        }
        if (!seg) {
            unsigned char* raw = static_cast<unsigned char*>(allocateStorage(seg_bytes));
            try {
                seg = new Segment(raw, capacity, seg_bytes, false);
            } catch (...) {
                freeStorage(raw);
                throw;
            }
        }
        try {
            auto pos = std::lower_bound(
                sorted.begin(), sorted.end(), seg->data,
                [](const Segment* s, const unsigned char* addr) { return s->data < addr; });
            sorted.insert(pos, seg);
        } catch (...) {
            destroySegment(seg);
            throw;
        }
        nextPagesHint = static_cast<std::uint32_t>(nextPages);
        return seg;
    }

    void* takeSlotFromShard(Shard& shard) {
        if (!shard.availHead) {
            Segment* seg = allocateSegmentLocked(
                shard.sortedSegments, shard.nextPagesHint, shard.numaNode);
            shard.segmentCount.store(
                static_cast<std::uint32_t>(shard.sortedSegments.size()),
                std::memory_order_release);
            linkAvailIn(shard.availHead, *seg);
        }
        Segment& seg = *shard.availHead;
        if (seg.inEmptyList) unlinkEmptyIn(shard.emptyHead, shard.emptyTail, shard.emptyCount, seg);
        void* slot = nullptr;
        if (seg.freeHead) {
            slot = seg.freeHead;
            std::memcpy(&seg.freeHead, slot, sizeof(seg.freeHead));
        } else {
            slot = initializeSlot(seg);
        }
        ++seg.usedCount;
        ++shard.liveCount;
        if (seg.usedCount == seg.capacity) unlinkAvailIn(shard.availHead, seg);
        return slot;
    }

    Segment* returnSlotToShard(Shard& shard, Segment* seg, void* slot) noexcept {
        std::memcpy(slot, &seg->freeHead, sizeof(seg->freeHead));
        seg->freeHead = slot;
        const bool wasFull = (seg->usedCount == seg->capacity);
        if (seg->usedCount > 0) --seg->usedCount;
        if (shard.liveCount > 0) --shard.liveCount;
        if (wasFull) linkAvailIn(shard.availHead, *seg);
        if (seg->usedCount == 0) {
            linkEmptyIn(shard.emptyHead, shard.emptyTail, shard.emptyCount, *seg, poolNowMs());
            const bool autoReclaim = shardCtrl_->autoReclaimEnabled.load(std::memory_order_acquire);
            const std::uint32_t maxIdle = shardCtrl_->autoReclaimMaxIdle.load(std::memory_order_relaxed);
            if (autoReclaim && shard.emptyCount > maxIdle) {
                Segment* victim = shard.emptyHead;
                if (victim && victim->usedCount == 0) {
                    unlinkEmptyIn(shard.emptyHead, shard.emptyTail, shard.emptyCount, *victim);
                    unlinkAvailIn(shard.availHead, *victim);
                    removeFromSortedIn(shard.sortedSegments, victim);
                    shard.segmentCount.store(
                        static_cast<std::uint32_t>(shard.sortedSegments.size()),
                        std::memory_order_release);
                    ++shard.reclaimedSegments;
                    shard.reclaimedBytes += victim->storageBytes;
                    return victim;
                }
            }
        }
        return nullptr;
    }

    void collectEmptyShardLocked(Shard& shard,
                                 std::uint64_t nowMs,
                                 const PoolReclaimPolicy& policy,
                                 Segment*& toDeleteHead,
                                 PoolReclaimResult& result) noexcept {
        Segment* seg = shard.emptyHead;
        while (seg && shard.emptyCount > policy.keepIdleSegments) {
            if (policy.maxReclaimPerCall > 0 && result.segments >= policy.maxReclaimPerCall) break;
            Segment* next = seg->emptyNext;
            if (seg->usedCount != 0) {
                unlinkEmptyIn(shard.emptyHead, shard.emptyTail, shard.emptyCount, *seg);
                seg = next;
                continue;
            }
            if (policy.idleCooldownMs > 0 &&
                (nowMs < seg->becameEmptyMs || nowMs - seg->becameEmptyMs < policy.idleCooldownMs)) {
                break;
            }
            unlinkEmptyIn(shard.emptyHead, shard.emptyTail, shard.emptyCount, *seg);
            unlinkAvailIn(shard.availHead, *seg);
            removeFromSortedIn(shard.sortedSegments, seg);
            shard.segmentCount.store(
                static_cast<std::uint32_t>(shard.sortedSegments.size()),
                std::memory_order_release);
            ++shard.reclaimedSegments;
            shard.reclaimedBytes += seg->storageBytes;
            ++result.segments;
            result.bytes += seg->storageBytes;
            seg->reclaimNext = toDeleteHead;
            toDeleteHead = seg;
            seg = next;
        }
    }

    void* atomicTakeFromShards() {
        auto locked = acquireShardForAlloc();
        return takeSlotFromShard(*locked.shard);
    }

    void atomicReturnToShards(void* slot) noexcept {
        auto& ctrl = *shardCtrl_;
        const std::size_t active = ctrl.activeShards.load(std::memory_order_acquire);
        const std::size_t prefRaw = tlsPreferredShard();
        const std::size_t preferred = active > 0 ? (prefRaw < active ? prefRaw : 0) : 0;
        Segment* victim = nullptr;
        if (active > 0) {
            if (auto* shard = ctrl.shards[preferred].load(std::memory_order_acquire);
                shard && shard->segmentCount.load(std::memory_order_acquire) > 0) {
                LockGuard sg(shard->lock);
                if (auto* seg = findSegmentIn(shard->sortedSegments, slot)) {
                    victim = returnSlotToShard(*shard, seg, slot);
                    if (victim) {
                        goto done;
                    }
                    return;
                }
            }
            const std::size_t upper = ctrl.activeShards.load(std::memory_order_acquire);
            for (std::size_t s = 0; s < upper; ++s) {
                if (s == preferred) continue;
                auto* shard = ctrl.shards[s].load(std::memory_order_acquire);
                if (!shard || shard->segmentCount.load(std::memory_order_acquire) == 0) continue;
                LockGuard sg(shard->lock);
                if (auto* seg = findSegmentIn(shard->sortedSegments, slot)) {
                    victim = returnSlotToShard(*shard, seg, slot);
                    goto done;
                }
            }
        }
        {
            LockGuard g(lock_);
            victim = returnSlot(slot);
        }
    done:
        if (victim) destroySegment(victim);
    }

    static void destroySegmentList(Segment* head) noexcept {
        while (head) {
            Segment* next = head->reclaimNext;
            head->reclaimNext = nullptr;
            destroySegment(head);
            head = next;
        }
    }

    static void destroySegment(Segment* seg) noexcept {
        if (!seg) return;
        if (seg->heap_data) {
            if (seg->numaMapped) {
                multi_platforms::numa_free_pages(seg->heap_data, seg->storageBytes);
            } else {
                freeStorage(seg->heap_data);
            }
            seg->heap_data = nullptr;
        }
        seg->data = nullptr;
        delete seg;
    }

    void linkAvail(Segment& seg) noexcept {
        if (seg.inAvailList) return;
        seg.availPrev = nullptr;
        seg.availNext = availHead_;
        if (availHead_) availHead_->availPrev = &seg;
        availHead_ = &seg;
        seg.inAvailList = true;
    }

    void unlinkAvail(Segment& seg) noexcept {
        if (!seg.inAvailList) return;
        if (seg.availPrev) seg.availPrev->availNext = seg.availNext;
        else availHead_ = seg.availNext;
        if (seg.availNext) seg.availNext->availPrev = seg.availPrev;
        seg.availPrev = nullptr;
        seg.availNext = nullptr;
        seg.inAvailList = false;
    }

    void linkEmpty(Segment& seg, std::uint64_t nowMs) noexcept {
        if (seg.inEmptyList) return;
        seg.becameEmptyMs = nowMs;
        seg.emptyPrev = emptyTail_;
        seg.emptyNext = nullptr;
        if (emptyTail_) emptyTail_->emptyNext = &seg;
        else emptyHead_ = &seg;
        emptyTail_ = &seg;
        seg.inEmptyList = true;
        ++empty_count_;
    }

    void unlinkEmpty(Segment& seg) noexcept {
        if (!seg.inEmptyList) return;
        // Frequent last-free / first-reuse cycle. The sole entry has no neighbours.
        if (empty_count_ == 1) {
            emptyHead_ = emptyTail_ = nullptr;
            empty_count_ = 0;
            seg.inEmptyList = false;
            return;
        }
        if (seg.emptyPrev) seg.emptyPrev->emptyNext = seg.emptyNext;
        else emptyHead_ = seg.emptyNext;
        if (seg.emptyNext) seg.emptyNext->emptyPrev = seg.emptyPrev;
        else emptyTail_ = seg.emptyPrev;
        seg.emptyPrev = nullptr;
        seg.emptyNext = nullptr;
        seg.inEmptyList = false;
        if (empty_count_ > 0) --empty_count_;
    }

    void removeFromSorted(Segment* seg) noexcept {
        auto it = std::lower_bound(
            sortedSegments_.begin(), sortedSegments_.end(), seg->data,
            [](const Segment* s, const unsigned char* addr) { return s->data < addr; });
        if (it != sortedSegments_.end() && *it == seg) {
            sortedSegments_.erase(it);
        }
    }

    Segment* findSegment(void* slot) const noexcept {
        const auto* addr = static_cast<const unsigned char*>(slot);
        if (sortedSegments_.size() == 1) {
            auto* seg = sortedSegments_.front();
            return addr >= seg->data && addr < seg->data + seg->storageBytes ? seg : nullptr;
        }
        auto it = std::upper_bound(
            sortedSegments_.begin(), sortedSegments_.end(), addr,
            [](const unsigned char* a, const Segment* s) { return a < s->data; });
        if (it == sortedSegments_.begin()) return nullptr;
        --it;
        Segment* seg = *it;
        if (addr >= seg->data && addr < seg->data + seg->storageBytes) return seg;
        return nullptr;
    }

    void collectEmptyLocked(std::uint64_t nowMs,
                            const PoolReclaimPolicy& policy,
                            Segment*& toDeleteHead,
                            PoolReclaimResult& result) noexcept {
        Segment* seg = emptyHead_;
        while (seg && empty_count_ > policy.keepIdleSegments) {
            if (policy.maxReclaimPerCall > 0 && result.segments >= policy.maxReclaimPerCall) {
                break;
            }
            Segment* next = seg->emptyNext;
            if (seg->usedCount != 0) {
                unlinkEmpty(*seg);
                seg = next;
                continue;
            }
            if (policy.idleCooldownMs > 0 &&
                (nowMs < seg->becameEmptyMs || nowMs - seg->becameEmptyMs < policy.idleCooldownMs)) {
                break;
            }
            unlinkEmpty(*seg);
            unlinkAvail(*seg);
            removeFromSorted(seg);
            ++reclaimed_segments_;
            reclaimed_bytes_ += seg->storageBytes;
            ++result.segments;
            result.bytes += seg->storageBytes;
            seg->reclaimNext = toDeleteHead;
            toDeleteHead = seg;
            seg = next;
        }
    }

    // 分配和回收操作的具体实现
    // The specific implementation of allocation and recycling operations

    void* takeSlot() {
        if (!availHead_) add_segment_();
        Segment& seg = *availHead_;
        if (seg.inEmptyList) unlinkEmpty(seg);
        void* slot = nullptr;
        if (seg.freeHead) {
            slot = seg.freeHead;
            std::memcpy(&seg.freeHead, slot, sizeof(seg.freeHead));
        } else {
            slot = initializeSlot(seg);
        }
        ++seg.usedCount;
        ++live_count_;
        if (seg.usedCount == seg.capacity) unlinkAvail(seg);
        return slot;
    }

    Segment* returnSlot(void* slot) noexcept {
        Segment* seg = findSegment(slot);
        if (!seg) return nullptr;
        std::memcpy(slot, &seg->freeHead, sizeof(seg->freeHead));
        seg->freeHead = slot;
        const bool wasFull = (seg->usedCount == seg->capacity);
        if (seg->usedCount > 0) --seg->usedCount;
        if (live_count_ > 0) --live_count_;
        if (wasFull) linkAvail(*seg);
        if (seg->usedCount == 0) {
            linkEmpty(*seg, poolNowMs());
            if (policy_.autoReclaimOnRelease && empty_count_ > policy_.maxIdleSegments) {
                Segment* victim = emptyHead_;
                if (victim && victim->usedCount == 0) {
                    unlinkEmpty(*victim);
                    unlinkAvail(*victim);
                    removeFromSorted(victim);
                    ++reclaimed_segments_;
                    reclaimed_bytes_ += victim->storageBytes;
                    return victim;
                }
            }
        }
        return nullptr;
    }

    static std::uint32_t compute_min_pages(std::size_t requested) noexcept {
        const std::size_t pageSize = segmented_pool_detail::osPageSize();
        const auto maxStride = kSlotSize + kOwnerPrefix;
        const auto needed = maxStride / pageSize + (maxStride % pageSize != 0);
        const std::size_t pages = std::max(needed, requested);
        return static_cast<std::uint32_t>(
            std::min<std::size_t>(pages, std::numeric_limits<std::uint32_t>::max()));
    }

    static void* allocateStorage(std::size_t bytes) {
        if constexpr (alignof(T) > __STDCPP_DEFAULT_NEW_ALIGNMENT__)
            return ::operator new(bytes, std::align_val_t{alignof(T)});
        return ::operator new(bytes);
    }

    static void freeStorage(void* data) noexcept {
        if constexpr (alignof(T) > __STDCPP_DEFAULT_NEW_ALIGNMENT__)
            ::operator delete(data, std::align_val_t{alignof(T)});
        else
            ::operator delete(data);
    }

    void add_segment_() {
        const std::uint32_t numaNode = (numaPolicy() != NumaPolicy::Off)
            ? multi_platforms::current_numa_node()
            : 0u;
        Segment* seg = allocateSegmentLocked(sortedSegments_, next_pages_hint_, numaNode);
        linkAvail(*seg);
    }

    struct TypeConfigState {
        SpinLock lock;
        Config config = defaultConfig();
        block_pool_detail::NumaHugePageArenaSet* arenaSet = nullptr;
    };

    static TypeConfigState& typeConfigState() {
        static auto* const state = new TypeConfigState();
        return *state;
    }

    static std::atomic<SegmentedObjectPool*>& globalInstancePtr() noexcept {
        static std::atomic<SegmentedObjectPool*> ptr{nullptr};
        return ptr;
    }

    void applyHugePageConfig(bool enabled, HugePageSize size,
                             block_pool_detail::NumaHugePageArenaSet* arenaSet) noexcept {
        LockGuard g(lock_);
        huge_page_size_ = static_cast<std::uint8_t>(size);
        huge_arena_set_.store(enabled ? arenaSet : nullptr, std::memory_order_release);
    }

private:
    // Cache line 0 (64 bytes): single-thread hot fields + multi-thread shard control pointer.
    Segment* availHead_ = nullptr;
    Segment* emptyHead_ = nullptr;
    Segment* emptyTail_ = nullptr;
    std::vector<Segment*> sortedSegments_;
    std::unique_ptr<ShardControl> shardCtrl_;
    std::uint32_t live_count_ = 0;
    std::uint32_t empty_count_ = 0;

    // Cache line 1 (64 bytes): cold growth/reclaim/config metadata.
    std::atomic<block_pool_detail::NumaHugePageArenaSet*> huge_arena_set_{nullptr};
    std::uint64_t reclaimed_bytes_ = 0;
    PoolReclaimPolicy policy_;
    std::uint32_t pages_per_segment_base_ = 0;
    std::uint32_t next_pages_hint_ = 0;
    float growth_factor_ = 1.0f;
    std::uint32_t reclaimed_segments_ = 0;
    std::uint8_t huge_page_size_ = static_cast<std::uint8_t>(HugePageSize::MiB2);
    std::atomic<std::uint8_t> numa_policy_{
        static_cast<std::uint8_t>(multi_platforms::default_numa_policy())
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

    // 按类型默认作用域（Global 或 ThreadLocal）创建对象
    template <class... Args>
    static Derived* create(Args&&... args) {
        return create_in(SegmentedObjectPool<Derived>::defaultScope(), std::forward<Args>(args)...);
    }

    // 显式指定作用域（Global 或 ThreadLocal）创建对象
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

    // 在当前线程本地池中无锁创建对象
    template <class... Args>
    static Derived* create_local(Args&&... args) {
        auto& localPool = SegmentedObjectPool<Derived>::thread_local_instance();
        auto* obj = localPool.allocate(std::forward<Args>(args)...);
        obj->owner_pool_ = &localPool;
        obj->thread_local_owned_ = true;
        return obj;
    }

    // 线程安全版本的创建方法（始终走 Global 池）/ Thread-safe version of the create method
    template <class... Args>
    static Derived* atomic_create(Args&&... args) {
        auto* obj = SegmentedObjectPool<Derived>::instance().atomic_allocate(std::forward<Args>(args)...);
        obj->owner_pool_ = &SegmentedObjectPool<Derived>::instance();
        obj->thread_local_owned_ = false;
        return obj;
    }

    // 回收至所属池（自动匹配 Global 或 ThreadLocal）
    inline void recycle() {
        this->reset();
        recycled_ = true;
        auto* pool = owner_pool_ ? owner_pool_ : &SegmentedObjectPool<Derived>::instance();
        pool->deallocate(static_cast<Derived*>(this));
    }

    // 线程安全版本的回收方法（ThreadLocal 所属对象则无锁归还至当前线程池）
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
