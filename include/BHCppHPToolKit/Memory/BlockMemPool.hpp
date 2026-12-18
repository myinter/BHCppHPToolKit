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
#include <bit>
#include <limits>
#include <memory>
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
              _slotIndex(other._slotIndex),
              _data(other._data),
              _byteSize(other._byteSize),
              _byteCapacity(other._byteCapacity) {
            retain();
        }

        Block& operator=(const Block& other) noexcept {
            if (this == &other) {
                return *this;
            }

            release();

            _segment = other._segment;
            _slotIndex = other._slotIndex;
            _data = other._data;
            _byteSize = other._byteSize;
            _byteCapacity = other._byteCapacity;

            retain();
            return *this;
        }

        Block(Block&& other) noexcept
            : _segment(other._segment),
              _slotIndex(other._slotIndex),
              _data(other._data),
              _byteSize(other._byteSize),
              _byteCapacity(other._byteCapacity) {
            other.detach();
        }

        Block& operator=(Block&& other) noexcept {
            if (this == &other) {
                return *this;
            }

            release();

            _segment = other._segment;
            _slotIndex = other._slotIndex;
            _data = other._data;
            _byteSize = other._byteSize;
            _byteCapacity = other._byteCapacity;

            other.detach();
            return *this;
        }

        ~Block() {
            release();
        }

        T* data() noexcept { return reinterpret_cast<T*>(_data); }
        const T* data() const noexcept { return reinterpret_cast<const T*>(_data); }

        uint8_t* bytes() noexcept { return _data; }
        const uint8_t* bytes() const noexcept { return _data; }

        std::size_t size() const noexcept { return _byteSize / sizeof(T); }
        std::size_t capacity() const noexcept { return _byteCapacity / sizeof(T); }
        std::size_t byte_size() const noexcept { return _byteSize; }
        std::size_t byte_capacity() const noexcept { return _byteCapacity; }

        bool empty() const noexcept { return _byteSize == 0; }
        explicit operator bool() const noexcept { return _data != nullptr; }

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
            if (_data == nullptr || (_byteSize % sizeof(U)) != 0 || (_byteCapacity % sizeof(U)) != 0 ||
                (reinterpret_cast<std::uintptr_t>(_data) % alignof(U)) != 0) {
                return {};
            }
            return Block<U>(_segment, _slotIndex, _data, _byteSize, _byteCapacity, true);
        }

    private:
        friend class BlockMemPool;

        Block(Segment* segment,
              std::size_t slotIndex,
              uint8_t* data,
              std::size_t byteSize,
              std::size_t byteCapacity,
              bool addRef) noexcept
            : _segment(segment),
              _slotIndex(slotIndex),
              _data(data),
              _byteSize(byteSize),
              _byteCapacity(byteCapacity) {
            if (addRef) {
                retain();
            }
        }

        void retain() noexcept;
        void release() noexcept;

        void detach() noexcept {
            _segment = nullptr;
            _slotIndex = 0;
            _data = nullptr;
            _byteSize = 0;
            _byteCapacity = 0;
        }

        Segment* _segment = nullptr;
        std::size_t _slotIndex = 0;
        uint8_t* _data = nullptr;
        std::size_t _byteSize = 0;
        std::size_t _byteCapacity = 0;
    };

    using ByteBlock = Block<uint8_t>;

    enum class HugePageSize : int { MiB2 = 21, GiB1 = 30 };

    static constexpr bool supportsHugePages() noexcept {
        return block_pool_detail::hasHugeTLB;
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
        if (hugeArena_.load(std::memory_order_relaxed))
            throw std::logic_error("BlockMemPool HugeTLB is already enabled");
        static auto* const arena = new block_pool_detail::HugePageArena(
            static_cast<int>(size));
        hugeArena_.store(arena, std::memory_order_release);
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

    explicit BlockMemPool(std::size_t minBlockSize = 64,
                          std::size_t maxPreallocatedBlockSize = 4096,
                          std::size_t pagesPerSegment = 1,
                          bool synchronized = true)
        : _pageSize(multi_platforms::os_page_size()),
          _minBlockSize(normalizeMinBlockSize(minBlockSize)),
          _maxPreallocatedBlockSize(normalizeMaxBlockSize(maxPreallocatedBlockSize, _minBlockSize)),
          _pagesPerSegment(pagesPerSegment == 0 ? 1 : pagesPerSegment),
          synchronized_(synchronized) {}

    // As with other allocators, all blocks and operations must finish before destruction.
    ~BlockMemPool() {
        for (auto& bucket : _buckets) {
            if (bucket) destroyBucket(bucket.get());
        }
    }

    BlockMemPool(const BlockMemPool&) = delete;
    BlockMemPool& operator=(const BlockMemPool&) = delete;
    BlockMemPool(BlockMemPool&&) = delete;
    BlockMemPool& operator=(BlockMemPool&&) = delete;

    ByteBlock allocate(std::size_t requestedBytes, bool zeroInitialize = false) {
        if (requestedBytes == 0) {
            return {};
        }

        const auto index = sizeClass(std::max(requestedBytes, _minBlockSize));
        if (!synchronized_) return allocateLocal(index, requestedBytes, zeroInitialize);
        if (auto* bucket = _bucketPtrs[index].load(std::memory_order_acquire)) {
            return allocateFromBucket(*bucket, requestedBytes, zeroInitialize);
        }
        const auto bucketSize = std::size_t{1} << index;
        Bucket* bucketPtr = nullptr;
        {
            CatalogGuard write(_bucketMapLock, true, synchronized_);
            auto& bucket = _buckets[index];
            if (!bucket) {
                bucket = std::make_unique<Bucket>(bucketSize);
                _bucketOrder[_bucketCount++] = bucketSize;
                _bucketPtrs[index].store(bucket.get(), std::memory_order_release);
            }
            bucketPtr = bucket.get();
        }
        return allocateFromBucket(*bucketPtr, requestedBytes, zeroInitialize);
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
        ByteBlock block = allocate(requestedBytes, zeroInitialize);
        Block<T> typedBlock(block._segment, block._slotIndex, block._data, requestedBytes, block._byteCapacity, false);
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
            const auto& bucket = _buckets[std::countr_zero(_bucketOrder[i])];
            if (!bucket) continue;
            CatalogGuard bucketRead(bucket->lock, false, synchronized_);
            if (bucket->segmentCount > 0) ++count;
        }
        return count;
    }

    std::vector<std::size_t> bucketSizes() const {
        CatalogGuard read(_bucketMapLock, false, synchronized_);
        std::vector<std::size_t> sizes;
        sizes.reserve(_bucketCount);
        for (std::size_t i = 0; i < _bucketCount; ++i) {
            const auto size = _bucketOrder[i];
            const auto& bucket = _buckets[std::countr_zero(size)];
            if (!bucket) continue;
            CatalogGuard bucketRead(bucket->lock, false, synchronized_);
            if (bucket->segmentCount > 0) sizes.push_back(size);
        }
        return sizes;
    }

    std::size_t totalSegmentCount() const noexcept {
        CatalogGuard read(_bucketMapLock, false, synchronized_);
        std::size_t count = 0;
        for (const auto& bucket : _buckets) {
            if (!bucket) continue;
            CatalogGuard bucketRead(bucket->lock, false, synchronized_);
            count += bucket->segmentCount;
        }
        return count;
    }

    // Reclaim idle segments only. Existing block handles remain valid.
    void clear() noexcept {
        CatalogGuard write(_bucketMapLock, true, synchronized_);
        std::size_t retained = 0;
        for (std::size_t i = 0; i < _bucketCount; ++i) {
            const auto size = _bucketOrder[i];
            auto& bucket = _buckets[std::countr_zero(size)];
            if (!bucket) continue;
            CatalogGuard bucketWrite(bucket->lock, true, synchronized_);
            auto** link = &bucket->head;
            while (auto* segment = *link) {
                bool idle;
                {
                    SlotGuard guard(*segment);
                    idle = segment->usedCount.load(std::memory_order_relaxed) == 0;
                }
                if (idle) {
                    if (!synchronized_) unlinkAvailable(*segment);
                    if (bucket->hint.load(std::memory_order_relaxed) == segment) {
                        bucket->hint.store(nullptr, std::memory_order_relaxed);
                    }
                    *link = segment->next;
                    --bucket->segmentCount;
                    delete segment;
                } else {
                    link = &segment->next;
                }
            }
            if (synchronized_ || bucket->head) {
                _bucketOrder[retained++] = size;
            } else {
                bucket.reset();
            }
        }
        _bucketCount = retained;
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

    static constexpr auto noSlot = std::numeric_limits<std::size_t>::max();

    struct Segment {
        Segment(std::size_t slotSize,
                std::size_t slotCount,
                std::size_t storageBytes, bool synchronized,
                block_pool_detail::HugePageArena* arena)
            : extent(arena ? arena->allocate(storageBytes) : block_pool_detail::HugePageExtent{}),
              heapData(arena ? nullptr : new uint8_t[storageBytes]),
              data(arena ? extent.data() : heapData.get()),
              refCounts(synchronized ? new std::atomic<uint32_t>[slotCount] : nullptr),
              localRefs(synchronized ? nullptr : new uint32_t[slotCount]),
              bitmap(synchronized ? new uint64_t[(slotCount + 63) / 64]() : nullptr),
              blockSize(slotSize),
              capacity(slotCount),
              bitmapWordCount((slotCount + 63) / 64),
              storageSize(storageBytes), synchronized(synchronized) {
        }

        block_pool_detail::HugePageExtent extent;
        std::unique_ptr<uint8_t[]> heapData;
        uint8_t* const data;
        std::unique_ptr<std::atomic<uint32_t>[]> refCounts;
        std::unique_ptr<uint32_t[]> localRefs;
        std::unique_ptr<uint64_t[]> bitmap;
        SmartLock lock;
        std::size_t blockSize = 0;
        std::size_t capacity = 0;
        std::size_t bitmapWordCount = 0;
        std::size_t storageSize = 0;
        std::atomic<std::size_t> usedCount{0};
        Segment* next = nullptr;
        Bucket* bucket = nullptr;
        Segment* availableNext = nullptr;
        Segment** availableLink = nullptr;
        std::size_t nextUnused = 0;
        std::size_t freeSlot = noSlot;
        const bool synchronized;
    };

    class SlotGuard {
    public:
        explicit SlotGuard(Segment& segment) : segment_(segment) {
            if (segment_.synchronized) segment_.lock.lock();
        }
        ~SlotGuard() {
            if (segment_.synchronized) segment_.lock.unlock();
        }
        SlotGuard(const SlotGuard&) = delete;
        SlotGuard& operator=(const SlotGuard&) = delete;

    private:
        Segment& segment_;
    };

    struct Bucket {
        explicit Bucket(std::size_t size) : blockSize(size) {}

        RWSmartLock lock;
        Segment* head = nullptr;
        Segment* available = nullptr;
        std::atomic<Segment*> hint{nullptr};
        std::size_t segmentCount = 0;
        std::size_t blockSize = 0;
    };

    // ceil(log2(bytes)): exact powers stay in their own bucket.
    static unsigned sizeClass(std::size_t bytes) {
        const auto index = std::bit_width(bytes - 1);
        if (index >= std::numeric_limits<std::size_t>::digits) throw std::bad_alloc();
        return static_cast<unsigned>(index);
    }

    static std::size_t normalizeMinBlockSize(std::size_t bytes) {
        return std::size_t{1} << sizeClass(std::max<std::size_t>(64, bytes));
    }

    static std::size_t normalizeMaxBlockSize(std::size_t bytes, std::size_t minimum) {
        return std::size_t{1} << sizeClass(std::max(bytes, minimum));
    }

    static void linkAvailable(Bucket& bucket, Segment& segment) noexcept {
        segment.availableNext = bucket.available;
        segment.availableLink = &bucket.available;
        if (bucket.available) bucket.available->availableLink = &segment.availableNext;
        bucket.available = &segment;
    }

    static void unlinkAvailable(Segment& segment) noexcept {
        *segment.availableLink = segment.availableNext;
        if (segment.availableNext) {
            segment.availableNext->availableLink = segment.availableLink;
        }
        segment.availableLink = nullptr;
        segment.availableNext = nullptr;
    }

    ByteBlock allocateLocal(unsigned index, std::size_t bytes, bool zeroInitialize) {
        auto& bucket = _buckets[index];
        if (!bucket) {
            const auto size = std::size_t{1} << index;
            bucket = std::make_unique<Bucket>(size);
            _bucketOrder[_bucketCount++] = size;
        }
        if (!bucket->available) {
            auto* segment = createSegment(bucket->blockSize);
            segment->bucket = bucket.get();
            segment->next = bucket->head;
            bucket->head = segment;
            ++bucket->segmentCount;
            linkAvailable(*bucket, *segment);
        }

        auto& segment = *bucket->available;
        std::size_t slot;
        if (segment.freeSlot != noSlot) {
            slot = segment.freeSlot;
            std::memcpy(&segment.freeSlot, segment.data + slot * segment.blockSize,
                        sizeof(segment.freeSlot));
        } else {
            slot = segment.nextUnused++;
        }
        const auto used = segment.usedCount.load(std::memory_order_relaxed) + 1;
        segment.usedCount.store(used, std::memory_order_relaxed);
        if (used == segment.capacity) unlinkAvailable(segment);
        segment.localRefs[slot] = 1;
        auto* data = segment.data + slot * segment.blockSize;
        if (zeroInitialize) std::memset(data, 0, bytes);
        return ByteBlock(&segment, slot, data, bytes, segment.blockSize, false);
    }

    static void releaseLocal(Segment& segment, std::size_t slot) noexcept {
        const auto prev = segment.usedCount.load(std::memory_order_relaxed);
        segment.usedCount.store(prev - 1, std::memory_order_relaxed);
        if (prev == segment.capacity) linkAvailable(*segment.bucket, segment);
        std::memcpy(segment.data + slot * segment.blockSize, &segment.freeSlot,
                    sizeof(segment.freeSlot));
        segment.freeSlot = slot;
    }

    Segment* createSegment(std::size_t blockSize) const {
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
        return new Segment(blockSize, slotCount, slotCount * blockSize, synchronized_,
                           hugeArena_.load(std::memory_order_acquire));
    }

    ByteBlock allocateFromBucket(Bucket& bucket, std::size_t bytes, bool zeroInitialize) {
        std::size_t slot = 0;
        Segment* segment;
        {
            CatalogGuard read(bucket.lock, false, synchronized_);
            segment = findSlot(bucket, slot);
        }

        if (!segment) {
            CatalogGuard write(bucket.lock, true, synchronized_);
            segment = findSlot(bucket, slot);
            if (!segment) {
                segment = createSegment(bucket.blockSize);
                segment->bucket = &bucket;
                segment->next = bucket.head;
                bucket.head = segment;
                ++bucket.segmentCount;
                if (!tryAcquireSlot(*segment, slot)) {
                    throw std::runtime_error("BlockMemPool failed to acquire a new slot");
                }
                bucket.hint.store(segment, std::memory_order_relaxed);
            }
        }

        auto* data = segment->data + slot * segment->blockSize;
        if (zeroInitialize) std::memset(data, 0, bytes);
        return ByteBlock(segment, slot, data, bytes, segment->blockSize, false);
    }

    static Segment* findSlot(Bucket& bucket, std::size_t& slot) noexcept {
        if (auto* hinted = bucket.hint.load(std::memory_order_relaxed)) {
            if (tryAcquireSlot(*hinted, slot)) return hinted;
        }
        for (auto* segment = bucket.head; segment; segment = segment->next) {
            if (tryAcquireSlot(*segment, slot)) {
                bucket.hint.store(segment, std::memory_order_relaxed);
                return segment;
            }
        }
        return nullptr;
    }

    static bool tryAcquireSlot(Segment& segment, std::size_t& slotIndex) noexcept {
        if (segment.usedCount.load(std::memory_order_relaxed) >= segment.capacity) {
            return false;
        }
        SlotGuard guard(segment);

        const auto used = segment.usedCount.load(std::memory_order_relaxed);
        if (used >= segment.capacity) {
            return false;
        }

        for (std::size_t wordIndex = 0; wordIndex < segment.bitmapWordCount; ++wordIndex) {
            const uint64_t word = segment.bitmap[wordIndex];
            if (word == UINT64_MAX) {
                continue;
            }

            const std::size_t bitIndex = foudations::find_first_zero_bit(word);
            const std::size_t candidateIndex = wordIndex * 64 + bitIndex;
            if (candidateIndex >= segment.capacity) {
                continue;
            }

            segment.bitmap[wordIndex] |= (uint64_t(1) << bitIndex);
            segment.refCounts[candidateIndex].store(1, std::memory_order_release);
            segment.usedCount.store(used + 1, std::memory_order_relaxed);
            slotIndex = candidateIndex;
            return true;
        }

        return false;
    }

    static void releaseSlot(Segment& segment, std::size_t slotIndex) noexcept {
        SlotGuard guard(segment);

        const std::size_t wordIndex = slotIndex / 64;
        const std::size_t bitIndex = slotIndex % 64;
        const uint64_t mask = uint64_t(1) << bitIndex;

        segment.refCounts[slotIndex].store(0, std::memory_order_release);
        segment.bitmap[wordIndex] &= ~mask;

        const auto used = segment.usedCount.load(std::memory_order_relaxed);
        if (used > 0) {
            segment.usedCount.store(used - 1, std::memory_order_relaxed);
        }
        if (segment.bucket) {
            segment.bucket->hint.store(&segment, std::memory_order_relaxed);
        }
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
    inline static std::atomic<block_pool_detail::HugePageArena*> hugeArena_{nullptr};

    mutable RWSmartLock _bucketMapLock;
    // Power-of-two bins bootstrap the allocator without allocating through itself.
    static constexpr auto bucketSlots = std::numeric_limits<std::size_t>::digits;
    std::array<std::unique_ptr<Bucket>, bucketSlots> _buckets{};
    std::array<std::atomic<Bucket*>, bucketSlots> _bucketPtrs{};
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
        ? _segment->refCounts[_slotIndex].load(std::memory_order_acquire)
        : _segment->localRefs[_slotIndex];
}

template<typename T>
inline void BlockMemPool::Block<T>::retain() noexcept {
    if (_segment == nullptr) {
        return;
    }
    if (_segment->synchronized)
        _segment->refCounts[_slotIndex].fetch_add(1, std::memory_order_relaxed);
    else
        ++_segment->localRefs[_slotIndex];
}

template<typename T>
inline void BlockMemPool::Block<T>::release() noexcept {
    if (_segment == nullptr) {
        return;
    }

    if (!_segment->synchronized) {
        if (--_segment->localRefs[_slotIndex] == 0)
            BlockMemPool::releaseLocal(*_segment, _slotIndex);
    } else if (_segment->refCounts[_slotIndex].fetch_sub(1, std::memory_order_acq_rel) == 1) {
        BlockMemPool::releaseSlot(*_segment, _slotIndex);
    }

    detach();
}
