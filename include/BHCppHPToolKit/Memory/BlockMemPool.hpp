// SPDX-License-Identifier: MIT
// Copyright (c) 2025 Bighiung
/*
 * BlockMemPool.hpp
 *
 * 文件介绍 / Description:
 * 以页大小为最小扩容单位的块内存池，针对 64 / 128 / 256 / 512 / 1024 / 2048 / 4096
 * 等 2 的幂大小进行分桶预分配。对外返回带引用计数的 Block 句柄，可按指定类型访问。
 *
 * A page-granularity block memory pool that pre-allocates buckets for power-of-two
 * block sizes such as 64 / 128 / 256 / 512 / 1024 / 2048 / 4096. It returns a
 * reference-counted Block handle that can be viewed as a typed array.
 */

#pragma once

#include "../Foundations/MathBits.hpp"
#include "HugePageArena.hpp"
#include "PoolReclaim.hpp"
#include "PoolThreadContext.hpp"
#include "PoolLocalCache.hpp"
#include "../MultiPlatforms/PlatformMemory.hpp"
#include "../MultiThreadAndMutex/BHLocks.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <algorithm>
#include <array>
#include <BHCppHPToolKit/Foundations/BitCompat.hpp>
#include <limits>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

class BlockMemPool {
#ifdef BH_POOL_TEST_ACCESS
    friend struct PoolLocalityTestAccess;
#endif
private:
#ifdef BH_POOL_ALLOCATION_DIAGNOSTICS
    inline static std::atomic<std::uint64_t> allocationRequests_{0};
#endif
    struct Segment;
    struct Bucket;
    struct CacheToken { Segment* segment = nullptr; std::uint32_t slot = 0; };
    struct CacheTag {};
    static constexpr std::size_t kCacheKeys = 16;
    using LocalCache = bh_pool::detail::PoolLocalCache<CacheTag, CacheToken, kCacheKeys>;

public:
    template<typename T = uint8_t>
    class Block {
    public:
        static_assert(std::is_trivially_copyable<T>::value,
                      "Block<T> requires T to be trivially copyable");

        Block() = default;

        Block(const Block& other) noexcept
            : _segment(other._segment),
              _data(other._data),
              _slotIndex(other._slotIndex),
              _byteSize(other._byteSize) {
            retain();
        }

        Block& operator=(const Block& other) noexcept {
            if (this == &other) {
                return *this;
            }

            release();

            _segment = other._segment;
            _data = other._data;
            _slotIndex = other._slotIndex;
            _byteSize = other._byteSize;

            retain();
            return *this;
        }

        Block(Block&& other) noexcept
            : _segment(other._segment),
              _data(other._data),
              _slotIndex(other._slotIndex),
              _byteSize(other._byteSize) {
            other.detach();
        }

        Block& operator=(Block&& other) noexcept {
            if (this == &other) {
                return *this;
            }

            release();

            _segment = other._segment;
            _data = other._data;
            _slotIndex = other._slotIndex;
            _byteSize = other._byteSize;

            other.detach();
            return *this;
        }

        ~Block() {
            release();
        }

        // Direct address access: the allocator caches the slot address once when
        // constructing the handle, so every data()/bytes() call is a single load.
        inline T* data() noexcept { return reinterpret_cast<T*>(_data); }
        inline const T* data() const noexcept { return reinterpret_cast<const T*>(_data); }

        inline uint8_t* bytes() noexcept { return _data; }
        inline const uint8_t* bytes() const noexcept { return _data; }

        std::size_t size() const noexcept { return static_cast<std::size_t>(_byteSize) / sizeof(T); }
        std::size_t capacity() const noexcept { return byte_capacity() / sizeof(T); }
        std::size_t byte_size() const noexcept { return static_cast<std::size_t>(_byteSize); }
        std::size_t byte_capacity() const noexcept {
            if (!_segment) return 0;
            if (!(_slotIndex & kAdjustedBit)) return _segment->blockSize;
            const auto* base = _segment->data + static_cast<std::size_t>(slotIndex()) * _segment->blockSize;
            return static_cast<std::size_t>(_segment->blockSize) - static_cast<std::size_t>(_data - base);
        }
        void set_byte_size(std::size_t bytes) noexcept {
            _byteSize = static_cast<std::uint32_t>(bytes);
        }

        bool empty() const noexcept { return _byteSize == 0; }
        explicit operator bool() const noexcept { return _segment != nullptr; }

        std::size_t use_count() const noexcept;

        T& operator[](std::size_t index) noexcept { return data()[index]; }
        const T& operator[](std::size_t index) const noexcept { return data()[index]; }

        T* begin() noexcept { return data(); }
        T* end() noexcept { return data() + size(); }
        const T* begin() const noexcept { return data(); }
        const T* end() const noexcept { return data() + size(); }

        void fill(const T& value) noexcept {
            T* ptr = data();
            for (std::size_t i = 0; i < size(); ++i) {
                ptr[i] = value;
            }
        }

        template<typename U>
        Block<U> as() const noexcept {
            static_assert(std::is_trivially_copyable<U>::value,
                          "Block<U> requires U to be trivially copyable");
            const uint8_t* ptr = bytes();
            const std::size_t cap = byte_capacity();
            if (ptr == nullptr || (_byteSize % sizeof(U)) != 0 || (cap % sizeof(U)) != 0 ||
                (reinterpret_cast<std::uintptr_t>(ptr) % alignof(U)) != 0) {
                return {};
            }
            return Block<U>(_segment, _slotIndex, _byteSize, _data, true);
        }

    private:
        friend class BlockMemPool;
#ifdef BH_POOL_TEST_ACCESS
        friend struct PoolLocalityTestAccess;
#endif
        static constexpr std::uint32_t kAdjustedBit = 0x80000000u;
        std::uint32_t slotIndex() const noexcept { return _slotIndex & ~kAdjustedBit; }

        Block(Segment* segment,
              std::uint32_t slotIndex,
              std::uint32_t byteSize,
              std::uint8_t* data,
              bool addRef) noexcept
            : _segment(segment),
              _data(data),
              _slotIndex(slotIndex),
              _byteSize(byteSize) {
            if (addRef) {
                retain();
            }
        }

        void retain() noexcept;
        void release() noexcept;

        void detach() noexcept {
            _segment = nullptr;
            _data = nullptr;
            _slotIndex = 0;
            _byteSize = 0;
        }

        Segment* _segment = nullptr;
        std::uint8_t* _data = nullptr;
        std::uint32_t _slotIndex = 0;
        std::uint32_t _byteSize = 0;
    };

    using ByteBlock = Block<uint8_t>;
    // Segment capacities are stored in uint32_t and buckets are powers of two.
    static constexpr std::size_t maxBlockBytes = std::size_t{1} << 31;
    using NumaPolicy = multi_platforms::NumaPolicy;

    enum class HugePageSize : int { MiB2 = 21, GiB1 = 30 };

    static constexpr bool supportsHugePages() noexcept {
        return block_pool_detail::hasHugeTLB;
    }

    static constexpr bool supportsNuma() noexcept {
        return multi_platforms::supports_numa();
    }

    static std::uint32_t numaNodeCount() noexcept {
        return multi_platforms::numa_node_count();
    }

    // Automatically enables NumaPolicy::Preferred on multi-NUMA servers, Off on single-node/UMA hosts.
    static NumaPolicy defaultNumaPolicy() noexcept {
        return multi_platforms::default_numa_policy();
    }

    static void configureGlobalNumaPolicy(NumaPolicy policy) noexcept {
        global().setNumaPolicy(policy);
    }

    // Enable once during startup, before the pool's first allocation.
    // Returns false when this build has no HugeTLB backend.
    // Existing allocations, if any, retain their original storage.
    static bool enableHugePages(HugePageSize size) {
        if (size != HugePageSize::MiB2 && size != HugePageSize::GiB1)
            throw std::invalid_argument("unsupported BlockMemPool huge page size");
        if (!supportsHugePages()) return false;
        static SmartLock configureLock;
        SmartLock::Guard guard(configureLock);
        if (hugeArenaSet_.load(std::memory_order_relaxed))
            throw std::logic_error("BlockMemPool HugeTLB is already enabled");
        static auto* const arenaSet = new block_pool_detail::NumaHugePageArenaSet(
            static_cast<int>(size));
        // Eagerly probe node 0 mapping so configuration errors surface at startup.
        (void)arenaSet->arenaFor(0, defaultNumaPolicy());
        hugeArenaSet_.store(arenaSet, std::memory_order_release);
        return true;
    }

    static BlockMemPool& global() {
        // Keep the global pool alive until process exit to avoid static destruction UAF.
        static auto* const pool = [] {
            auto* p = new BlockMemPool(64, 4096, 1, true, 0, true);
            p->cacheLifetimeSafe_ = true;
            return p;
        }();
        return *pool;
    }

    // Containers bound to this pool must be destroyed before the thread exits.
    static BlockMemPool& threadLocal() {
        thread_local BlockMemPool pool(64, 4096, 1, false);
        return pool;
    }

    // Drain this thread's reservations before collecting a benchmark sample
    // or retiring an event loop. Outstanding shared blocks remain valid.
#ifdef BH_POOL_EXPERIMENTAL_UNBOUND
    static void flushCurrentPoolCache() noexcept {
        LocalCache::flushCurrent();
        flushUnbound();
    }
#else
    static void flushCurrentPoolCache() noexcept { LocalCache::flushCurrent(); }
#endif

#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
    std::vector<bh_pool::PoolShardSample> localityStats() const {
        std::vector<bh_pool::PoolShardSample> result;
        if (!_bucketPtrs) return result;
        for (std::size_t size = 0; size < bucketSlots; ++size)
            for (std::size_t shard = kMaxShards; shard < _shardCapacity; ++shard)
                if (auto* b = _bucketPtrs[bucketSlot(size, shard)].load(std::memory_order_acquire))
                    result.push_back(b->counters.sample(b->ownerCluster, size));
        return result;
    }
#endif

    static constexpr std::size_t kDefaultShards = 8;
    static constexpr std::size_t kMaxShards = 128;

    static std::size_t recommendedShardCount(std::size_t threadCount = 0) noexcept {
        if (threadCount == 0) {
            const auto hw = std::thread::hardware_concurrency();
            threadCount = hw > 0 ? static_cast<std::size_t>(hw) : kDefaultShards;
        }
        return normalizeShardCount(threadCount);
    }

    static std::size_t configureGlobalShards(std::size_t threadCount) noexcept {
        return global().setShardCount(threadCount);
    }

    explicit BlockMemPool(std::size_t minBlockSize = 64,
                          std::size_t maxPreallocatedBlockSize = 4096,
                          std::size_t pagesPerSegment = 1,
                          bool synchronized = true,
                          std::size_t shardCount = 0,
                          bool enableLocality = false)
        : _pageSize(multi_platforms::os_page_size()),
          _minBlockSize(normalizeMinBlockSize(minBlockSize)),
          _maxPreallocatedBlockSize(normalizeMaxBlockSize(maxPreallocatedBlockSize, _minBlockSize)),
          _pagesPerSegment(pagesPerSegment == 0 ? 1 : pagesPerSegment),
          synchronized_(synchronized),
          localityEnabled_(synchronized && enableLocality),
          _shardCapacity(synchronized ? kMaxShards + (enableLocality ?
              // A pinned worker may see fewer CPUs than the launcher. Keep
              // room for every dense ID in its frozen registration context.
              std::max(multi_platforms::getCPUCoreInfos().size() * bh_pool::poolShardsPerCpu,
                       bh_pool::poolThreadContext().shardCount) : 0) : 1),
          _shardMask(synchronized
                         ? ((shardCount == 0
                                 ? std::max(kDefaultShards, recommendedShardCount())
                                 : normalizeShardCount(shardCount)) - 1)
                         : 0),
          _buckets(std::make_unique<std::unique_ptr<Bucket>[]>(bucketSlots * _shardCapacity)),
          _bucketPtrs(synchronized
                          ? std::make_unique<std::atomic<Bucket*>[]>(bucketSlots * _shardCapacity)
                          : nullptr) {
        if (_bucketPtrs) {
            const std::size_t totalSlots = bucketSlots * _shardCapacity;
            for (std::size_t i = 0; i < totalSlots; ++i) {
                _bucketPtrs[i].store(nullptr, std::memory_order_relaxed);
            }
        }
    }

    // As with other allocators, all blocks and operations must finish before destruction.
    ~BlockMemPool() {
        for (std::size_t i = 0; i < bucketSlots; ++i) {
            for (std::size_t s = 0; s < _highWaterShards; ++s) {
                if (auto& bucket = _buckets[bucketSlot(i, s)]) {
                    destroyBucket(bucket.get());
                }
            }
        }
    }

    std::size_t shardCount() const noexcept {
        return synchronized_ ? (_shardMask.load(std::memory_order_relaxed) + 1) : 1;
    }

    // Dynamically adjusts active shard count for synchronized pools (rounded up to a power of two
    // within [1, kMaxShards]; 0 selects recommendedShardCount()). Safe to call concurrently with
    // allocations/releases.
    std::size_t setShardCount(std::size_t shardCount) noexcept {
        if (!synchronized_) return 1;
        const std::size_t normalized = shardCount == 0
            ? recommendedShardCount()
            : normalizeShardCount(shardCount);
        _shardMask.store(normalized - 1, std::memory_order_release);
        return normalized;
    }

    NumaPolicy numaPolicy() const noexcept {
        return static_cast<NumaPolicy>(numaPolicy_.load(std::memory_order_relaxed));
    }

    void setNumaPolicy(NumaPolicy policy) noexcept {
        const NumaPolicy effective = supportsNuma() ? policy : NumaPolicy::Off;
        numaPolicy_.store(static_cast<std::uint8_t>(effective), std::memory_order_release);
    }

    BlockMemPool(const BlockMemPool&) = delete;
    BlockMemPool& operator=(const BlockMemPool&) = delete;
    BlockMemPool(BlockMemPool&&) = delete;
    BlockMemPool& operator=(BlockMemPool&&) = delete;

#ifdef BH_POOL_ALLOCATION_DIAGNOSTICS
    static std::uint64_t allocationRequests() noexcept {
        return allocationRequests_.load(std::memory_order_relaxed);
    }
#endif
    ByteBlock allocate(std::size_t requestedBytes, bool zeroInitialize = false) {
#ifdef BH_POOL_ALLOCATION_DIAGNOSTICS
        allocationRequests_.fetch_add(1, std::memory_order_relaxed);
#endif
        if (requestedBytes == 0) {
            return {};
        }
        if (requestedBytes > std::numeric_limits<std::uint32_t>::max()) {
            throw std::bad_alloc();
        }

        const auto index = sizeClass(std::max(requestedBytes, _minBlockSize));
        if (index >= 32) throw std::bad_alloc();
        if (!synchronized_) return allocateLocal(index, requestedBytes, zeroInitialize);
        const auto& context = bh_pool::poolThreadContext();
        const auto mode = localityEnabled_ && context.bound
            ? bh_pool::poolLocalityMode() : bh_pool::PoolLocalityMode::Legacy;
        const bool local = mode != bh_pool::PoolLocalityMode::Legacy;
        LocalCache::Owner* owner = nullptr;
        if (local) {
            if (context.localShardId >= _shardCapacity - kMaxShards)
                throw std::invalid_argument("pool CPU outside frozen topology");
            if (mode == bh_pool::PoolLocalityMode::LocalCache && cacheLifetimeSafe_ && index < kCacheKeys) {
                owner = LocalCache::owner(this, &returnCached, context.localShardId);
                CacheToken token;
                if (owner && LocalCache::pop(owner, index, token)) {
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
                    token.segment->bucket->counters.allocations.fetch_add(1, std::memory_order_relaxed);
#endif
                    return activateCached(token, requestedBytes, zeroInitialize);
                }
            }
        }
        const std::size_t mask = _shardMask.load(std::memory_order_relaxed);
        const NumaPolicy policy = numaPolicy();
        const std::uint32_t node = local ? context.numaNode :
            ((policy != NumaPolicy::Off && multi_platforms::has_multiple_numa_nodes())
                ? multi_platforms::current_numa_node() : 0u);
        const std::size_t shard = local ? kMaxShards + context.localShardId :
            selectShardForNode(mask, node, policy);
#ifdef BH_POOL_EXPERIMENTAL_UNBOUND
        // Reuse only reservations from this unbound global shard. Explicit
        // Legacy mode, pinned threads and NUMA placement keep their own paths.
        if (!context.bound && cacheLifetimeSafe_ && index <= kUnboundMax &&
            policy == NumaPolicy::Off &&
            bh_pool::poolLocalityMode() == bh_pool::PoolLocalityMode::LocalCache) {
            if (auto* cache = unboundCache(shard)) {
                auto& bin = cache->bins[index - kUnboundMin];
                if (bin.count) return activateCached(bin.slots[--bin.count], requestedBytes, zeroInitialize);
            }
        }
#endif
        const std::size_t slot = bucketSlot(index, shard);
        struct BucketCache {
            BlockMemPool* pool = nullptr;
            std::size_t shard = 0;
            std::array<Bucket*, bucketSlots> buckets{};
        };
        thread_local BucketCache cached;
        if (local && cacheLifetimeSafe_) {
            if (cached.pool != this || cached.shard != shard) {
                cached = {};
                cached.pool = this;
                cached.shard = shard;
            }
            if (auto* bucket = cached.buckets[index])
                return allocateFromSelectedBucket(*bucket, index, requestedBytes, zeroInitialize, true, owner);
        }
        if (auto* bucket = _bucketPtrs[slot].load(std::memory_order_acquire)) {
            if (local && cacheLifetimeSafe_) cached.buckets[index] = bucket;
            return allocateFromSelectedBucket(*bucket, index, requestedBytes, zeroInitialize, local, owner);
        }
        const auto bucketSize = std::size_t{1} << index;
        Bucket* bucketPtr = nullptr;
        {
            CatalogGuard write(_bucketMapLock, true, synchronized_);
            auto& bucket = _buckets[slot];
            if (!bucket) {
                bool seen = false;
                for (std::size_t s = 0; s < _highWaterShards; ++s) {
                    if (_buckets[bucketSlot(index, s)]) { seen = true; break; }
                }
                bucket = std::make_unique<Bucket>(
                    bucketSize, policy_.maxIdleSegments, policy_.autoReclaimOnRelease, node);
                bucket->ownerPool = this;
                bucket->ownerShard = shard;
                if (local) bucket->ownerCluster = context.clusterIndex;
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
                if (local) bucket->counters.attach(context.clusterIndex, index, "BlockMemPool");
#endif
                if (shard + 1 > _highWaterShards) _highWaterShards = shard + 1;
                if (!seen) _bucketOrder[_bucketCount++] = bucketSize;
                _bucketPtrs[slot].store(bucket.get(), std::memory_order_release);
            }
            bucketPtr = bucket.get();
        }
        if (local && cacheLifetimeSafe_) cached.buckets[index] = bucketPtr;
        return allocateFromSelectedBucket(*bucketPtr, index, requestedBytes, zeroInitialize, local, owner);
    }

    // Overallocate a pool slot and align within it. The handle keeps the slot
    // index for release; byte_capacity excludes the skipped prefix.
    ByteBlock allocateAligned(std::size_t requestedBytes, std::size_t alignment,
                              bool zeroInitialize = false) {
        if (alignment == 0 || (alignment & (alignment - 1)) != 0) throw std::bad_alloc();
        if (!requestedBytes) return {};
        if (alignment <= alignof(std::max_align_t)) {
            auto block = allocate(requestedBytes, zeroInitialize);
            if (reinterpret_cast<std::uintptr_t>(block.bytes()) % alignment != 0) throw std::bad_alloc();
            return block;
        }
        if (alignment - 1 > maxBlockBytes || requestedBytes > maxBlockBytes - (alignment - 1))
            throw std::bad_alloc();
        auto block = allocate(requestedBytes + alignment - 1, zeroInitialize);
        const auto address = reinterpret_cast<std::uintptr_t>(block._data);
        const auto offset = (alignment - (address & (alignment - 1))) & (alignment - 1);
        block._data += offset;
        if (offset) block._slotIndex |= ByteBlock::kAdjustedBit;
        block._byteSize = static_cast<std::uint32_t>(requestedBytes);
        return block;
    }

    ByteBlock allocateZeroed(std::size_t requestedBytes) {
        return allocate(requestedBytes, true);
    }

    template<typename T>
    Block<T> allocateAs(std::size_t count = 1, bool zeroInitialize = false) {
        static_assert(std::is_trivially_copyable<T>::value,
                      "allocateAs<T> requires T to be trivially copyable");
        if (count == 0) {
            return {};
        }
        if (count > std::numeric_limits<std::size_t>::max() / sizeof(T)) {
            throw std::bad_array_new_length();
        }
        const std::size_t requestedBytes = sizeof(T) * count;
        ByteBlock block = allocateAligned(requestedBytes, alignof(T), zeroInitialize);
        Block<T> typedBlock(block._segment, block._slotIndex, block._byteSize, block._data, false);
        block.detach();
        return typedBlock;
    }

    std::size_t pageSize() const noexcept { return _pageSize; }
    std::size_t minBlockSize() const noexcept { return _minBlockSize; }
    std::size_t maxPreallocatedBlockSize() const noexcept { return _maxPreallocatedBlockSize; }

    std::size_t bucketCount() const noexcept {
        CatalogGuard read(_bucketMapLock, false, synchronized_);
        std::size_t count = 0;
        for (std::size_t i = 0; i < _bucketCount; ++i) {
            const auto idx = bhcpp_bits::countr_zero(_bucketOrder[i]);
            bool active = false;
            for (std::size_t s = 0; s < _highWaterShards; ++s) {
                const auto& bucket = _buckets[bucketSlot(idx, s)];
                if (!bucket) continue;
                CatalogGuard bucketRead(bucket->lock, false, synchronized_);
                if (bucket->segmentCount > 0) { active = true; break; }
            }
            if (active) ++count;
        }
        return count;
    }

    std::vector<std::size_t> bucketSizes() const {
        CatalogGuard read(_bucketMapLock, false, synchronized_);
        std::vector<std::size_t> sizes;
        sizes.reserve(_bucketCount);
        for (std::size_t i = 0; i < _bucketCount; ++i) {
            const auto size = _bucketOrder[i];
            const auto idx = bhcpp_bits::countr_zero(size);
            bool active = false;
            for (std::size_t s = 0; s < _highWaterShards; ++s) {
                const auto& bucket = _buckets[bucketSlot(idx, s)];
                if (!bucket) continue;
                CatalogGuard bucketRead(bucket->lock, false, synchronized_);
                if (bucket->segmentCount > 0) { active = true; break; }
            }
            if (active) sizes.push_back(size);
        }
        return sizes;
    }

    std::size_t totalSegmentCount() const noexcept {
        CatalogGuard read(_bucketMapLock, false, synchronized_);
        std::size_t count = 0;
        for (std::size_t i = 0; i < _bucketCount; ++i) {
            const auto idx = bhcpp_bits::countr_zero(_bucketOrder[i]);
            for (std::size_t s = 0; s < _highWaterShards; ++s) {
                const auto& bucket = _buckets[bucketSlot(idx, s)];
                if (!bucket) continue;
                CatalogGuard bucketRead(bucket->lock, false, synchronized_);
                count += bucket->segmentCount;
            }
        }
        return count;
    }

    void setReclaimPolicy(const PoolReclaimPolicy& policy) noexcept {
        CatalogGuard write(_bucketMapLock, true, synchronized_);
        policy_ = policy;
        for (std::size_t i = 0; i < _bucketCount; ++i) {
            const auto idx = bhcpp_bits::countr_zero(_bucketOrder[i]);
            for (std::size_t s = 0; s < _highWaterShards; ++s) {
                auto& bucket = _buckets[bucketSlot(idx, s)];
                if (!bucket) continue;
                CatalogGuard bucketWrite(bucket->lock, true, synchronized_);
                bucket->maxIdleSegments.store(policy.maxIdleSegments, std::memory_order_relaxed);
                bucket->autoReclaimOnRelease.store(policy.autoReclaimOnRelease, std::memory_order_relaxed);
            }
        }
    }

    PoolReclaimPolicy reclaimPolicy() const noexcept {
        CatalogGuard read(_bucketMapLock, false, synchronized_);
        return policy_;
    }

    PoolStats stats() const noexcept {
        PoolStats out;
        CatalogGuard read(_bucketMapLock, false, synchronized_);
        for (std::size_t i = 0; i < _bucketCount; ++i) {
            const auto idx = bhcpp_bits::countr_zero(_bucketOrder[i]);
            for (std::size_t s = 0; s < _highWaterShards; ++s) {
                const auto& bucket = _buckets[bucketSlot(idx, s)];
                if (!bucket) continue;
                CatalogGuard bucketRead(bucket->lock, false, synchronized_);
                out.totalSegments += bucket->segmentCount;
                out.reclaimedSegments += bucket->reclaimedSegments;
                out.reclaimedBytes += bucket->reclaimedBytes;
                for (auto* seg = bucket->head; seg; seg = seg->next) {
                    const std::uint32_t used = seg->usedCount.load(std::memory_order_relaxed);
                    out.liveObjects += used;
                    if (used == 0) ++out.emptySegments;
                    out.reservedBytes += seg->storageSize;
                }
            }
        }
        return out;
    }

    PoolReclaimResult reclaim(std::uint64_t nowMs = poolNowMs()) noexcept {
        return reclaim(nowMs, reclaimPolicy());
    }

    PoolReclaimResult reclaim(std::uint64_t nowMs, const PoolReclaimPolicy& policy) noexcept {
#ifdef BH_POOL_EXPERIMENTAL_UNBOUND
        if (cacheLifetimeSafe_) flushUnbound();
#endif
        PoolReclaimResult result;
        Segment* toDeleteHead = nullptr;
        {
            CatalogGuard read(_bucketMapLock, false, synchronized_);
            for (std::size_t i = 0; i < _bucketCount; ++i) {
                if (policy.maxReclaimPerCall > 0 && result.segments >= policy.maxReclaimPerCall) {
                    break;
                }
                const auto idx = bhcpp_bits::countr_zero(_bucketOrder[i]);
                for (std::size_t s = 0; s < _highWaterShards; ++s) {
                    auto& bucket = _buckets[bucketSlot(idx, s)];
                    if (!bucket) continue;
                    if (policy.maxReclaimPerCall > 0 && result.segments >= policy.maxReclaimPerCall) {
                        break;
                    }
                    CatalogGuard bucketWrite(bucket->lock, true, synchronized_);
                    if (!synchronized_) {
                        Segment* seg = bucket->emptyHead;
                        while (seg && bucket->emptyCount > policy.keepIdleSegments) {
                            if (policy.maxReclaimPerCall > 0 && result.segments >= policy.maxReclaimPerCall) {
                                break;
                            }
                            Segment* next = seg->emptyNext;
                            if (seg->usedCount.load(std::memory_order_relaxed) != 0) {
                                unlinkEmpty(*bucket, *seg);
                                seg = next;
                                continue;
                            }
                            if (policy.idleCooldownMs > 0 &&
                                (nowMs < seg->becameEmptyMs || nowMs - seg->becameEmptyMs < policy.idleCooldownMs)) {
                                break;
                            }
                            unlinkEmpty(*bucket, *seg);
                            unlinkAvailable(*seg);
                            removeCandidate(*bucket, *seg);
                            unlinkFromBucketHead(*bucket, *seg);
                            --bucket->segmentCount;
                            ++bucket->reclaimedSegments;
                            bucket->reclaimedBytes += seg->storageSize;
                            ++result.segments;
                            result.bytes += seg->storageSize;
                            seg->next = toDeleteHead;
                            toDeleteHead = seg;
                            seg = next;
                        }
                    } else {
                        // Walk the FIFO empty-segment queue (oldest first) instead
                        // of scanning every segment in the bucket under the write lock.
                        Segment* seg = bucket->emptyHead;
                        while (seg && bucket->emptyCount > policy.keepIdleSegments) {
                            if (policy.maxReclaimPerCall > 0 &&
                                result.segments >= policy.maxReclaimPerCall) {
                                break;
                            }
                            Segment* next = seg->emptyNext;
                            if (seg->usedCount.load(std::memory_order_acquire) != 0) {
                                // Re-acquired by a concurrent allocator; the
                                // allocator will unlink it, but clean up now too.
                                unlinkEmpty(*bucket, *seg);
                                seg = next;
                                continue;
                            }
                            const std::uint64_t emptiedAt =
                                seg->becameEmptyMs.load(std::memory_order_relaxed);
                            if (policy.idleCooldownMs > 0 &&
                                (nowMs < emptiedAt ||
                                 nowMs - emptiedAt < policy.idleCooldownMs)) {
                                break;
                            }
                            unlinkEmpty(*bucket, *seg);
                            removeCandidate(*bucket, *seg);
                            unlinkFromBucketHead(*bucket, *seg);
                            if (bucket->hint.load(std::memory_order_relaxed) == seg) {
                                bucket->hint.store(nullptr, std::memory_order_relaxed);
                            }
                            --bucket->segmentCount;
                            ++bucket->reclaimedSegments;
                            bucket->reclaimedBytes += seg->storageSize;
                            ++result.segments;
                            result.bytes += seg->storageSize;
                            seg->next = toDeleteHead;
                            toDeleteHead = seg;
                            seg = next;
                        }
                    }
                }
            }
        }
        while (toDeleteHead) {
            Segment* next = toDeleteHead->next;
            delete toDeleteHead;
            toDeleteHead = next;
        }
        return result;
    }

    // Reclaim idle segments only. Existing block handles remain valid.
    void clear() noexcept {
#ifdef BH_POOL_EXPERIMENTAL_UNBOUND
        if (cacheLifetimeSafe_) flushUnbound();
#endif
        Segment* toDeleteHead = nullptr;
        {
            CatalogGuard write(_bucketMapLock, true, synchronized_);
            std::size_t retained = 0;
            for (std::size_t i = 0; i < _bucketCount; ++i) {
                const auto size = _bucketOrder[i];
                const auto idx = bhcpp_bits::countr_zero(size);
                bool anyLive = false;
                for (std::size_t s = 0; s < _highWaterShards; ++s) {
                    auto& bucket = _buckets[bucketSlot(idx, s)];
                    if (!bucket) continue;
                    CatalogGuard bucketWrite(bucket->lock, true, synchronized_);
                    auto** link = &bucket->head;
                    while (auto* segment = *link) {
                        const bool idle =
                            segment->usedCount.load(std::memory_order_acquire) == 0 &&
                            segment->inEmptyList;
                        if (idle) {
                            if (segment->inEmptyList) unlinkEmpty(*bucket, *segment);
                            if (segment->availableLink != nullptr) unlinkAvailable(*segment);
                            removeCandidate(*bucket, *segment);
                            if (bucket->hint.load(std::memory_order_relaxed) == segment) {
                                bucket->hint.store(nullptr, std::memory_order_relaxed);
                            }
                            *link = segment->next;
                            --bucket->segmentCount;
                            ++bucket->reclaimedSegments;
                            bucket->reclaimedBytes += segment->storageSize;
                            segment->next = toDeleteHead;
                            toDeleteHead = segment;
                        } else {
                            link = &segment->next;
                        }
                    }
                    if (synchronized_ || bucket->head) {
                        anyLive = true;
                    } else {
                        bucket.reset();
                    }
                }
                if (anyLive) {
                    _bucketOrder[retained++] = size;
                }
            }
            _bucketCount = retained;
        }
        while (toDeleteHead) {
            Segment* next = toDeleteHead->next;
            delete toDeleteHead;
            toDeleteHead = next;
        }
    }

private:
    class CatalogGuard {
    public:
        CatalogGuard(RWSmartLock& lock, bool write, bool enabled)
            : lock_(lock), write_(write), enabled_(enabled) {
            if (!enabled_) return;
            if (write_) lock_.writeLock();
            else lock_.readLock();
        }
        CatalogGuard(RWSmartLock& lock, bool write, SmartLock::AdoptLock)
            : lock_(lock), write_(write), enabled_(true) {}
        ~CatalogGuard() {
            if (!enabled_) return;
            if (write_) lock_.writeUnlock();
            else lock_.readUnlock();
        }
        CatalogGuard(const CatalogGuard&) = delete;
        CatalogGuard& operator=(const CatalogGuard&) = delete;

    private:
        RWSmartLock& lock_;
        bool write_;
        bool enabled_;
    };

    static constexpr std::uint32_t noSlot = std::numeric_limits<std::uint32_t>::max();

    struct NumaPageBuffer {
        uint8_t* ptr = nullptr;
        std::size_t bytes = 0;
        NumaPageBuffer() = default;
        NumaPageBuffer(uint8_t* p, std::size_t b) noexcept : ptr(p), bytes(b) {}
        ~NumaPageBuffer() {
            if (ptr && bytes > 0) multi_platforms::numa_free_pages(ptr, bytes);
        }
        NumaPageBuffer(NumaPageBuffer&& o) noexcept
            : ptr(std::exchange(o.ptr, nullptr)), bytes(std::exchange(o.bytes, 0)) {}
        NumaPageBuffer& operator=(NumaPageBuffer&& o) noexcept {
            if (this != &o) {
                if (ptr && bytes > 0) multi_platforms::numa_free_pages(ptr, bytes);
                ptr = std::exchange(o.ptr, nullptr);
                bytes = std::exchange(o.bytes, 0);
            }
            return *this;
        }
        NumaPageBuffer(const NumaPageBuffer&) = delete;
        NumaPageBuffer& operator=(const NumaPageBuffer&) = delete;
    };

    struct Segment {
        Segment(std::size_t slotSize,
                std::size_t slotCount,
                std::size_t storageBytes, bool synchronized,
                block_pool_detail::HugePageArena* arena,
                std::uint32_t numaNode,
                NumaPolicy numaPolicy, bool localizable = false)
            : extent(arena ? arena->allocate(storageBytes) : block_pool_detail::HugePageExtent{}),
              numaData(allocateNumaOrEmpty(arena, storageBytes, numaNode, numaPolicy)),
              heapData((arena || numaData.ptr) ? nullptr : new uint8_t[storageBytes]),
              data(arena ? extent.data() : (numaData.ptr ? numaData.ptr : heapData.get())),
              refCounts(synchronized ? new std::atomic<uint32_t>[slotCount] : nullptr),
              localRefs(synchronized ? nullptr : new uint32_t[slotCount]),
              bitmap(synchronized ? new std::atomic<uint64_t>[(slotCount + 63) / 64] : nullptr),
              cacheOwners(localizable ? new void*[slotCount]() : nullptr),
              storageSize(storageBytes),
              blockSize(static_cast<std::uint32_t>(slotSize)),
              capacity(static_cast<std::uint32_t>(slotCount)),
              bitmapWordCount(static_cast<std::uint32_t>((slotCount + 63) / 64)),
              synchronized(synchronized) {
            if (bitmap) {
                for (std::uint32_t i = 0; i < bitmapWordCount; ++i) {
                    bitmap[i].store(0, std::memory_order_relaxed);
                }
            }
        }

        static NumaPageBuffer allocateNumaOrEmpty(block_pool_detail::HugePageArena* arena,
                                                  std::size_t storageBytes,
                                                  std::uint32_t numaNode,
                                                  NumaPolicy numaPolicy) noexcept {
            if (arena || numaPolicy == NumaPolicy::Off) return {};
            auto* mapped = static_cast<uint8_t*>(
                multi_platforms::numa_alloc_pages(storageBytes, numaNode, numaPolicy));
            return mapped ? NumaPageBuffer(mapped, storageBytes) : NumaPageBuffer{};
        }

        block_pool_detail::HugePageExtent extent;
        NumaPageBuffer numaData;
        std::unique_ptr<uint8_t[]> heapData;
        uint8_t* const data;
        std::unique_ptr<std::atomic<uint32_t>[]> refCounts;
        std::unique_ptr<uint32_t[]> localRefs;
        std::unique_ptr<std::atomic<uint64_t>[]> bitmap;
        // Only topology buckets need per-slot ownership. A reserved slot
        // stays allocated until its owner returns it to the bucket.
        std::unique_ptr<void*[]> cacheOwners;
        std::size_t storageSize = 0;
        std::atomic<std::uint64_t> becameEmptyMs{0};
        Segment* next = nullptr;
        Bucket* bucket = nullptr;
        BlockMemPool* ownerPool = nullptr;
        std::size_t ownerCluster = std::numeric_limits<std::size_t>::max();
        std::size_t ownerShard = 0;
        Segment* availableNext = nullptr;
        Segment** availableLink = nullptr;
        Segment* emptyPrev = nullptr;
        Segment* emptyNext = nullptr;
        std::uint32_t blockSize = 0;
        std::uint32_t capacity = 0;
        std::uint32_t bitmapWordCount = 0;
        std::atomic<std::uint32_t> usedCount{0};
        std::uint32_t nextUnused = 0;
        std::uint32_t freeSlot = noSlot;
        bool inEmptyList = false;
        const bool synchronized;
    };

    struct alignas(64) Bucket {
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
        bh_pool::PoolShardCounters counters;
#endif
        explicit Bucket(std::size_t size,
                        std::uint32_t maxIdle = 32,
                        bool autoReclaim = true,
                        std::uint32_t node = 0)
            : blockSize(size),
              numaNode(node),
              maxIdleSegments(maxIdle),
              autoReclaimOnRelease(autoReclaim) {
            for (auto& slot : candidates) slot.store(nullptr, std::memory_order_relaxed);
        }

        static constexpr std::size_t kCandidateSlots = 8;
        RWSmartLock lock;
        Segment* head = nullptr;
        Segment* available = nullptr;
        std::array<std::atomic<Segment*>, kCandidateSlots> candidates{};
        Segment* emptyHead = nullptr;
        Segment* emptyTail = nullptr;
        std::atomic<Segment*> hint{nullptr};
        std::uint64_t reclaimedBytes = 0;
        std::size_t blockSize = 0;
        std::uint32_t segmentCount = 0;
        std::uint32_t emptyCount = 0;
        std::uint32_t reclaimedSegments = 0;
        std::uint32_t numaNode = 0;
        BlockMemPool* ownerPool = nullptr;
        std::size_t ownerCluster = std::numeric_limits<std::size_t>::max();
        std::size_t ownerShard = 0;
        std::atomic<std::uint32_t> maxIdleSegments{32};
        std::atomic<bool> autoReclaimOnRelease{true};
    };

    // ceil(log2(bytes)): exact powers stay in their own bucket.
    static unsigned sizeClass(std::size_t bytes) {
        const auto index = bhcpp_bits::bit_width(bytes - 1);
        if (index >= std::numeric_limits<std::size_t>::digits) throw std::bad_alloc();
        return static_cast<unsigned>(index);
    }

    static std::size_t normalizeMinBlockSize(std::size_t bytes) {
        return std::size_t{1} << sizeClass(std::max<std::size_t>(64, bytes));
    }

    static std::size_t normalizeMaxBlockSize(std::size_t bytes, std::size_t minimum) {
        return std::size_t{1} << sizeClass(std::max(bytes, minimum));
    }

    // Lock-free candidate index for synchronized buckets: segment pointers are
    // published/cleared with atomics; callers only inspect them under the bucket
    // read lock (deletion is under the write lock and clears candidates first).
    static void publishCandidate(Bucket& bucket, Segment& segment) noexcept {
        for (auto& slot : bucket.candidates) {
            Segment* cur = slot.load(std::memory_order_relaxed);
            if (cur == &segment) return;
            if (cur == nullptr &&
                slot.compare_exchange_strong(cur, &segment,
                                             std::memory_order_acq_rel,
                                             std::memory_order_relaxed)) {
                return;
            }
            if (cur == &segment) return;
        }
    }

    static void removeCandidate(Bucket& bucket, Segment& segment) noexcept {
        for (auto& slot : bucket.candidates) {
            Segment* expected = &segment;
            slot.compare_exchange_strong(expected, nullptr,
                                         std::memory_order_acq_rel,
                                         std::memory_order_relaxed);
        }
    }

    static void linkAvailable(Bucket& bucket, Segment& segment) noexcept {
        segment.availableNext = bucket.available;
        segment.availableLink = &bucket.available;
        if (bucket.available) bucket.available->availableLink = &segment.availableNext;
        bucket.available = &segment;
    }

    static void unlinkAvailable(Segment& segment) noexcept {
        if (!segment.availableLink) return;
        *segment.availableLink = segment.availableNext;
        if (segment.availableNext) {
            segment.availableNext->availableLink = segment.availableLink;
        }
        segment.availableLink = nullptr;
        segment.availableNext = nullptr;
    }

    static void linkEmpty(Bucket& bucket, Segment& segment, std::uint64_t nowMs) noexcept {
        if (segment.inEmptyList) return;
        segment.becameEmptyMs.store(nowMs, std::memory_order_relaxed);
        segment.emptyPrev = bucket.emptyTail;
        segment.emptyNext = nullptr;
        if (bucket.emptyTail) bucket.emptyTail->emptyNext = &segment;
        else bucket.emptyHead = &segment;
        bucket.emptyTail = &segment;
        segment.inEmptyList = true;
        ++bucket.emptyCount;
    }

    static void unlinkEmpty(Bucket& bucket, Segment& segment) noexcept {
        if (!segment.inEmptyList) return;
        // Frequent last-free / first-reuse cycle. The sole entry has no neighbours.
        if (bucket.emptyCount == 1) {
            bucket.emptyHead = bucket.emptyTail = nullptr;
            bucket.emptyCount = 0;
            segment.inEmptyList = false;
            return;
        }
        if (segment.emptyPrev) segment.emptyPrev->emptyNext = segment.emptyNext;
        else bucket.emptyHead = segment.emptyNext;
        if (segment.emptyNext) segment.emptyNext->emptyPrev = segment.emptyPrev;
        else bucket.emptyTail = segment.emptyPrev;
        segment.emptyPrev = nullptr;
        segment.emptyNext = nullptr;
        segment.inEmptyList = false;
        if (bucket.emptyCount > 0) --bucket.emptyCount;
    }

    static void unlinkFromBucketHead(Bucket& bucket, Segment& target) noexcept {
        auto** link = &bucket.head;
        while (auto* cur = *link) {
            if (cur == &target) {
                *link = cur->next;
                return;
            }
            link = &cur->next;
        }
    }

    static std::size_t normalizeShardCount(std::size_t count) noexcept {
        if (count <= 1) return 1;
        if (count >= kMaxShards) return kMaxShards;
        return bhcpp_bits::bit_ceil(count);
    }

    std::size_t bucketSlot(std::size_t sizeIdx, std::size_t shard) const noexcept {
        return sizeIdx * _shardCapacity + shard;
    }

    static std::size_t selectShardForNode(std::size_t mask,
                                          std::uint32_t node,
                                          NumaPolicy policy) noexcept {
        if (policy == NumaPolicy::Off || !multi_platforms::has_multiple_numa_nodes()) {
            return tlsShard() & mask;
        }
        const std::size_t totalShards = mask + 1;
        const std::size_t nodes = multi_platforms::numa_node_count();
        if (nodes <= 1 || totalShards < nodes) {
            return tlsShard() & mask;
        }
        const std::size_t perNode = totalShards / nodes;
        const std::size_t nodeIdx = static_cast<std::size_t>(node) % nodes;
        return nodeIdx * perNode + (tlsShard() % perNode);
    }

    ByteBlock allocateLocal(unsigned index, std::size_t bytes, bool zeroInitialize) {
        auto& bucket = _buckets[bucketSlot(index, 0)];
        if (!bucket) {
            const auto size = std::size_t{1} << index;
            const std::uint32_t node = (numaPolicy() != NumaPolicy::Off)
                ? multi_platforms::current_numa_node()
                : 0u;
            bucket = std::make_unique<Bucket>(
                size, policy_.maxIdleSegments, policy_.autoReclaimOnRelease, node);
            if (_highWaterShards == 0) _highWaterShards = 1;
            _bucketOrder[_bucketCount++] = size;
        }
        if (!bucket->available) {
            const std::uint32_t node = (numaPolicy() != NumaPolicy::Off)
                ? multi_platforms::current_numa_node()
                : bucket->numaNode;
            auto* segment = createSegment(bucket->blockSize, node);
            segment->bucket = bucket.get();
            segment->next = bucket->head;
            bucket->head = segment;
            ++bucket->segmentCount;
            linkAvailable(*bucket, *segment);
        }

        auto& segment = *bucket->available;
        if (segment.inEmptyList) unlinkEmpty(*bucket, segment);
        std::uint32_t slot;
        if (segment.freeSlot != noSlot) {
            slot = segment.freeSlot;
            std::memcpy(&segment.freeSlot, segment.data + static_cast<std::size_t>(slot) * segment.blockSize,
                        sizeof(segment.freeSlot));
        } else {
            slot = segment.nextUnused++;
        }
        const auto used = segment.usedCount.load(std::memory_order_relaxed) + 1;
        segment.usedCount.store(used, std::memory_order_relaxed);
        if (used == segment.capacity) unlinkAvailable(segment);
        segment.localRefs[slot] = 1;
        auto* data = segment.data + static_cast<std::size_t>(slot) * segment.blockSize;
        if (zeroInitialize) std::memset(data, 0, bytes);
        return ByteBlock(&segment, slot, static_cast<std::uint32_t>(bytes), data, false);
    }

    static void releaseLocal(Segment& segment, std::size_t slot) noexcept {
        const auto prev = segment.usedCount.load(std::memory_order_relaxed);
        const auto next = prev - 1;
        segment.usedCount.store(next, std::memory_order_relaxed);
        auto& bucket = *segment.bucket;
        if (prev == segment.capacity) linkAvailable(bucket, segment);
        std::memcpy(segment.data + slot * segment.blockSize, &segment.freeSlot,
                    sizeof(segment.freeSlot));
        segment.freeSlot = static_cast<std::uint32_t>(slot);
        if (next == 0) {
            linkEmpty(bucket, segment, poolNowMs());
            if (bucket.autoReclaimOnRelease && bucket.emptyCount > bucket.maxIdleSegments) {
                Segment* victim = bucket.emptyHead;
                if (victim && victim->usedCount.load(std::memory_order_relaxed) == 0) {
                    unlinkEmpty(bucket, *victim);
                    unlinkAvailable(*victim);
                    unlinkFromBucketHead(bucket, *victim);
                    --bucket.segmentCount;
                    ++bucket.reclaimedSegments;
                    bucket.reclaimedBytes += victim->storageSize;
                    delete victim;
                }
            }
        }
    }

    Segment* createSegment(std::size_t blockSize, std::uint32_t numaNode, bool localizable = false) const {
        const std::size_t minimumBytes = blockSize > _maxPreallocatedBlockSize
            ? blockSize
            : blockSize * (_pageSize / std::min(blockSize, _pageSize));
        const auto maxBytes = std::numeric_limits<std::size_t>::max();
        if (_pagesPerSegment > maxBytes / _pageSize) throw std::bad_alloc();
        const auto desiredBytes = std::max(minimumBytes, _pagesPerSegment * _pageSize);
        const auto remainder = desiredBytes % _pageSize;
        const auto padding = remainder ? _pageSize - remainder : 0;
        if (desiredBytes > maxBytes - padding) throw std::bad_alloc();
        const auto storageBytes = desiredBytes + padding;
        const std::size_t slotCount = std::max<std::size_t>(1, storageBytes / blockSize);
        if (slotCount > ByteBlock::kAdjustedBit) throw std::bad_alloc();
        const NumaPolicy policy = numaPolicy();
        auto* arenaSet = hugeArenaSet_.load(std::memory_order_acquire);
        auto* arena = arenaSet ? arenaSet->arenaFor(numaNode, policy) : nullptr;
        return new Segment(blockSize, slotCount, slotCount * blockSize, synchronized_,
                           arena, numaNode, policy, localizable);
    }

    static void returnCached(void*, CacheToken token) noexcept {
        token.segment->cacheOwners[token.slot] = nullptr;
        releaseSlot(*token.segment, token.slot);
    }

    // Called only after the preferred bucket could not be locked immediately.
    // Borrow existing storage from a bounded set of buckets in the same L3.
    // Borrowed slots retain their actual bucket and bypass the caller's cache.
    ByteBlock tryBorrow(const Bucket& preferred, std::size_t bytes, bool zeroInitialize) {
        if (!bh_pool::poolSiblingBorrowing()) return {};
        const auto& context = bh_pool::poolThreadContext();
        const auto index = sizeClass(preferred.blockSize);
        for (std::size_t i = 0; i < context.siblingCount; ++i) {
            if (context.siblingShards[i] >= _shardCapacity - kMaxShards) continue;
            const auto shard = kMaxShards + context.siblingShards[i];
            auto* bucket = _bucketPtrs[bucketSlot(index, shard)].load(std::memory_order_acquire);
            if (!bucket || bucket->ownerCluster != context.clusterIndex || !bucket->lock.tryReadLock()) continue;
            std::size_t slot = 0;
            bool wasEmpty = false;
            auto* segment = findSlot(*bucket, slot, wasEmpty);
            bucket->lock.readUnlock();
            if (!segment) continue;
            if (wasEmpty) {
                CatalogGuard write(bucket->lock, true, true);
                if (segment->inEmptyList && segment->usedCount.load(std::memory_order_acquire) != 0) {
                    unlinkEmpty(*bucket, *segment);
                }
            }
            auto* data = segment->data + slot * segment->blockSize;
            if (zeroInitialize) std::memset(data, 0, bytes);
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
            bucket->counters.borrowedAllocations.fetch_add(1, std::memory_order_relaxed);
#endif
            return ByteBlock(segment, static_cast<std::uint32_t>(slot), static_cast<std::uint32_t>(bytes), data, false);
        }
        return {};
    }

    ByteBlock allocateFromSelectedBucket(Bucket& bucket, unsigned index, std::size_t bytes,
                                         bool zeroInitialize, bool local, LocalCache::Owner* owner) {
        auto block = owner ? refillCache(bucket, index, bytes, zeroInitialize, owner)
                           : allocateFromBucket(bucket, bytes, zeroInitialize, local);
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
        if (local) block._segment->bucket->counters.allocations.fetch_add(1, std::memory_order_relaxed);
#endif
        return block;
    }

    ByteBlock refillCache(Bucket& bucket, unsigned index, std::size_t bytes,
                          bool zeroInitialize, LocalCache::Owner* owner) {
        CacheToken token;
        {
            // Reserve a batch under one catalog lock. Slots stay owned by the
            // bucket until the local cache returns them to the shared slab.
            if (!bucket.lock.tryWriteLock()) {
                if (auto borrowed = tryBorrow(bucket, bytes, zeroInitialize)) return borrowed;
                bucket.lock.writeLock();
            }
            CatalogGuard guard(bucket.lock, true, SmartLock::adopt);
            typename LocalCache::Reservation reservation{owner, index};
            for (std::size_t i = 0; i < LocalCache::refill(index); ++i) {
                std::size_t slot = 0;
                bool wasEmpty = false;
                auto* segment = findSlot(bucket, slot, wasEmpty);
                if (!segment) {
                    segment = createSegment(bucket.blockSize, bucket.numaNode, true);
                    segment->bucket = &bucket;
                    segment->ownerPool = bucket.ownerPool;
                    segment->ownerCluster = bucket.ownerCluster;
                    segment->ownerShard = bucket.ownerShard;
                    segment->next = bucket.head;
                    bucket.head = segment;
                    ++bucket.segmentCount;
                    publishCandidate(bucket, *segment);
                    if (!tryAcquireSlot(*segment, slot, wasEmpty)) {
                        removeCandidate(bucket, *segment);
                        unlinkFromBucketHead(bucket, *segment);
                        --bucket.segmentCount;
                        delete segment;
                        throw std::runtime_error("BlockMemPool failed to reserve a batch");
                    }
                    bucket.hint.store(segment, std::memory_order_relaxed);
                } else if (wasEmpty && segment->inEmptyList && segment->usedCount.load(std::memory_order_acquire) != 0) {
                    unlinkEmpty(bucket, *segment);
                }
                CacheToken reserved{segment, static_cast<std::uint32_t>(slot)};
                reserved.segment->cacheOwners[reserved.slot] = owner;
                reservation.push(reserved);
            }
            (void)LocalCache::pop(owner, index, token);
        }
        return activateCached(token, bytes, zeroInitialize);
    }

    static ByteBlock activateCached(CacheToken token, std::size_t bytes, bool zeroInitialize) noexcept {
        token.segment->refCounts[token.slot].store(1, std::memory_order_relaxed);
        auto* data = token.segment->data + static_cast<std::size_t>(token.slot) * token.segment->blockSize;
        if (zeroInitialize) std::memset(data, 0, bytes);
        return ByteBlock(token.segment, token.slot, static_cast<std::uint32_t>(bytes), data, false);
    }

#ifdef BH_POOL_EXPERIMENTAL_UNBOUND
    // One small stack per class from 64 B to 4096 B, no speculative refill.
    // A retained bitmap bit pins its segment until reuse or explicit drain.
    static constexpr unsigned kUnboundMin = 6; // global minimum block is 64 B
    static constexpr unsigned kUnboundMax = 12;
    static constexpr unsigned kUnboundDepth = 8;
    struct UnboundCache {
        struct Bin {
            CacheToken slots[kUnboundDepth];
            unsigned count = 0;
        };
        Bin bins[kUnboundMax - kUnboundMin + 1]{};
        std::size_t shard = kMaxShards;
        bh_pool::PoolThreadCleanup cleanup{&flushUnbound, nullptr};
        UnboundCache() { bh_pool::addPoolThreadCleanup(&cleanup); }
        ~UnboundCache() {
            bh_pool::removePoolThreadCleanup(&cleanup);
            unboundDestroyed_ = true;
            flushUnbound();
        }
    };
    inline static thread_local UnboundCache* unbound_ = nullptr;
    inline static thread_local bool unboundDestroyed_ = false;

    static void flushUnbound() noexcept {
        auto* cache = std::exchange(unbound_, nullptr);
        if (!cache) return;
        for (auto& bin : cache->bins) {
            while (bin.count) {
                auto token = bin.slots[--bin.count];
                releaseSlot(*token.segment, token.slot);
            }
        }
    }
    static UnboundCache* unboundCache(std::size_t shard) noexcept {
        if (unbound_ && unbound_->shard == shard) return unbound_;
        if (unboundDestroyed_) return nullptr;
        flushUnbound();
        thread_local UnboundCache cache;
        cache.shard = shard;
        unbound_ = &cache;
        return unbound_;
    }

#endif
    static void releaseShared(Segment& segment, std::uint32_t slot) noexcept {
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
        if (segment.ownerCluster != std::numeric_limits<std::size_t>::max()) {
            segment.bucket->counters.releases.fetch_add(1, std::memory_order_relaxed);
            auto* owner = segment.cacheOwners ? static_cast<typename LocalCache::Owner*>(segment.cacheOwners[slot]) : nullptr;
            const auto& context = bh_pool::poolThreadContext();
            if ((owner && owner != LocalCache::current() &&
                 (!context.bound || context.localShardId != owner->shard)) ||
                (!owner && (!context.bound || kMaxShards + context.localShardId != segment.ownerShard)))
                segment.bucket->counters.remoteFrees.fetch_add(1, std::memory_order_relaxed);
        }
#endif
        if (segment.cacheOwners) {
            if (auto* owner = static_cast<typename LocalCache::Owner*>(segment.cacheOwners[slot])) {
#ifdef BH_POOL_EXPERIMENTAL_UNBOUND
                LocalCache::recycle(owner, bhcpp_bits::countr_zero(segment.blockSize), CacheToken{&segment, slot});
#else
                LocalCache::recycle(owner, sizeClass(segment.blockSize), CacheToken{&segment, slot});
#endif
                return;
            }
        }
#ifdef BH_POOL_EXPERIMENTAL_UNBOUND
        releaseUncached(segment, slot);
    }

    static void releaseUncached(Segment& segment, std::uint32_t slot) noexcept {
        if (auto* cache = unbound_; cache && segment.ownerShard == cache->shard &&
            segment.blockSize <= (1u << kUnboundMax) && segment.ownerPool->cacheLifetimeSafe_ &&
            segment.ownerPool->numaPolicy() == NumaPolicy::Off &&
            !bh_pool::poolThreadContext().bound &&
            bh_pool::poolLocalityMode() == bh_pool::PoolLocalityMode::LocalCache) {
            auto& bin = cache->bins[bhcpp_bits::countr_zero(segment.blockSize) - kUnboundMin];
            if (bin.count < kUnboundDepth) {
                bin.slots[bin.count++] = {&segment, slot};
                return;
            }
        }
#endif
        releaseSlot(segment, slot);
    }

    ByteBlock allocateFromBucket(Bucket& bucket, std::size_t bytes, bool zeroInitialize, bool local) {
        std::size_t slot = 0;
        Segment* segment = nullptr;
        bool wasEmpty = false;
        bool createdUnderLock = false;
        if (local && !bucket.lock.tryReadLock()) {
            if (auto borrowed = tryBorrow(bucket, bytes, zeroInitialize)) return borrowed;
            bucket.lock.readLock();
        } else if (!local) {
            bucket.lock.readLock();
        }
        segment = findSlot(bucket, slot, wasEmpty);
        bucket.lock.readUnlock();

        if (!segment) {
            CatalogGuard write(bucket.lock, true, synchronized_);
            segment = findSlot(bucket, slot, wasEmpty);
            if (!segment) {
                segment = createSegment(bucket.blockSize, bucket.numaNode,
                    bucket.ownerCluster != std::numeric_limits<std::size_t>::max());
                segment->bucket = &bucket;
                segment->ownerPool = bucket.ownerPool;
                segment->ownerCluster = bucket.ownerCluster;
                segment->ownerShard = bucket.ownerShard;
                segment->next = bucket.head;
                bucket.head = segment;
                ++bucket.segmentCount;
                publishCandidate(bucket, *segment);
                bool newEmpty = false;
                if (!tryAcquireSlot(*segment, slot, newEmpty)) {
                    removeCandidate(bucket, *segment);
                    unlinkFromBucketHead(bucket, *segment);
                    --bucket.segmentCount;
                    delete segment;
                    throw std::runtime_error("BlockMemPool failed to acquire a new slot");
                }
                wasEmpty = false;
                bucket.hint.store(segment, std::memory_order_relaxed);
                createdUnderLock = true;
            }
        }

        // An empty segment may have been linked into the reclaim queue; remove
        // it lazily once an allocator successfully acquires its first slot.
        if (wasEmpty && !createdUnderLock) {
            // inEmptyList is guarded by the bucket write lock; never read it
            // unlocked (a stale read could skip unlinking and let clear() delete
            // an empty-list segment after a later release).
            CatalogGuard write(bucket.lock, true, synchronized_);
            if (segment->inEmptyList && segment->usedCount.load(std::memory_order_acquire) != 0) {
                unlinkEmpty(bucket, *segment);
            }
        }

        auto* data = segment->data + slot * segment->blockSize;
        if (zeroInitialize) std::memset(data, 0, bytes);
        return ByteBlock(segment, static_cast<std::uint32_t>(slot), static_cast<std::uint32_t>(bytes), data, false);
    }

    static std::size_t tlsShard() noexcept {
        static std::atomic<std::size_t> next{0};
        thread_local const std::size_t id = next.fetch_add(1, std::memory_order_relaxed);
        return id;
    }

    // Scans the bucket's lock-free non-full candidate index, falling back to the
    // bucket segment chain if all candidate slots are occupied/stale. Called
    // with bucket.lock held (read or write) so deletion is excluded.
    static Segment* findSlot(Bucket& bucket, std::size_t& slot, bool& wasEmpty) noexcept {
        auto clearIfFull = [&](std::atomic<Segment*>& candidate, Segment* s) {
            if (s && s->usedCount.load(std::memory_order_acquire) >= s->capacity) {
                Segment* expected = s;
                candidate.compare_exchange_strong(expected, nullptr,
                                                  std::memory_order_acq_rel,
                                                  std::memory_order_relaxed);
            }
        };
        if (auto* hinted = bucket.hint.load(std::memory_order_relaxed)) {
            if (tryAcquireSlot(*hinted, slot, wasEmpty)) {
                if (bucket.hint.load(std::memory_order_relaxed) == hinted &&
                    hinted->usedCount.load(std::memory_order_acquire) >= hinted->capacity) {
                    bucket.hint.store(nullptr, std::memory_order_relaxed);
                }
                return hinted;
            }
            if (hinted->usedCount.load(std::memory_order_acquire) >= hinted->capacity) {
                bucket.hint.compare_exchange_strong(hinted, nullptr,
                                                    std::memory_order_relaxed);
            }
        }
        for (auto& candidate : bucket.candidates) {
            Segment* s = candidate.load(std::memory_order_acquire);
            if (!s) continue;
            if (tryAcquireSlot(*s, slot, wasEmpty)) {
                if (bucket.hint.load(std::memory_order_relaxed) != s) {
                    bucket.hint.store(s, std::memory_order_relaxed);
                }
                clearIfFull(candidate, s);
                return s;
            }
            clearIfFull(candidate, s);
        }
        for (auto* segment = bucket.head; segment; segment = segment->next) {
            if (tryAcquireSlot(*segment, slot, wasEmpty)) {
                if (bucket.hint.load(std::memory_order_relaxed) != segment) {
                    bucket.hint.store(segment, std::memory_order_relaxed);
                }
                publishCandidate(bucket, *segment);
                return segment;
            }
        }
        return nullptr;
    }

    static bool tryAcquireSlot(Segment& segment, std::size_t& slotIndex,
                               bool& wasEmpty) noexcept {
        if (segment.usedCount.load(std::memory_order_relaxed) >= segment.capacity) {
            return false;
        }
        const std::uint32_t words = segment.bitmapWordCount;
        const std::uint32_t start = static_cast<std::uint32_t>(tlsShard() % words);
        for (std::uint32_t offset = 0; offset < words; ++offset) {
            const std::uint32_t wordIndex = (start + offset) < words
                ? (start + offset)
                : (start + offset - words);
            uint64_t word = segment.bitmap[wordIndex].load(std::memory_order_relaxed);
            while (word != UINT64_MAX) {
                const std::size_t bitIndex = foudations::find_first_zero_bit(word);
                const std::size_t candidateIndex = static_cast<std::size_t>(wordIndex) * 64 + bitIndex;
                if (candidateIndex >= segment.capacity) {
                    break;
                }
                const uint64_t desired = word | (uint64_t(1) << bitIndex);
                if (segment.bitmap[wordIndex].compare_exchange_weak(
                        word, desired, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                    segment.refCounts[candidateIndex].store(1, std::memory_order_release);
                    if (segment.usedCount.fetch_add(1, std::memory_order_acq_rel) == 0) {
                        wasEmpty = true;
                        segment.becameEmptyMs.store(0, std::memory_order_relaxed);
                    }
                    slotIndex = candidateIndex;
                    return true;
                }
            }
        }
        return false;
    }

    static void releaseSlot(Segment& segment, std::size_t slotIndex) noexcept {
        const std::size_t wordIndex = slotIndex / 64;
        const std::size_t bitIndex = slotIndex % 64;
        const uint64_t mask = uint64_t(1) << bitIndex;
        Bucket* bucketPtr = segment.bucket;
        if (bucketPtr && bucketPtr->hint.load(std::memory_order_relaxed) == nullptr) {
            bucketPtr->hint.store(&segment, std::memory_order_relaxed);
        }
        segment.refCounts[slotIndex].store(0, std::memory_order_release);
        segment.bitmap[wordIndex].fetch_and(~mask, std::memory_order_release);
        // Keep this slot's count as a lifetime pin until the final access.
        // Otherwise a second releaser can empty and reclaim the segment
        // before a delayed full -> non-full publisher touches it.
        auto used = segment.usedCount.load(std::memory_order_acquire);
        while (used > 1) {
            if (used == segment.capacity) publishCandidate(*bucketPtr, segment);
            if (segment.usedCount.compare_exchange_weak(used, used - 1,
                    std::memory_order_acq_rel, std::memory_order_acquire))
                return; // Do not dereference segment after dropping the pin.
        }

        Segment* victim = nullptr;
        {
            Bucket& bucket = *bucketPtr;
            CatalogGuard bucketWrite(bucket.lock, true, true);
            // Another allocation may have reused the bitmap bit while we
            // waited. Only the actual last releaser links an empty segment.
            const auto prev = segment.usedCount.fetch_sub(1, std::memory_order_acq_rel);
            if (prev != 1) {
                if (prev == segment.capacity) publishCandidate(bucket, segment);
                return;
            }
            if (segment.usedCount.load(std::memory_order_acquire) == 0 &&
                !segment.inEmptyList) {
                publishCandidate(bucket, segment);
                linkEmpty(bucket, segment, poolNowMs());
                const std::uint32_t maxIdle =
                    bucket.maxIdleSegments.load(std::memory_order_relaxed);
                if (bucket.autoReclaimOnRelease.load(std::memory_order_relaxed) &&
                    bucket.emptyCount > maxIdle) {
                    // Empty list is FIFO by becameEmpty time; reclaim at most
                    // one oldest segment per release.
                    Segment* oldest = bucket.emptyHead;
                    if (oldest && oldest != &segment &&
                        oldest->usedCount.load(std::memory_order_acquire) == 0) {
                        unlinkEmpty(bucket, *oldest);
                        removeCandidate(bucket, *oldest);
                        unlinkFromBucketHead(bucket, *oldest);
                        if (bucket.hint.load(std::memory_order_relaxed) == oldest) {
                            bucket.hint.store(nullptr, std::memory_order_relaxed);
                        }
                        --bucket.segmentCount;
                        ++bucket.reclaimedSegments;
                        bucket.reclaimedBytes += oldest->storageSize;
                        victim = oldest;
                    }
                }
            }
        }
        delete victim;
    }

    static void destroyBucket(Bucket* bucket) noexcept {
        if (bucket == nullptr) {
            return;
        }

        Segment* current = bucket->head;

        while (current != nullptr) {
            Segment* next = current->next;
            delete current;
            current = next;
        }
    }

private:
    const std::size_t _pageSize;
    const std::size_t _minBlockSize;
    const std::size_t _maxPreallocatedBlockSize;
    const std::size_t _pagesPerSegment;
    const bool synchronized_;
    const bool localityEnabled_;
    bool cacheLifetimeSafe_ = false;
    std::atomic<std::uint8_t> numaPolicy_{
        static_cast<std::uint8_t>(multi_platforms::default_numa_policy())
    };
    inline static std::atomic<block_pool_detail::NumaHugePageArenaSet*> hugeArenaSet_{nullptr};

    mutable RWSmartLock _bucketMapLock;
    PoolReclaimPolicy policy_;
    // Power-of-two bins bootstrap the allocator without allocating through itself.
    static constexpr auto bucketSlots = std::numeric_limits<std::size_t>::digits;
    const std::size_t _shardCapacity;
    std::atomic<std::size_t> _shardMask;
    std::size_t _highWaterShards = 0;
    std::unique_ptr<std::unique_ptr<Bucket>[]> _buckets;
    std::unique_ptr<std::atomic<Bucket*>[]> _bucketPtrs;
    std::array<std::size_t, bucketSlots> _bucketOrder{};
    std::size_t _bucketCount = 0;
};

// Named spelling for shared pools. The existing BlockMemPool API is equally thread-safe.
using ThreadSafeBlockMemPool = BlockMemPool;

template<typename T>
inline std::size_t BlockMemPool::Block<T>::use_count() const noexcept {
    if (_segment == nullptr) {
        return 0;
    }
    return _segment->synchronized
        ? _segment->refCounts[slotIndex()].load(std::memory_order_acquire)
        : _segment->localRefs[slotIndex()];
}

template<typename T>
inline void BlockMemPool::Block<T>::retain() noexcept {
    if (_segment == nullptr) {
        return;
    }
    if (_segment->synchronized)
        _segment->refCounts[slotIndex()].fetch_add(1, std::memory_order_relaxed);
    else
        ++_segment->localRefs[slotIndex()];
}

template<typename T>
inline void BlockMemPool::Block<T>::release() noexcept {
    if (_segment == nullptr) {
        return;
    }

    if (!_segment->synchronized) {
        if (--_segment->localRefs[slotIndex()] == 0)
            BlockMemPool::releaseLocal(*_segment, slotIndex());
    } else if (_segment->refCounts[slotIndex()].fetch_sub(1, std::memory_order_acq_rel) == 1) {
        BlockMemPool::releaseShared(*_segment, slotIndex());
    }

    detach();
}
