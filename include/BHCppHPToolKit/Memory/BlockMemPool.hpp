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
private:
    struct Segment;
    struct Bucket;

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
        static auto* const pool = new BlockMemPool();
        return *pool;
    }

    // Containers bound to this pool must be destroyed before the thread exits.
    static BlockMemPool& threadLocal() {
        thread_local BlockMemPool pool(64, 4096, 1, false);
        return pool;
    }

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
                          std::size_t shardCount = 0)
        : _pageSize(multi_platforms::os_page_size()),
          _minBlockSize(normalizeMinBlockSize(minBlockSize)),
          _maxPreallocatedBlockSize(normalizeMaxBlockSize(maxPreallocatedBlockSize, _minBlockSize)),
          _pagesPerSegment(pagesPerSegment == 0 ? 1 : pagesPerSegment),
          synchronized_(synchronized),
          _shardCapacity(synchronized ? kMaxShards : 1),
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

    ByteBlock allocate(std::size_t requestedBytes, bool zeroInitialize = false) {
        if (requestedBytes == 0) {
            return {};
        }
        if (requestedBytes > std::numeric_limits<std::uint32_t>::max()) {
            throw std::bad_alloc();
        }

        const auto index = sizeClass(std::max(requestedBytes, _minBlockSize));
        if (index >= 32) throw std::bad_alloc();
        if (!synchronized_) return allocateLocal(index, requestedBytes, zeroInitialize);
        const std::size_t mask = _shardMask.load(std::memory_order_relaxed);
        const NumaPolicy policy = numaPolicy();
        const std::uint32_t node = (policy != NumaPolicy::Off && multi_platforms::has_multiple_numa_nodes())
            ? multi_platforms::current_numa_node()
            : 0u;
        const std::size_t shard = selectShardForNode(mask, node, policy);
        const std::size_t slot = bucketSlot(index, shard);
        if (auto* bucket = _bucketPtrs[slot].load(std::memory_order_acquire)) {
            return allocateFromBucket(*bucket, requestedBytes, zeroInitialize);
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
                if (shard + 1 > _highWaterShards) _highWaterShards = shard + 1;
                if (!seen) _bucketOrder[_bucketCount++] = bucketSize;
                _bucketPtrs[slot].store(bucket.get(), std::memory_order_release);
            }
            bucketPtr = bucket.get();
        }
        return allocateFromBucket(*bucketPtr, requestedBytes, zeroInitialize);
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
                        bucket->emptyApprox.store(bucket->emptyCount, std::memory_order_relaxed);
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
                    if (bucket) {
                        bucket->emptyApprox.store(0, std::memory_order_relaxed);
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
                NumaPolicy numaPolicy)
            : extent(arena ? arena->allocate(storageBytes) : block_pool_detail::HugePageExtent{}),
              numaData(allocateNumaOrEmpty(arena, storageBytes, numaNode, numaPolicy)),
              heapData((arena || numaData.ptr) ? nullptr : new uint8_t[storageBytes]),
              data(arena ? extent.data() : (numaData.ptr ? numaData.ptr : heapData.get())),
              refCounts(synchronized ? new std::atomic<uint32_t>[slotCount] : nullptr),
              localRefs(synchronized ? nullptr : new uint32_t[slotCount]),
              bitmap(synchronized ? new std::atomic<uint64_t>[(slotCount + 63) / 64] : nullptr),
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
        std::size_t storageSize = 0;
        std::atomic<std::uint64_t> becameEmptyMs{0};
        Segment* next = nullptr;
        Bucket* bucket = nullptr;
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
        std::atomic<std::uint32_t> emptyApprox{0};
        std::uint64_t reclaimedBytes = 0;
        std::size_t blockSize = 0;
        std::uint32_t segmentCount = 0;
        std::uint32_t emptyCount = 0;
        std::uint32_t reclaimedSegments = 0;
        std::uint32_t numaNode = 0;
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

    Segment* createSegment(std::size_t blockSize, std::uint32_t numaNode) const {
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
                           arena, numaNode, policy);
    }

    ByteBlock allocateFromBucket(Bucket& bucket, std::size_t bytes, bool zeroInitialize) {
        std::size_t slot = 0;
        Segment* segment = nullptr;
        bool wasEmpty = false;
        bool createdUnderLock = false;
        {
            CatalogGuard read(bucket.lock, false, synchronized_);
            segment = findSlot(bucket, slot, wasEmpty);
        }

        if (!segment) {
            CatalogGuard write(bucket.lock, true, synchronized_);
            segment = findSlot(bucket, slot, wasEmpty);
            if (!segment) {
                segment = createSegment(bucket.blockSize, bucket.numaNode);
                segment->bucket = &bucket;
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
                const auto approx = bucket.emptyApprox.load(std::memory_order_relaxed);
                if (approx > 0) bucket.emptyApprox.fetch_sub(1, std::memory_order_relaxed);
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
                        if (segment.bucket) {
                            auto prev = segment.bucket->emptyApprox.load(std::memory_order_relaxed);
                            while (prev > 0 && !segment.bucket->emptyApprox.compare_exchange_weak(
                                                   prev, prev - 1, std::memory_order_relaxed)) {}
                        }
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
        const std::uint32_t prev = segment.usedCount.fetch_sub(1, std::memory_order_acq_rel);
        if (prev == 0 || !bucketPtr) {
            return;
        }
        const bool becameEmpty = (prev == 1);
        const bool becameNonFull = (prev == segment.capacity);
        if (!becameEmpty && !becameNonFull) {
            return;
        }
        if (becameNonFull && !becameEmpty) {
            // Full -> non-full: publish lock-free into the candidate index.
            publishCandidate(*bucketPtr, segment);
            if (bucketPtr->hint.load(std::memory_order_relaxed) == nullptr) {
                bucketPtr->hint.store(&segment, std::memory_order_relaxed);
            }
            return;
        }

        Segment* victim = nullptr;
        {
            Bucket& bucket = *bucketPtr;
            CatalogGuard bucketWrite(bucket.lock, true, true);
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
                        bucket.emptyApprox.store(bucket.emptyCount, std::memory_order_relaxed);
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
        BlockMemPool::releaseSlot(*_segment, slotIndex());
    }

    detach();
}
