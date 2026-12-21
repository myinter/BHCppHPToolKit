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
#include <cstring>
#include <limits>
#include <stdexcept>
#include <thread>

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
};

// Specialize per type T to customize huge-page allocation and default pool scope at compile time.
template <class T>
struct SegmentedObjectPoolTraits {
    static constexpr bool use_huge_pages = false;
    static constexpr SegmentedObjectPoolHugePageSize huge_page_size = SegmentedObjectPoolHugePageSize::MiB2;
    static constexpr SegmentedObjectPoolScope default_scope = SegmentedObjectPoolScope::Global;
    static constexpr std::size_t min_pages_per_segment = 0;
    static constexpr double growth_factor = 1.0;
};

namespace segmented_pool_detail {

inline block_pool_detail::HugePageArena* sharedHugePageArena(SegmentedObjectPoolHugePageSize size) {
    if (size != SegmentedObjectPoolHugePageSize::MiB2 &&
        size != SegmentedObjectPoolHugePageSize::GiB1) {
        throw std::invalid_argument("unsupported SegmentedObjectPool huge page size");
    }
    if (!block_pool_detail::hasHugeTLB) {
        return nullptr;
    }
    if (size == SegmentedObjectPoolHugePageSize::MiB2) {
        static auto* const arena2m = new block_pool_detail::HugePageArena(
            static_cast<int>(SegmentedObjectPoolHugePageSize::MiB2));
        return arena2m;
    }
    static auto* const arena1g = new block_pool_detail::HugePageArena(
        static_cast<int>(SegmentedObjectPoolHugePageSize::GiB1));
    return arena1g;
}

} // namespace segmented_pool_detail

// ----------------------------
// SegmentedObjectPool 定义 / Definition
// ----------------------------
template <class T>
class SegmentedObjectPool {
    static_assert(!std::is_abstract<T>::value, "T must be a complete, non-abstract type");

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

        Segment() = default;
        Segment(unsigned char* heap, std::uint32_t cap, std::size_t bytes) noexcept
            : heap_data(heap), data(heap), storageBytes(bytes), capacity(cap) {}
        Segment(block_pool_detail::HugePageExtent ext, std::uint32_t cap, std::size_t bytes) noexcept
            : extent(std::move(ext)), heap_data(nullptr), data(extent.data()), storageBytes(bytes), capacity(cap) {}
        Segment(const Segment&) = delete;
        Segment& operator=(const Segment&) = delete;
    };

    // 用于线程安全场景的自旋锁 Spin lock for thread-safe scenarios
    // 用于确保对象回收的线程安全 Used to ensure thread safety for object recycling
    struct SpinLock {
        std::atomic<bool> flag{false};
        inline void lock() noexcept {
            unsigned spins = 0;
            for (;;) {
                if (!flag.load(std::memory_order_relaxed) &&
                    !flag.exchange(true, std::memory_order_acquire)) {
                    return;
                }
                if (spins < 16) {
                    ++spins;
#if (defined(__x86_64__) || defined(__i386__)) && (defined(__GNUC__) || defined(__clang__))
                    __builtin_ia32_pause();
#elif defined(__aarch64__) && (defined(__GNUC__) || defined(__clang__))
                    asm volatile("yield" ::: "memory");
#endif
                } else {
                    std::this_thread::yield();
                }
            }
        }
        inline void unlock() noexcept {
            flag.store(false, std::memory_order_release);
        }
    };

    // RAII LockGuard for facilitating the use of spin locks
    // 简化自旋锁使用的 RAII LockGuard
    struct LockGuard {
        SpinLock& lock;
        explicit LockGuard(SpinLock& l) : lock(l) { lock.lock(); }
        ~LockGuard() { lock.unlock(); }
    };

public:
    using value_type = T;
    using HugePageSize = SegmentedObjectPoolHugePageSize;
    using Scope = SegmentedObjectPoolScope;
    using Config = SegmentedObjectPoolConfig;

    static constexpr bool supportsHugePages() noexcept {
        return block_pool_detail::hasHugeTLB;
    }

    static Config defaultConfig() noexcept {
        Config cfg;
        cfg.useHugePages = SegmentedObjectPoolTraits<T>::use_huge_pages;
        cfg.hugePageSize = SegmentedObjectPoolTraits<T>::huge_page_size;
        cfg.scope = SegmentedObjectPoolTraits<T>::default_scope;
        cfg.minPagesPerSegment = SegmentedObjectPoolTraits<T>::min_pages_per_segment;
        cfg.growth = SegmentedObjectPoolTraits<T>::growth_factor;
        return cfg;
    }

    // Configure per-type defaults (huge pages, huge page size, and Global/ThreadLocal scope).
    // Returns true if huge pages are active (or not requested), false if huge pages were requested
    // on a platform without HugeTLB support.
    static bool configure(const Config& config) {
        if (config.hugePageSize != HugePageSize::MiB2 &&
            config.hugePageSize != HugePageSize::GiB1) {
            throw std::invalid_argument("unsupported SegmentedObjectPool huge page size");
        }
        Config effective = config;
        block_pool_detail::HugePageArena* arena = nullptr;
        bool hugeOk = true;
        if (effective.useHugePages) {
            arena = segmented_pool_detail::sharedHugePageArena(effective.hugePageSize);
            if (!arena) {
                effective.useHugePages = false;
                hugeOk = false;
            }
        }
        auto& state = typeConfigState();
        LockGuard g(state.lock);
        state.config = effective;
        state.arena = arena;
        // Also update the global singleton if it has already been constructed.
        if (auto* globalPool = globalInstancePtr().load(std::memory_order_acquire)) {
            globalPool->applyHugePageConfig(effective.useHugePages, effective.hugePageSize, arena);
        }
        return hugeOk;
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
            pool->useTlsCache_ = true;
            globalInstancePtr().store(pool, std::memory_order_release);
            return pool;
        }();
        return *inst;
    }

    // Thread-local pool for lock-free per-thread allocation of T.
    // Objects allocated from this pool must be destroyed on the same thread before thread exit.
    inline static SegmentedObjectPool& thread_local_instance() {
        thread_local SegmentedObjectPool inst(currentConfig());
        return inst;
    }

    inline static SegmentedObjectPool& pool(Scope scope) {
        return scope == Scope::ThreadLocal ? thread_local_instance() : instance();
    }

    inline static SegmentedObjectPool& default_instance() {
        return pool(defaultScope());
    }

    explicit SegmentedObjectPool(const Config& config)
        : page_size_(multi_platforms::os_page_size()),
          slot_size_(foudations::round_up(std::max(sizeof(T), sizeof(void*)), alignof(T))),
          pages_per_segment_base_(compute_min_pages(config.minPagesPerSegment)),
          growth_factor_(config.growth > 1.0 ? config.growth : 1.0),
          huge_page_size_(config.hugePageSize) {
        if (config.useHugePages) {
            auto* arena = segmented_pool_detail::sharedHugePageArena(config.hugePageSize);
            if (arena) {
                huge_arena_.store(arena, std::memory_order_release);
            }
        }
    }

    explicit SegmentedObjectPool(std::size_t min_pages_per_segment = 0, double growth = 1.0)
    : page_size_(multi_platforms::os_page_size()),
      slot_size_(foudations::round_up(std::max(sizeof(T), sizeof(void*)), alignof(T))),
      pages_per_segment_base_(compute_min_pages(min_pages_per_segment)),
      growth_factor_(growth > 1.0 ? growth : 1.0),
      huge_page_size_(SegmentedObjectPoolTraits<T>::huge_page_size) {
        if constexpr (SegmentedObjectPoolTraits<T>::use_huge_pages) {
            auto* arena = segmented_pool_detail::sharedHugePageArena(huge_page_size_);
            if (arena) {
                huge_arena_.store(arena, std::memory_order_release);
            }
        }
    }

    bool setHugePages(bool enabled, HugePageSize size = HugePageSize::MiB2) {
        block_pool_detail::HugePageArena* arena = nullptr;
        if (enabled) {
            arena = segmented_pool_detail::sharedHugePageArena(size);
            if (!arena) return false;
        }
        applyHugePageConfig(enabled, size, arena);
        return true;
    }

    bool usingHugePages() const noexcept {
        return huge_arena_.load(std::memory_order_acquire) != nullptr;
    }

    HugePageSize hugePageSize() const noexcept {
        return huge_page_size_;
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
        if (useTlsCache_) {
            auto& cache = tlsCache();
            const std::uint64_t epoch = clearEpoch_.load(std::memory_order_acquire);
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
        return static_cast<T*>(atomicTakeFromShard(tlsShard() & (kShards - 1)));
    }

    void atomic_deallocate_storage(T* slot) noexcept {
        if (!slot) return;
        if (useTlsCache_) {
            auto& cache = tlsCache();
            const std::uint64_t epoch = clearEpoch_.load(std::memory_order_acquire);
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

    void setReclaimPolicy(const PoolReclaimPolicy& policy) noexcept {
        LockGuard g(lock_);
        policy_ = policy;
        for (auto& shard : shards_) {
            LockGuard sg(shard.lock);
            shard.policy = policy;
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
        for (const auto& shard : shards_) {
            out.liveObjects += shard.liveCount;
            out.totalSegments += static_cast<std::uint32_t>(shard.sortedSegments.size());
            out.emptySegments += shard.emptyCount;
            out.reclaimedSegments += shard.reclaimedSegments;
            out.reclaimedBytes += shard.reclaimedBytes;
            for (const Segment* seg : shard.sortedSegments) out.reservedBytes += seg->storageBytes;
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
        for (auto& shard : shards_) {
            LockGuard sg(shard.lock);
            out.liveObjects += shard.liveCount;
            out.totalSegments += static_cast<std::uint32_t>(shard.sortedSegments.size());
            out.emptySegments += shard.emptyCount;
            out.reclaimedSegments += shard.reclaimedSegments;
            out.reclaimedBytes += shard.reclaimedBytes;
            for (const Segment* seg : shard.sortedSegments) out.reservedBytes += seg->storageBytes;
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
        const std::size_t startShard =
            reclaimCursor_.fetch_add(1, std::memory_order_relaxed) & (kShards - 1);
        for (std::size_t offset = 0; offset < kShards; ++offset) {
            if (policy.maxReclaimPerCall > 0 && result.segments >= policy.maxReclaimPerCall) break;
            auto& shard = shards_[(startShard + offset) & (kShards - 1)];
            LockGuard sg(shard.lock);
            collectEmptyShardLocked(shard, nowMs, policy, toDeleteHead, result);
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
        for (auto& shard : shards_) {
            LockGuard sg(shard.lock);
            for (Segment* seg : shard.sortedSegments) destroySegment(seg);
            shard.sortedSegments.clear();
            shard.availHead = nullptr;
            shard.emptyHead = nullptr;
            shard.emptyTail = nullptr;
            shard.liveCount = 0;
            shard.emptyCount = 0;
            shard.nextPagesHint = pages_per_segment_base_;
        }
        clearEpoch_.fetch_add(1, std::memory_order_release);
    }

    std::uint32_t live() const noexcept { return live_count_; }
    std::uint32_t segments() const noexcept { return static_cast<std::uint32_t>(sortedSegments_.size()); }
    std::size_t capacity_total() const noexcept {
        std::size_t c = 0;
        for (const Segment* s : sortedSegments_) c += s->capacity;
        return c;
    }

private:
    static constexpr std::size_t kShards = 8;
    static constexpr std::uint32_t kTlsMax = 32;
    static constexpr std::uint32_t kTlsBatch = 8;

    struct alignas(64) Shard {
        SpinLock lock;
        std::vector<Segment*> sortedSegments;
        Segment* availHead = nullptr;
        Segment* emptyHead = nullptr;
        Segment* emptyTail = nullptr;
        std::size_t nextPagesHint = 0;
        std::uint64_t reclaimedBytes = 0;
        std::uint32_t liveCount = 0;
        std::uint32_t emptyCount = 0;
        std::uint32_t reclaimedSegments = 0;
        PoolReclaimPolicy policy;
    };

    struct TlsCache {
        void* slots[kTlsMax]{};
        std::uint32_t count = 0;
        std::uint64_t epoch = 0;
        SegmentedObjectPool* owner = nullptr;
        ~TlsCache() {
            if (owner && count > 0 &&
                epoch == owner->clearEpoch_.load(std::memory_order_acquire)) {
                owner->flushTlsBatch(*this, count);
            }
        }
    };

    static std::size_t tlsShard() noexcept {
        static std::atomic<std::size_t> next{0};
        thread_local const std::size_t id = next.fetch_add(1, std::memory_order_relaxed);
        return id;
    }

    static TlsCache& tlsCache() noexcept {
        thread_local TlsCache cache;
        return cache;
    }

    void refillTlsCache(TlsCache& cache) {
        const std::size_t shardIdx = tlsShard() & (kShards - 1);
        auto& shard = shards_[shardIdx];
        LockGuard sg(shard.lock);
        while (cache.count < kTlsBatch) {
            cache.slots[cache.count++] = takeSlotFromShard(shard);
        }
    }

    static std::size_t& tlsLastReturnShard() noexcept {
        thread_local std::size_t last = tlsShard() & (kShards - 1);
        return last;
    }

    void flushTlsBatch(TlsCache& cache, std::uint32_t n) noexcept {
        const std::uint32_t count = std::min(n, cache.count);
        Segment* victimsHead = nullptr;
        std::size_t& hintShard = tlsLastReturnShard();
        const std::size_t preferred = tlsShard() & (kShards - 1);
        std::uint32_t i = 0;
        while (i < count) {
            const std::size_t first = hintShard & (kShards - 1);
            {
                auto& shard = shards_[first];
                LockGuard sg(shard.lock);
                while (i < count) {
                    void* slot = cache.slots[cache.count - 1];
                    auto* seg = findSegmentIn(shard.sortedSegments, slot);
                    if (!seg) break;
                    --cache.count;
                    ++i;
                    if (auto* victim = returnSlotToShard(shard, seg, slot)) {
                        victim->reclaimNext = victimsHead;
                        victimsHead = victim;
                    }
                }
            }
            if (i >= count) break;
            void* slot = cache.slots[--cache.count];
            ++i;
            Segment* victim = nullptr;
            bool returned = false;
            if (preferred != first) {
                auto& shard = shards_[preferred];
                LockGuard sg(shard.lock);
                if (auto* seg = findSegmentIn(shard.sortedSegments, slot)) {
                    victim = returnSlotToShard(shard, seg, slot);
                    hintShard = preferred;
                    returned = true;
                }
            }
            if (!returned) {
                for (std::size_t s = 0; s < kShards; ++s) {
                    if (s == first || s == preferred) continue;
                    auto& shard = shards_[s];
                    LockGuard sg(shard.lock);
                    if (auto* seg = findSegmentIn(shard.sortedSegments, slot)) {
                        victim = returnSlotToShard(shard, seg, slot);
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

    Segment* allocateSegmentLocked(std::vector<Segment*>& sorted, std::size_t& nextPagesHint) {
        std::size_t nextPages = pages_per_segment_base_;
        if (!sorted.empty() && growth_factor_ > 1.0) {
            if (nextPagesHint == 0) nextPagesHint = pages_per_segment_base_;
            double target = static_cast<double>(nextPagesHint) * growth_factor_;
            std::size_t pages = target >= static_cast<double>(std::numeric_limits<std::size_t>::max())
                ? std::numeric_limits<std::size_t>::max()
                : static_cast<std::size_t>(target);
            if (pages < nextPagesHint) pages = nextPagesHint;
            if (pages < pages_per_segment_base_) pages = pages_per_segment_base_;
            std::size_t rem = pages % pages_per_segment_base_;
            if (rem && pages <= std::numeric_limits<std::size_t>::max() - (pages_per_segment_base_ - rem)) {
                pages += (pages_per_segment_base_ - rem);
            }
            nextPages = pages;
        }
        if (nextPages > std::numeric_limits<std::size_t>::max() / page_size_) {
            throw std::bad_alloc();
        }
        const std::size_t seg_bytes = nextPages * page_size_;
        const auto capacity = static_cast<std::uint32_t>(seg_bytes / slot_size_);
        Segment* seg = nullptr;
        if (auto* arena = huge_arena_.load(std::memory_order_acquire);
            arena && alignof(T) <= page_size_) {
            auto extent = arena->allocate(seg_bytes);
            seg = new Segment(std::move(extent), capacity, seg_bytes);
        } else {
            unsigned char* raw = static_cast<unsigned char*>(allocateStorage(seg_bytes));
            try {
                seg = new Segment(raw, capacity, seg_bytes);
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
        nextPagesHint = nextPages;
        return seg;
    }

    void* takeSlotFromShard(Shard& shard) {
        if (!shard.availHead) {
            Segment* seg = allocateSegmentLocked(shard.sortedSegments, shard.nextPagesHint);
            linkAvailIn(shard.availHead, *seg);
        }
        Segment& seg = *shard.availHead;
        if (seg.inEmptyList) unlinkEmptyIn(shard.emptyHead, shard.emptyTail, shard.emptyCount, seg);
        void* slot = nullptr;
        if (seg.freeHead) {
            slot = seg.freeHead;
            std::memcpy(&seg.freeHead, slot, sizeof(seg.freeHead));
        } else {
            slot = seg.data + static_cast<std::size_t>(seg.next_uninit++) * slot_size_;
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
            if (shard.policy.autoReclaimOnRelease && shard.emptyCount > shard.policy.maxIdleSegments) {
                Segment* victim = shard.emptyHead;
                if (victim && victim->usedCount == 0) {
                    unlinkEmptyIn(shard.emptyHead, shard.emptyTail, shard.emptyCount, *victim);
                    unlinkAvailIn(shard.availHead, *victim);
                    removeFromSortedIn(shard.sortedSegments, victim);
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
            ++shard.reclaimedSegments;
            shard.reclaimedBytes += seg->storageBytes;
            ++result.segments;
            result.bytes += seg->storageBytes;
            seg->reclaimNext = toDeleteHead;
            toDeleteHead = seg;
            seg = next;
        }
    }

    void* atomicTakeFromShard(std::size_t shardIdx) {
        auto& shard = shards_[shardIdx];
        LockGuard sg(shard.lock);
        return takeSlotFromShard(shard);
    }

    void atomicReturnToShards(void* slot) noexcept {
        const std::size_t preferred = tlsShard() & (kShards - 1);
        Segment* victim = nullptr;
        {
            auto& shard = shards_[preferred];
            LockGuard sg(shard.lock);
            if (auto* seg = findSegmentIn(shard.sortedSegments, slot)) {
                victim = returnSlotToShard(shard, seg, slot);
                if (victim) {
                    goto done;
                }
                return;
            }
        }
        for (std::size_t s = 0; s < kShards; ++s) {
            if (s == preferred) continue;
            auto& shard = shards_[s];
            LockGuard sg(shard.lock);
            if (auto* seg = findSegmentIn(shard.sortedSegments, slot)) {
                victim = returnSlotToShard(shard, seg, slot);
                goto done;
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
            freeStorage(seg->heap_data);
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
            slot = seg.data + static_cast<std::size_t>(seg.next_uninit++) * slot_size_;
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

    std::size_t compute_min_pages(std::size_t requested) const noexcept {
        const auto needed = slot_size_ / page_size_ + (slot_size_ % page_size_ != 0);
        return std::max(needed, requested);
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
        std::size_t nextPages = pages_per_segment_base_;
        if (!sortedSegments_.empty()) {
            if (growth_factor_ > 1.0) {
                double target = static_cast<double>(next_pages_hint_) * growth_factor_;
                std::size_t pages = target >= static_cast<double>(std::numeric_limits<std::size_t>::max())
                    ? std::numeric_limits<std::size_t>::max()
                    : static_cast<std::size_t>(target);
                if (pages < next_pages_hint_) pages = next_pages_hint_;
                if (pages < pages_per_segment_base_) pages = pages_per_segment_base_;
                std::size_t rem = pages % pages_per_segment_base_;
                if (rem && pages <= std::numeric_limits<std::size_t>::max() - (pages_per_segment_base_ - rem)) {
                    pages += (pages_per_segment_base_ - rem);
                }
                nextPages = pages;
            } else {
                nextPages = pages_per_segment_base_;
            }
        }
        if (nextPages > std::numeric_limits<std::size_t>::max() / page_size_) {
            throw std::bad_alloc();
        }
        const std::size_t seg_bytes = nextPages * page_size_;
        const auto capacity = static_cast<std::uint32_t>(seg_bytes / slot_size_);
        Segment* seg = nullptr;
        if (auto* arena = huge_arena_.load(std::memory_order_acquire);
            arena && alignof(T) <= page_size_) {
            auto extent = arena->allocate(seg_bytes);
            seg = new Segment(std::move(extent), capacity, seg_bytes);
        } else {
            unsigned char* raw = static_cast<unsigned char*>(allocateStorage(seg_bytes));
            try {
                seg = new Segment(raw, capacity, seg_bytes);
            } catch (...) {
                freeStorage(raw);
                throw;
            }
        }
        try {
            auto pos = std::lower_bound(
                sortedSegments_.begin(), sortedSegments_.end(), seg->data,
                [](const Segment* s, const unsigned char* addr) { return s->data < addr; });
            sortedSegments_.insert(pos, seg);
        } catch (...) {
            destroySegment(seg);
            throw;
        }
        linkAvail(*seg);
        next_pages_hint_ = nextPages;
    }

    struct TypeConfigState {
        SpinLock lock;
        Config config = defaultConfig();
        block_pool_detail::HugePageArena* arena = nullptr;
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
                             block_pool_detail::HugePageArena* arena) noexcept {
        LockGuard g(lock_);
        huge_page_size_ = size;
        huge_arena_.store(enabled ? arena : nullptr, std::memory_order_release);
    }

private:
    std::vector<Segment*> sortedSegments_;
    Segment* availHead_ = nullptr;
    Segment* emptyHead_ = nullptr;
    Segment* emptyTail_ = nullptr;
    std::size_t page_size_ = multi_platforms::os_page_size();
    std::size_t slot_size_ = 0;
    std::size_t pages_per_segment_base_ = 0;
    double growth_factor_ = 1.0;
    std::size_t next_pages_hint_ = 0;
    std::uint64_t reclaimed_bytes_ = 0;
    std::uint32_t live_count_ = 0;
    std::uint32_t empty_count_ = 0;
    std::uint32_t reclaimed_segments_ = 0;
    PoolReclaimPolicy policy_;
    HugePageSize huge_page_size_ = HugePageSize::MiB2;
    std::atomic<block_pool_detail::HugePageArena*> huge_arena_{nullptr};

    // Thread-safe lock
    mutable SpinLock lock_;
    std::atomic<std::uint64_t> clearEpoch_{0};
    std::atomic<std::size_t> reclaimCursor_{0};
    std::array<Shard, kShards> shards_{};
    bool useTlsCache_ = false;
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
