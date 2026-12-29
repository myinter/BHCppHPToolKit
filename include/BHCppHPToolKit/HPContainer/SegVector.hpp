// SPDX-License-Identifier: MIT
// Copyright (c) 2025 Bighiung
/*
 * SegVector.hpp
 *
 * SegmentVector - 分段向量容器
 *
 * 功能 / Features:
 * 1. 采用按段分配的连续块结构管理元素 / Manages elements using segmented contiguous blocks.
 * 2. 根据系统页面大小推导默认段大小 / Derives default segment size from the system page size.
 * 3. 支持写时拷贝控制块 / Supports copy-on-write control blocks.
 * 4. 减少大块连续扩容带来的搬迁成本 / Reduces relocation cost compared with monolithic contiguous growth.
 * 5. 适用于需要较大容量且关注扩容性能的场景 / Suitable for large-capacity scenarios where growth cost matters.
 */

#pragma once
#include "../MultiPlatforms/PlatformMemory.hpp"
#include "../Memory/BlockMemPool.hpp"
#include <cassert>
#include <algorithm>
#include <limits>
#include <new>
#include <type_traits>
#include <atomic>

// 获取系统页面大小 / Get system page size
inline size_t getPageSize() {
    return multi_platforms::os_page_size();
}

// 向下取整到 2 的幂，最小值为 1 / Round down to power of two (minimum 1)
inline size_t roundDownPowerOfTwo(size_t value) noexcept {
    if (value <= 1) return 1;
    size_t result = 1;
    while (result <= (value >> 1)) {
        result <<= 1;
    }
    return result;
}

// 计算page size对应的shift值 / calculate shift from power-of-two segment size
inline size_t getSegmentShift(size_t segmentSize) {
    size_t shift = 0;
    while ((1ULL << shift) < segmentSize) ++shift;
    return shift;
}

inline size_t getSegmentMask(size_t segmentSize) {
    return segmentSize - 1;
}

template<typename T>
class SegmentVector {
private:
    struct ControlBlock {
        BlockMemPool* pool;
        BlockMemPool::ByteBlock selfBlock;
        BlockMemPool::ByteBlock segmentsBlock;
        BlockMemPool::ByteBlock segmentHandlesBlock;
        T** segments;
        BlockMemPool::ByteBlock* segmentHandles;
        size_t size;
        size_t segmentCount;
        size_t segmentCapacity;
        size_t segmentSize;
        size_t capacity;   // 缓存容量，避免每次乘法 / cached capacity
        std::atomic<size_t> refCount;

        ControlBlock(BlockMemPool* p, BlockMemPool::ByteBlock self) noexcept
            : pool(p),
              selfBlock(std::move(self)),
              segments(nullptr),
              segmentHandles(nullptr),
              size(0),
              segmentCount(0),
              segmentCapacity(0),
              segmentSize(0),
              capacity(0),
              refCount(1) {}
    };

    ControlBlock* ctrl = nullptr;
    BlockMemPool* _defaultPool = nullptr;

    BlockMemPool& defaultPool() const noexcept {
        return _defaultPool ? *_defaultPool : BlockMemPool::global();
    }

    static ControlBlock* createControlBlock(BlockMemPool& pool, size_t segCap, size_t segSize) {
        if (segCap > std::numeric_limits<size_t>::max() / sizeof(T*) ||
            segCap > std::numeric_limits<size_t>::max() / sizeof(BlockMemPool::ByteBlock)) {
            throw std::bad_alloc();
        }
        auto selfBlock = pool.allocateAligned(sizeof(ControlBlock), alignof(ControlBlock));
        auto* c = new (selfBlock.bytes()) ControlBlock(&pool, std::move(selfBlock));
        try {
            c->segmentsBlock = pool.allocate(sizeof(T*) * segCap);
            c->segmentHandlesBlock = pool.allocate(sizeof(BlockMemPool::ByteBlock) * segCap);
            c->segments = reinterpret_cast<T**>(c->segmentsBlock.bytes());
            c->segmentHandles = reinterpret_cast<BlockMemPool::ByteBlock*>(c->segmentHandlesBlock.bytes());
            for (size_t i = 0; i < segCap; ++i) {
                new (c->segmentHandles + i) BlockMemPool::ByteBlock();
                c->segments[i] = nullptr;
            }
            c->segmentCapacity = segCap;
            c->segmentSize = segSize;
        } catch (...) {
            auto self = std::move(c->selfBlock);
            c->~ControlBlock();
            throw;
        }
        return c;
    }

    static void destroySegmentElements(T* seg, size_t count) noexcept {
        if constexpr (!std::is_trivially_destructible_v<T>) {
            for (size_t i = 0; i < count; ++i) {
                seg[i].~T();
            }
        }
    }

    static BlockMemPool::ByteBlock allocateSegment(BlockMemPool& pool, size_t segmentSize, T*& outPtr) {
        if (segmentSize > std::numeric_limits<size_t>::max() / sizeof(T)) {
            throw std::bad_alloc();
        }
        auto segBlock = pool.allocateAligned(sizeof(T) * segmentSize, alignof(T));
        T* seg = reinterpret_cast<T*>(segBlock.bytes());
        size_t constructed = 0;
        try {
            for (; constructed < segmentSize; ++constructed) {
                new (seg + constructed) T();
            }
        } catch (...) {
            destroySegmentElements(seg, constructed);
            throw;
        }
        outPtr = seg;
        return segBlock;
    }

    static void freeControlBlock(ControlBlock* c) noexcept {
        if (!c) return;
        for (size_t i = 0; i < c->segmentCount; ++i) {
            if (c->segments[i]) {
                destroySegmentElements(c->segments[i], c->segmentSize);
            }
        }
        for (size_t i = 0; i < c->segmentCapacity; ++i) {
            c->segmentHandles[i].~Block();
        }
        auto self = std::move(c->selfBlock);
        c->~ControlBlock();
    }

    ControlBlock* deepCopy(ControlBlock* other) {
        BlockMemPool& pool = other->pool ? *other->pool : defaultPool();
        ControlBlock* c = createControlBlock(pool, other->segmentCapacity, other->segmentSize);
        c->size = other->size;
        c->capacity = other->capacity;
        try {
            for (size_t i = 0; i < other->segmentCount; ++i) {
                T* segPtr = nullptr;
                c->segmentHandles[i] = allocateSegment(pool, c->segmentSize, segPtr);
                c->segments[i] = segPtr;
                ++c->segmentCount;
                std::copy(other->segments[i], other->segments[i] + c->segmentSize, c->segments[i]);
            }
        } catch (...) {
            freeControlBlock(c);
            throw;
        }
        return c;
    }

    void detach() {
        if (ctrl && ctrl->refCount.load(std::memory_order_acquire) > 1) {
            ControlBlock* newCtrl = deepCopy(ctrl);
            if (--ctrl->refCount == 0) {
                freeControlBlock(ctrl);
            }
            ctrl = newCtrl;
        }
    }

    void addSegment() {
        detach();
        BlockMemPool& pool = ctrl->pool ? *ctrl->pool : defaultPool();
        if (ctrl->segmentCount == ctrl->segmentCapacity) {
            if (ctrl->segmentCapacity > std::numeric_limits<size_t>::max() / 2) {
                throw std::bad_alloc();
            }
            size_t newCapacity = ctrl->segmentCapacity * 2;
            if (newCapacity > std::numeric_limits<size_t>::max() / sizeof(T*) ||
                newCapacity > std::numeric_limits<size_t>::max() / sizeof(BlockMemPool::ByteBlock)) {
                throw std::bad_alloc();
            }
            auto newSegmentsBlock = pool.allocate(sizeof(T*) * newCapacity);
            auto newHandlesBlock = pool.allocate(sizeof(BlockMemPool::ByteBlock) * newCapacity);
            auto** newSegments = reinterpret_cast<T**>(newSegmentsBlock.bytes());
            auto* newHandles = reinterpret_cast<BlockMemPool::ByteBlock*>(newHandlesBlock.bytes());

            for (size_t i = 0; i < ctrl->segmentCount; ++i) {
                newSegments[i] = ctrl->segments[i];
                new (newHandles + i) BlockMemPool::ByteBlock(std::move(ctrl->segmentHandles[i]));
            }
            for (size_t i = ctrl->segmentCount; i < newCapacity; ++i) {
                newSegments[i] = nullptr;
                new (newHandles + i) BlockMemPool::ByteBlock();
            }
            for (size_t i = 0; i < ctrl->segmentCapacity; ++i) {
                ctrl->segmentHandles[i].~Block();
            }
            ctrl->segmentsBlock = std::move(newSegmentsBlock);
            ctrl->segmentHandlesBlock = std::move(newHandlesBlock);
            ctrl->segments = newSegments;
            ctrl->segmentHandles = newHandles;
            ctrl->segmentCapacity = newCapacity;
        }
        T* segPtr = nullptr;
        auto segBlock = allocateSegment(pool, ctrl->segmentSize, segPtr);
        const size_t idx = ctrl->segmentCount;
        ctrl->segmentHandles[idx] = std::move(segBlock);
        ctrl->segments[idx] = segPtr;
        ++ctrl->segmentCount;
        ctrl->capacity = ctrl->segmentCount * ctrl->segmentSize; // 更新缓存容量 / update cached capacity
    }

public:
    inline static const size_t SEGMENT_SIZE = roundDownPowerOfTwo(getPageSize() / sizeof(T));
    inline static const size_t SEGMENT_SHIFT = getSegmentShift(roundDownPowerOfTwo(getPageSize() / sizeof(T)));
    inline static const size_t SEGMENT_MASK = getSegmentMask(roundDownPowerOfTwo(getPageSize() / sizeof(T)));

    SegmentVector() : SegmentVector(BlockMemPool::global()) {}

    explicit SegmentVector(BlockMemPool& pool)
        : ctrl(createControlBlock(pool, 4, SEGMENT_SIZE)),
          _defaultPool(&pool) {}

    ~SegmentVector() {
        if (ctrl && --ctrl->refCount == 0) {
            freeControlBlock(ctrl);
        }
    }

    SegmentVector(const SegmentVector& other) noexcept
        : ctrl(other.ctrl),
          _defaultPool(other._defaultPool) {
        if (ctrl) {
            ++ctrl->refCount;
        }
    }

    SegmentVector& operator=(const SegmentVector& other) noexcept {
        if (this != &other) {
            if (ctrl && --ctrl->refCount == 0) {
                freeControlBlock(ctrl);
            }
            ctrl = other.ctrl;
            _defaultPool = other._defaultPool;
            if (ctrl) {
                ++ctrl->refCount;
            }
        }
        return *this;
    }

    SegmentVector(SegmentVector&& other) noexcept
        : ctrl(other.ctrl),
          _defaultPool(other._defaultPool) {
        other.ctrl = nullptr;
    }

    SegmentVector& operator=(SegmentVector&& other) noexcept {
        if (this != &other) {
            if (ctrl && --ctrl->refCount == 0) {
                freeControlBlock(ctrl);
            }
            ctrl = other.ctrl;
            _defaultPool = other._defaultPool;
            other.ctrl = nullptr;
        }
        return *this;
    }

    BlockMemPool& memoryPool() const noexcept {
        return (ctrl && ctrl->pool) ? *ctrl->pool : defaultPool();
    }

    size_t size() const noexcept { return ctrl ? ctrl->size : 0; }

    void push_back(const T& val) {
        detach();
        size_t segSize = ctrl->size;
        if (segSize == ctrl->capacity) {
            addSegment();
        }
        size_t segIndex = segSize >> SEGMENT_SHIFT;
        size_t subIndex = segSize & SEGMENT_MASK;
        ctrl->segments[segIndex][subIndex] = val;
        ++ctrl->size;
    }

    T& operator[](size_t idx) {
        detach();
        assert(ctrl && idx < ctrl->size);
        size_t segIndex = idx >> SEGMENT_SHIFT;
        size_t subIndex = idx & SEGMENT_MASK;
        return ctrl->segments[segIndex][subIndex];
    }

    const T& operator[](size_t idx) const {
        assert(ctrl && idx < ctrl->size);
        size_t segIndex = idx >> SEGMENT_SHIFT;
        size_t subIndex = idx & SEGMENT_MASK;
        return ctrl->segments[segIndex][subIndex];
    }
};
