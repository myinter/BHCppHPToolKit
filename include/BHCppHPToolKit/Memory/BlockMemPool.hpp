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
#include "BlockSizeClasses.hpp"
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
    struct CacheToken {
        Segment* segment = nullptr;
        std::uint8_t* data = nullptr;
        std::uint32_t slot = 0;
    };
    struct CacheTag {};
    // Cache through 32 KiB; larger allocations go directly to their bucket.
    static constexpr std::size_t kCacheKeys = 40;
    struct CacheLink {
        static void* address(CacheToken) noexcept;
        static CacheToken token(void*) noexcept;
        static std::size_t key(CacheToken) noexcept;
        static std::size_t keyFromNode(void*) noexcept;
        static constexpr std::size_t bytes(std::size_t key, std::size_t) noexcept {
            return block_pool_detail::BlockSizeClasses::bytes(static_cast<unsigned>(key));
        }
    };
    using LocalCache = bh_pool::detail::PoolLocalCache<CacheTag, CacheToken, kCacheKeys, 0, CacheLink>;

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
        return bh_pool::detail::OSPageAllocator::numaNodes();
    }

    // Automatically enables NumaPolicy::Preferred on multi-NUMA servers, Off on single-node/UMA hosts.
    static NumaPolicy defaultNumaPolicy() noexcept {
        return bh_pool::detail::OSPageAllocator::defaultNumaPolicy();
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
        if (hugePageShift_.load(std::memory_order_relaxed))
            throw std::logic_error("BlockMemPool HugeTLB is already enabled");
        // Fail during configuration if the requested huge pages are unavailable.
        const auto shift = static_cast<unsigned>(size);
        auto probe = bh_pool::detail::OSPageAllocator::mapSegment(std::size_t{1} << shift, 0,
                                                                  defaultNumaPolicy(), shift);
        bh_pool::detail::OSPageAllocator::unmap(probe);
        hugePageShift_.store(shift, std::memory_order_release);
        return true;
    }

    static BlockMemPool& global() {
        // Keep the global pool alive until process exit to avoid static destruction UAF.
        static auto* const pool = [] {
            auto* p = bh_pool::detail::OSPageAllocator::create<BlockMemPool>(16, 4096, 1, true, 0, true);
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
    static void flushCurrentPoolCache() noexcept { LocalCache::flushCurrent(); }

#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
    std::vector<bh_pool::PoolShardSample> localityStats() const {
        std::vector<bh_pool::PoolShardSample> result;
        if (!_bucketPtrs) return result;
        for (std::size_t size = 0; size < bucketSlots; ++size)
            for (std::size_t shard = kMaxShards; shard < _shardCapacity; ++shard)
                if (auto* b = _bucketPtrs[bucketSlot(size, shard)].load(std::memory_order_acquire))
                    result.push_back(b->counters.sample(b->ownerCluster, std::bit_width(b->blockSize - 1)));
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
              std::max(static_cast<std::size_t>(std::max(1u, std::thread::hardware_concurrency())) * bh_pool::poolShardsPerCpu,
                       bh_pool::poolThreadContext().shardCount) : 0) : 1),
          _shardMask(synchronized
                         ? ((shardCount == 0
                                 ? std::max(kDefaultShards, recommendedShardCount())
                                 : normalizeShardCount(shardCount)) - 1)
                         : 0),
          _buckets(bucketSlots * _shardCapacity),
          _bucketPtrs(synchronized ? bucketSlots * _shardCapacity : 0) {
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
        if (_shardMask.exchange(normalized - 1, std::memory_order_acq_rel) != normalized - 1)
            bh_pool::invalidatePoolRoutes();
        return normalized;
    }

    NumaPolicy numaPolicy() const noexcept {
        return static_cast<NumaPolicy>(numaPolicy_.load(std::memory_order_relaxed));
    }

    void setNumaPolicy(NumaPolicy policy) noexcept {
        const NumaPolicy effective = supportsNuma() ? policy : NumaPolicy::Off;
        const auto value = static_cast<std::uint8_t>(effective);
        if (numaPolicy_.exchange(value, std::memory_order_acq_rel) != value)
            bh_pool::invalidatePoolRoutes();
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
        if (cacheLifetimeSafe_ && requestedBytes && requestedBytes <= maxBlockBytes) {
            const auto key = block_pool_detail::BlockSizeClasses::index(requestedBytes);
            CacheToken token;
            if (LocalCache::fastPop(this, key, token)) [[likely]] {
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
                if (token.segment->ownerCluster != std::numeric_limits<std::size_t>::max())
                    token.segment->bucket->counters.allocations.fetch_add(1, std::memory_order_relaxed);
#endif
                return activateCached(token, requestedBytes, zeroInitialize);
            }
        }
        return allocateSlow(requestedBytes, zeroInitialize);
    }

    // Experimental exclusive allocation. Return the exact pointer to this
    // pool once. No Block may share or release it.
    void* allocateRaw(std::size_t bytes) {
        if (!bytes) return nullptr;
        static_assert(alignof(RawHeader) <= 16);
        if (bytes > maxBlockBytes - sizeof(RawHeader)) throw std::bad_alloc();
        const auto total = bytes + sizeof(RawHeader);
        CacheToken token;
        ByteBlock block = LocalCache::fastPop(this, block_pool_detail::BlockSizeClasses::index(total), token)
            ? activateCached(token, total, false, true)
            : allocateSlow(total, false, true);
        auto* header = ::new (block._data) RawHeader{block._segment, block.slotIndex()};
        block.detach();
        return header + 1;
    }
    void deallocateRaw(void* pointer) noexcept {
        if (!pointer) return;
        const auto header = *(static_cast<RawHeader*>(pointer) - 1);
        if (header.segment->synchronized)
            releaseShared(*header.segment, header.slot, reinterpret_cast<std::uint8_t*>(pointer) - sizeof(RawHeader));
        else releaseLocal(*header.segment, header.slot);
    }

private:
    struct alignas(std::max_align_t) RawHeader { Segment* segment; std::uint32_t slot; };
    [[gnu::noinline]] ByteBlock allocateSlow(std::size_t requestedBytes, bool zeroInitialize, bool raw = false) {
        if (requestedBytes == 0) {
            return {};
        }
        if (requestedBytes > maxBlockBytes) {
            throw std::bad_alloc();
        }

        const auto epoch = bh_pool::poolRoutingEpoch();
        const auto index = sizeClass(std::max(requestedBytes, _minBlockSize));
        if (!synchronized_) return allocateLocal(index, requestedBytes, zeroInitialize, raw);
        const auto& context = bh_pool::poolThreadContext();
        const auto mode = localityEnabled_ && context.bound
            ? bh_pool::poolLocalityMode() : bh_pool::PoolLocalityMode::Legacy;
        const bool local = mode != bh_pool::PoolLocalityMode::Legacy;
        if (local) {
            if (context.localShardId >= _shardCapacity - kMaxShards)
                throw std::invalid_argument("pool CPU outside frozen topology");
        }
        const std::size_t mask = _shardMask.load(std::memory_order_relaxed);
        const NumaPolicy policy = numaPolicy();
        const std::uint32_t node = local ? context.numaNode :
            ((policy != NumaPolicy::Off && (bh_pool::detail::OSPageAllocator::numaNodes() > 1))
                ? bh_pool::detail::OSPageAllocator::currentNode() : 0u);
        const std::size_t shard = local ? kMaxShards + context.localShardId :
            selectShardForNode(mask, node, policy);
        LocalCache::Owner* owner = nullptr;
        if (cacheLifetimeSafe_ && index < kCacheKeys &&
            bh_pool::poolLocalityMode() == bh_pool::PoolLocalityMode::LocalCache) {
            owner = LocalCache::owner(this, &returnCached, shard, epoch);
            CacheToken token;
            if (owner && LocalCache::pop(owner, index, token)) {
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
                if (token.segment->ownerCluster != std::numeric_limits<std::size_t>::max())
                    token.segment->bucket->counters.allocations.fetch_add(1, std::memory_order_relaxed);
#endif
                return activateCached(token, requestedBytes, zeroInitialize, raw);
            }
        }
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
                return allocateFromSelectedBucket(*bucket, index, requestedBytes, zeroInitialize, true, owner, raw);
        }
        if (auto* bucket = _bucketPtrs[slot].load(std::memory_order_acquire)) {
            if (local && cacheLifetimeSafe_) cached.buckets[index] = bucket;
            return allocateFromSelectedBucket(*bucket, index, requestedBytes, zeroInitialize, local, owner, raw);
        }
        const auto bucketSize = block_pool_detail::BlockSizeClasses::bytes(index);
        Bucket* bucketPtr = nullptr;
        {
            CatalogGuard write(_bucketMapLock, true, synchronized_);
            auto& bucket = _buckets[slot];
            if (!bucket) {
                bool seen = false;
                for (std::size_t s = 0; s < _highWaterShards; ++s) {
                    if (_buckets[bucketSlot(index, s)]) { seen = true; break; }
                }
                bucket = bh_pool::detail::MetaPtr<Bucket>(bh_pool::detail::OSPageAllocator::create<Bucket>(
                    bucketSize, policy_.maxIdleSegments, policy_.autoReclaimOnRelease, node));
                bucket->ownerPool = this;
                bucket->ownerShard = shard;
                if (local) bucket->ownerCluster = context.clusterIndex;
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
                if (local) bucket->counters.attach(context.clusterIndex,
                    std::bit_width(bucketSize - 1), "BlockMemPool");
#endif
                if (shard + 1 > _highWaterShards) _highWaterShards = shard + 1;
                if (!seen) _bucketOrder[_bucketCount++] = bucketSize;
                _bucketPtrs[slot].store(bucket.get(), std::memory_order_release);
            }
            bucketPtr = bucket.get();
        }
        if (local && cacheLifetimeSafe_) cached.buckets[index] = bucketPtr;
        return allocateFromSelectedBucket(*bucketPtr, index, requestedBytes, zeroInitialize, local, owner, raw);
    }

public:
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
            const auto idx = sizeClass(_bucketOrder[i]);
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
            const auto idx = sizeClass(size);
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
            const auto idx = sizeClass(_bucketOrder[i]);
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
            const auto idx = sizeClass(_bucketOrder[i]);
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
            const auto idx = sizeClass(_bucketOrder[i]);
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
        if (cacheLifetimeSafe_) LocalCache::flushCurrent(this);
        PoolReclaimResult result;
        std::size_t purged = 0;
        Segment* toDeleteHead = nullptr;
        {
            CatalogGuard read(_bucketMapLock, false, synchronized_);
            for (std::size_t i = 0; i < _bucketCount; ++i) {
                if (policy.maxReclaimPerCall > 0 && result.segments >= policy.maxReclaimPerCall) {
                    break;
                }
                const auto idx = sizeClass(_bucketOrder[i]);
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
                    // Retained idle segments keep their address space. Discard
                    // only whole payload pages; metadata and live slots stay
                    // mapped. A later allocation faults the pages back in.
                    const auto purgeDelay = std::min<std::uint64_t>(1000, policy.idleCooldownMs);
                    for (auto* seg = bucket->emptyHead; seg; seg = seg->emptyNext) {
                        if (policy.maxReclaimPerCall && purged >= policy.maxReclaimPerCall) break;
                        const auto emptyAt = seg->becameEmptyMs.load(std::memory_order_relaxed);
                        if (seg->usedCount.load(std::memory_order_acquire) != 0 ||
                            seg->purged.load(std::memory_order_relaxed) ||
                            nowMs < emptyAt || nowMs - emptyAt < purgeDelay) continue;
                        purgeSegment(*seg);
                        if (seg->purged.load(std::memory_order_relaxed)) ++purged;
                    }
                }
            }
        }
        while (toDeleteHead) {
            Segment* next = toDeleteHead->next;
            destroySegment(toDeleteHead);
            toDeleteHead = next;
        }
        return result;
    }

    // Reclaim idle segments only. Existing block handles remain valid.
    void clear() noexcept {
        if (cacheLifetimeSafe_) LocalCache::flushCurrent(this);
        Segment* toDeleteHead = nullptr;
        {
            CatalogGuard write(_bucketMapLock, true, synchronized_);
            std::size_t retained = 0;
            for (std::size_t i = 0; i < _bucketCount; ++i) {
                const auto size = _bucketOrder[i];
                const auto idx = sizeClass(size);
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
            destroySegment(toDeleteHead);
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

    struct Segment {
        Segment(std::size_t slotSize, std::size_t slotCount, std::size_t storageBytes,
                bool sync, bh_pool::detail::OSPageAllocator::Mapping map,
                std::uint8_t* payload, std::atomic<std::uint32_t>* refs,
                std::uint32_t* locals, std::atomic<std::uint64_t>* bits) noexcept
            : mapping(map), data(payload), refCounts(refs), localRefs(locals), bitmap(bits),
              storageSize(storageBytes), inverseSize(UINT64_MAX / slotSize + 1),
              sizeClassIndex(static_cast<std::uint8_t>(block_pool_detail::BlockSizeClasses::index(slotSize))),
              blockSize(static_cast<std::uint32_t>(slotSize)),
              capacity(static_cast<std::uint32_t>(slotCount)),
              bitmapWordCount(static_cast<std::uint32_t>((slotCount + 63) / 64)), synchronized(sync) {}

        bh_pool::detail::OSPageAllocator::Mapping mapping;
        std::uint8_t* const data;
        std::atomic<std::uint32_t>* const refCounts;
        std::uint32_t* const localRefs;
        std::atomic<std::uint64_t>* const bitmap;
        // A cache owns an entire segment until its final reserved slot returns.
        // Shared allocations never acquire slots from an owned segment.
        std::atomic<typename LocalCache::Owner*> cacheOwner{nullptr};
        std::size_t storageSize = 0;
        const std::uint64_t inverseSize;
        const std::uint8_t sizeClassIndex;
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
        // 0 = active, 1 = purged, 2 = restoring page accounting.
        std::atomic<unsigned char> purged{0};
        bool inEmptyList = false;
        const bool synchronized;
    };

    static void destroySegment(Segment* segment) noexcept {
        if (!segment) return;
        const auto mapping = segment->mapping;
        segment->~Segment();
        bh_pool::detail::OSPageAllocator::unmap(mapping);
    }

    static std::size_t payloadPageBytes(const Segment& segment) noexcept {
        const auto page = multi_platforms::os_page_size();
        return ((segment.storageSize - 1) / page + 1) * page;
    }

    // Readers can reserve different slots under the same bucket read lock.
    // Finish restoring the whole payload before any of them uses its pages.
    static void restoreSegment(Segment& segment) noexcept {
        auto state = segment.purged.load(std::memory_order_acquire);
        if (!state) return;
        if (state == 1 && segment.purged.compare_exchange_strong(
                state, 2, std::memory_order_acq_rel, std::memory_order_acquire)) {
            bh_pool::detail::OSPageAllocator::reuse(segment.data, payloadPageBytes(segment));
            segment.purged.store(0, std::memory_order_release);
            return;
        }
        while (segment.purged.load(std::memory_order_acquire) != 0) {}
    }

    // Called only while the bucket is exclusively locked and usedCount is zero.
    static void purgeSegment(Segment& segment) noexcept {
        if (segment.purged.load(std::memory_order_relaxed)) return;
        // Payload starts on a page boundary and is the last layout member;
        // its final page may include unused mapping padding.
        const auto bytes = payloadPageBytes(segment);
        if (bh_pool::detail::OSPageAllocator::purge(segment.data, bytes)) {
            // Local free links live in the discarded payload.
            segment.freeSlot = noSlot;
            segment.nextUnused = 0;
            segment.purged.store(1, std::memory_order_release);
        }
    }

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

    static unsigned sizeClass(std::size_t bytes) {
        if (!bytes || bytes > maxBlockBytes) throw std::bad_alloc();
        return block_pool_detail::BlockSizeClasses::index(bytes);
    }

    static std::size_t normalizeMinBlockSize(std::size_t bytes) {
        return block_pool_detail::BlockSizeClasses::bytes(sizeClass(std::max<std::size_t>(16, bytes)));
    }

    static std::size_t normalizeMaxBlockSize(std::size_t bytes, std::size_t minimum) {
        return block_pool_detail::BlockSizeClasses::bytes(sizeClass(std::max(bytes, minimum)));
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
        if (policy == NumaPolicy::Off || !(bh_pool::detail::OSPageAllocator::numaNodes() > 1)) {
            return tlsShard() & mask;
        }
        const std::size_t totalShards = mask + 1;
        const std::size_t nodes = bh_pool::detail::OSPageAllocator::numaNodes();
        if (nodes <= 1 || totalShards < nodes) {
            return tlsShard() & mask;
        }
        const std::size_t perNode = totalShards / nodes;
        const std::size_t nodeIdx = static_cast<std::size_t>(node) % nodes;
        return nodeIdx * perNode + (tlsShard() % perNode);
    }

    ByteBlock allocateLocal(unsigned index, std::size_t bytes, bool zeroInitialize, bool raw) {
        auto& bucket = _buckets[bucketSlot(index, 0)];
        if (!bucket) {
            const auto size = block_pool_detail::BlockSizeClasses::bytes(index);
            const std::uint32_t node = (numaPolicy() != NumaPolicy::Off)
                ? bh_pool::detail::OSPageAllocator::currentNode()
                : 0u;
            bucket = bh_pool::detail::MetaPtr<Bucket>(bh_pool::detail::OSPageAllocator::create<Bucket>(
                size, policy_.maxIdleSegments, policy_.autoReclaimOnRelease, node));
            if (_highWaterShards == 0) _highWaterShards = 1;
            _bucketOrder[_bucketCount++] = size;
        }
        if (!bucket->available) {
            const std::uint32_t node = (numaPolicy() != NumaPolicy::Off)
                ? bh_pool::detail::OSPageAllocator::currentNode()
                : bucket->numaNode;
            auto* segment = createSegment(bucket->blockSize, node);
            segment->bucket = bucket.get();
            segment->next = bucket->head;
            bucket->head = segment;
            ++bucket->segmentCount;
            linkAvailable(*bucket, *segment);
        }

        auto& segment = *bucket->available;
        restoreSegment(segment);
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
        if (!raw) segment.localRefs[slot] = 1;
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
                    destroySegment(victim);
                }
            }
        }
    }

    Segment* createSegment(std::size_t blockSize, std::uint32_t numaNode, bool cached = false) const {
        const auto maxBytes = std::numeric_limits<std::size_t>::max();
        const auto minimumBytes = blockSize > _maxPreallocatedBlockSize
            ? blockSize : blockSize * (_pageSize / std::min(blockSize, _pageSize));
        if (_pagesPerSegment > maxBytes / _pageSize) throw std::bad_alloc();
        auto desired = std::max(minimumBytes, _pagesPerSegment * _pageSize);
        if (cached && blockSize <= 65536) desired = std::max(desired, blockSize * 8);
        if (blockSize >= 8192 && blockSize <= 65536) desired = std::max(desired, blockSize * 8);
        if (desired > maxBytes - (_pageSize - 1)) throw std::bad_alloc();
        const auto rounded = (desired + _pageSize - 1) / _pageSize * _pageSize;
        auto slots = std::max<std::size_t>(1, rounded / blockSize);
        if (cached && synchronized_ && blockSize <= 2048 && _pagesPerSegment <= 65536 / _pageSize) {
            // Fit the header, reference counts, bitmap and payload in one
            // 64 KiB mapping. The slot count is chosen once at creation.
            auto alignUp = [](std::size_t n, std::size_t a) { return (n + a - 1) & ~(a - 1); };
            std::size_t low = 0, high = 65536 / blockSize;
            while (low < high) {
                const auto mid = low + (high - low + 1) / 2;
                auto meta = alignUp(sizeof(Segment), alignof(std::atomic<std::uint32_t>));
                meta += mid * sizeof(std::uint32_t);
                meta = alignUp(meta, alignof(std::atomic<std::uint64_t>));
                meta += ((mid + 63) / 64) * sizeof(std::atomic<std::uint64_t>);
                if (alignUp(meta, _pageSize) + mid * blockSize <= 65536) low = mid;
                else high = mid - 1;
            }
            if (low >= 2) slots = low;
        }
        if (slots > ByteBlock::kAdjustedBit) throw std::bad_alloc();
        const auto payload = slots * blockSize;
        const auto words = (slots + 63) / 64;
        std::size_t offset = sizeof(Segment);
        auto reserve = [&](std::size_t n, std::size_t alignment) {
            if (offset > maxBytes - (alignment - 1)) throw std::bad_alloc();
            offset = (offset + alignment - 1) & ~(alignment - 1);
            const auto start = offset;
            if (n > maxBytes - offset) throw std::bad_alloc();
            offset += n;
            return start;
        };
        if (slots > maxBytes / sizeof(std::atomic<std::uint32_t>)) throw std::bad_alloc();
        const auto refsOffset = reserve(slots * sizeof(std::uint32_t), alignof(std::atomic<std::uint32_t>));
        const auto bitsOffset = reserve(synchronized_ ? words * sizeof(std::atomic<std::uint64_t>) : 0,
                                        alignof(std::atomic<std::uint64_t>));
        const auto dataOffset = reserve(payload, _pageSize);
        constexpr auto highest = std::size_t{1} << (std::numeric_limits<std::size_t>::digits - 1);
        if (offset > highest) throw std::bad_alloc();
        const auto span = std::bit_ceil(std::max<std::size_t>(65536, offset));
        const auto shift = hugePageShift_.load(std::memory_order_acquire);
        auto mapping = bh_pool::detail::OSPageAllocator::mapSegment(span, numaNode, numaPolicy(), shift);
        auto* base = static_cast<std::uint8_t*>(mapping.aligned);
        auto* refs = synchronized_ ? reinterpret_cast<std::atomic<std::uint32_t>*>(base + refsOffset) : nullptr;
        auto* locals = synchronized_ ? nullptr : reinterpret_cast<std::uint32_t*>(base + refsOffset);
        auto* bits = synchronized_ ? reinterpret_cast<std::atomic<std::uint64_t>*>(base + bitsOffset) : nullptr;
        if (synchronized_) {
            for (std::size_t i = 0; i < slots; ++i) std::construct_at(refs + i, 0u);
            for (std::size_t i = 0; i < words; ++i) std::construct_at(bits + i, std::uint64_t{0});
        }
        return ::new (base) Segment(blockSize, slots, payload, synchronized_, mapping,
                                   base + dataOffset, refs, locals, bits);
    }

    static void returnCached(void*, CacheToken token) noexcept {
        releaseSlot(*token.segment, token.slot);
    }

    // Called only after the preferred bucket could not be locked immediately.
    // Borrow existing storage from a bounded set of buckets in the same L3.
    // Borrowed slots retain their actual bucket and bypass the caller's cache.
    ByteBlock tryBorrow(const Bucket& preferred, std::size_t bytes, bool zeroInitialize, bool raw) {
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
            if (!raw) segment->refCounts[slot].store(1, std::memory_order_relaxed);
            if (zeroInitialize) std::memset(data, 0, bytes);
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
            bucket->counters.borrowedAllocations.fetch_add(1, std::memory_order_relaxed);
#endif
            return ByteBlock(segment, static_cast<std::uint32_t>(slot), static_cast<std::uint32_t>(bytes), data, false);
        }
        return {};
    }

    ByteBlock allocateFromSelectedBucket(Bucket& bucket, unsigned index, std::size_t bytes,
                                         bool zeroInitialize, bool local, LocalCache::Owner* owner, bool raw) {
        auto block = owner ? refillCache(bucket, index, bytes, zeroInitialize, owner, raw)
                           : allocateFromBucket(bucket, bytes, zeroInitialize, local, raw);
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
        if (local) block._segment->bucket->counters.allocations.fetch_add(1, std::memory_order_relaxed);
#endif
        return block;
    }

    // A hint reserves slot zero. Its usedCount pin keeps the segment alive
    // even when all user blocks have been returned. Release pins after unlocking
    // the bucket, since the last release may itself need its write lock.
    static void dropSegmentHints(LocalCache::Owner* owner) noexcept {
        for (auto& hint : owner->segmentHints) {
            auto* segment = static_cast<Segment*>(std::exchange(hint, nullptr));
            if (segment) releaseSlot(*segment, 0);
        }
    }

    ByteBlock refillCache(Bucket& bucket, unsigned index, std::size_t bytes,
                          bool zeroInitialize, LocalCache::Owner* owner, bool raw) {
        CacheToken token;
        // The hint's pinned segment belongs exclusively to this owner.
        // Refill it without taking the shared bucket lock.
        if (auto* hint = static_cast<Segment*>(owner->segmentHints[index])) {
            std::size_t slot = 0;
            bool wasEmpty = false;
            if (tryAcquireSlot(*hint, slot, wasEmpty, owner)) {
                typename LocalCache::Reservation reservation{owner, index};
                reservation.push(CacheToken{hint, nullptr, static_cast<std::uint32_t>(slot)});
                for (std::size_t i = 1; i < LocalCache::refill(index); ++i) {
                    if (!tryAcquireSlot(*hint, slot, wasEmpty, owner)) break;
                    reservation.push(CacheToken{hint, nullptr, static_cast<std::uint32_t>(slot)});
                }
                (void)LocalCache::pop(owner, index, token);
                return activateCached(token, bytes, zeroInitialize, raw);
            }
        }
        struct ReleasePin {
            Segment* segment = nullptr;
            ~ReleasePin() { if (segment) BlockMemPool::releaseSlot(*segment, 0); }
        } retired;
        {
            // Reserve a batch under one catalog lock. Slots stay owned by the
            // bucket until the local cache returns them to the shared slab.
            if (!bucket.lock.tryWriteLock()) {
                if (auto borrowed = tryBorrow(bucket, bytes, zeroInitialize, raw)) return borrowed;
                bucket.lock.writeLock();
            }
            CatalogGuard guard(bucket.lock, true, SmartLock::adopt);
            owner->dropHints = &dropSegmentHints;
            auto* segment = static_cast<Segment*>(owner->segmentHints[index]);
            std::size_t slot = 0;
            bool wasEmpty = false;
            bool acquired = segment && tryAcquireSlot(*segment, slot, wasEmpty, owner);
            if (!acquired) {
                retired.segment = segment;
                owner->segmentHints[index] = nullptr;
                segment = bucket.emptyHead;
                if (segment && (segment->capacity < 2 ||
                                segment->usedCount.load(std::memory_order_acquire) != 0 ||
                                segment->cacheOwner.load(std::memory_order_acquire))) segment = nullptr;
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
                }
                if (segment->inEmptyList) unlinkEmpty(bucket, *segment);
                restoreSegment(*segment);
                segment->cacheOwner.store(owner, std::memory_order_release);
                // An idle segment has no occupied bits. Reserve the first
                // slot as the hint's lifetime pin.
                segment->bitmap[0].store(1, std::memory_order_relaxed);
                segment->usedCount.store(1, std::memory_order_release);
                owner->segmentHints[index] = segment;
                wasEmpty = false;
                if (!tryAcquireSlot(*segment, slot, wasEmpty, owner))
                    throw std::runtime_error("BlockMemPool segment has no usable slots");
            }
            typename LocalCache::Reservation reservation{owner, index};
            reservation.push(CacheToken{segment, nullptr, static_cast<std::uint32_t>(slot)});
            for (std::size_t i = 1; i < LocalCache::refill(index); ++i) {
                if (!tryAcquireSlot(*segment, slot, wasEmpty, owner)) break;
                reservation.push(CacheToken{segment, nullptr, static_cast<std::uint32_t>(slot)});
            }
            (void)LocalCache::pop(owner, index, token);
        }
        return activateCached(token, bytes, zeroInitialize, raw);
    }

    static ByteBlock activateCached(CacheToken token, std::size_t bytes, bool zeroInitialize, bool raw = false) noexcept {
        if (!raw) token.segment->refCounts[token.slot].store(1, std::memory_order_relaxed);
        auto* data = token.data ? token.data :
            token.segment->data + static_cast<std::size_t>(token.slot) * token.segment->blockSize;
        if (zeroInitialize) std::memset(data, 0, bytes);
        return ByteBlock(token.segment, token.slot, static_cast<std::uint32_t>(bytes), data, false);
    }

    static void releaseShared(Segment& segment, std::uint32_t slot, std::uint8_t* data = nullptr) noexcept {
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
        if (segment.ownerCluster != std::numeric_limits<std::size_t>::max()) {
            segment.bucket->counters.releases.fetch_add(1, std::memory_order_relaxed);
            auto* owner = segment.cacheOwner.load(std::memory_order_acquire);
            const auto& context = bh_pool::poolThreadContext();
            if (owner != LocalCache::current() &&
                (!context.bound || kMaxShards + context.localShardId != segment.ownerShard))
                segment.bucket->counters.remoteFrees.fetch_add(1, std::memory_order_relaxed);
        }
#endif
        if (auto* owner = segment.cacheOwner.load(std::memory_order_acquire)) {
            LocalCache::recycle(owner, segment.sizeClassIndex, CacheToken{&segment, data, slot});
            return;
        }
        releaseSlot(segment, slot);
    }

    ByteBlock allocateFromBucket(Bucket& bucket, std::size_t bytes, bool zeroInitialize, bool local, bool raw) {
        std::size_t slot = 0;
        Segment* segment = nullptr;
        bool wasEmpty = false;
        bool createdUnderLock = false;
        if (local && !bucket.lock.tryReadLock()) {
            if (auto borrowed = tryBorrow(bucket, bytes, zeroInitialize, raw)) return borrowed;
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
                    destroySegment(segment);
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
        if (!raw) segment->refCounts[slot].store(1, std::memory_order_relaxed);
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
                               bool& wasEmpty, LocalCache::Owner* owner = nullptr) noexcept {
        if (segment.cacheOwner.load(std::memory_order_acquire) != owner) return false;
        if (segment.usedCount.load(std::memory_order_relaxed) >= segment.capacity) {
            return false;
        }
        const std::uint32_t words = segment.bitmapWordCount;
        const std::uint32_t start = owner
            ? static_cast<std::uint32_t>(segment.nextUnused / 64)
            : static_cast<std::uint32_t>(tlsShard() % words);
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
                    restoreSegment(segment);
                    if (segment.usedCount.fetch_add(1, std::memory_order_acq_rel) == 0) {
                        wasEmpty = true;
                        segment.becameEmptyMs.store(0, std::memory_order_relaxed);
                    }
                    slotIndex = candidateIndex;
                    if (owner)
                        segment.nextUnused = candidateIndex + 1 < segment.capacity
                            ? static_cast<std::uint32_t>(candidateIndex + 1) : 0;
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
            segment.cacheOwner.store(nullptr, std::memory_order_release);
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
        destroySegment(victim);
    }

    static void destroyBucket(Bucket* bucket) noexcept {
        if (bucket == nullptr) {
            return;
        }

        Segment* current = bucket->head;

        while (current != nullptr) {
            Segment* next = current->next;
            destroySegment(current);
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
        static_cast<std::uint8_t>(bh_pool::detail::OSPageAllocator::defaultNumaPolicy())
    };
    inline static std::atomic<unsigned> hugePageShift_{0};

    mutable RWSmartLock _bucketMapLock;
    PoolReclaimPolicy policy_;
    // Power-of-two bins bootstrap the allocator without allocating through itself.
    static constexpr auto bucketSlots = block_pool_detail::BlockSizeClasses::count;
    const std::size_t _shardCapacity;
    std::atomic<std::size_t> _shardMask;
    std::size_t _highWaterShards = 0;
    bh_pool::detail::MetaArray<bh_pool::detail::MetaPtr<Bucket>> _buckets;
    bh_pool::detail::MetaArray<std::atomic<Bucket*>> _bucketPtrs;
    std::array<std::size_t, bucketSlots> _bucketOrder{};
    std::size_t _bucketCount = 0;
};

// Named spelling for shared pools. The existing BlockMemPool API is equally thread-safe.
using ThreadSafeBlockMemPool = BlockMemPool;

inline void* BlockMemPool::CacheLink::address(CacheToken token) noexcept {
    auto* data = token.data ? token.data :
        token.segment->data + static_cast<std::size_t>(token.slot) * token.segment->blockSize;
    static_assert(2 * sizeof(void*) <= 16);
    std::memcpy(data + sizeof(void*), &token.segment, sizeof(token.segment));
    return data;
}
inline BlockMemPool::CacheToken BlockMemPool::CacheLink::token(void* node) noexcept {
    Segment* segment;
    std::memcpy(&segment, static_cast<std::uint8_t*>(node) + sizeof(void*), sizeof(segment));
    auto* data = static_cast<std::uint8_t*>(node);
    const auto offset = static_cast<std::uint64_t>(data - segment->data);
    const auto inverse = segment->inverseSize;
#if defined(__SIZEOF_INT128__)
    const auto slot = static_cast<std::uint64_t>((static_cast<__uint128_t>(offset) * inverse) >> 64);
#else
    // High half of a 64 by 64 multiply on targets without a 128-bit integer.
    const auto a0 = static_cast<std::uint32_t>(offset), b0 = static_cast<std::uint32_t>(inverse);
    const auto a1 = offset >> 32, b1 = inverse >> 32;
    const auto carry = (static_cast<std::uint64_t>(a0) * b0) >> 32;
    const auto t = a1 * b0 + carry;
    const auto u = static_cast<std::uint64_t>(a0) * b1 + static_cast<std::uint32_t>(t);
    const auto slot = a1 * b1 + (t >> 32) + (u >> 32);
#endif
    return {segment, data, static_cast<std::uint32_t>(slot)};
}
inline std::size_t BlockMemPool::CacheLink::keyFromNode(void* node) noexcept {
    Segment* segment;
    std::memcpy(&segment, static_cast<std::uint8_t*>(node) + sizeof(void*), sizeof(segment));
    return segment->sizeClassIndex;
}
inline std::size_t BlockMemPool::CacheLink::key(CacheToken token) noexcept {
    return token.segment->sizeClassIndex;
}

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
        BlockMemPool::releaseShared(*_segment, slotIndex(), (_slotIndex & kAdjustedBit) ? nullptr : _data);
    }

    detach();
}
