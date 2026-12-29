// SPDX-License-Identifier: MIT
// Copyright (c) 2025 Bighiung
/*
 * RWRingQueue.hpp
 *
 * 文件介绍 / Description:
 * 基于 RWSmartLock 和 BlockMemPool 实现的动态扩容环形队列，适用于缓冲消息、日志事件、
 * 网络包等高频入队/出队场景。
 *
 * A dynamically growable ring queue based on RWSmartLock and BlockMemPool.
 * It is suitable for buffering messages, log events, network packets, and
 * other high-frequency producer/consumer workloads.
 */

#pragma once

#include "PooledVector.hpp"
#include "../Memory/BlockMemPool.hpp"
#include "../MultiThreadAndMutex/BHSync.hpp"
#include <cstddef>
#include <stdexcept>
#include <type_traits>
#include <utility>

template<typename T>
class RWRingQueue {
private:
    struct Slot {
        typename std::aligned_storage<sizeof(T), alignof(T)>::type storage;
        bool occupied;

        Slot() : occupied(false) {}

        T* value_ptr() {
            return reinterpret_cast<T*>(&storage);
        }

        const T* value_ptr() const {
            return reinterpret_cast<const T*>(&storage);
        }
    };

    mutable RWSmartLock _lock;
    BlockMemPool::ByteBlock _storage;
    Slot* _buffer;
    std::size_t _head = 0;
    std::size_t _tail = 0;
    std::size_t _size = 0;
    bool _overwriteWhenFull = false;
    bool _autoExpand = true;

    static BlockMemPool& pool_instance() {
        static BlockMemPool pool;
        return pool;
    }

    struct ReadGuard {
        RWSmartLock& lock;
        explicit ReadGuard(RWSmartLock& l) : lock(l) { lock.readLock(); }
        ~ReadGuard() noexcept { lock.readUnlock(); }
        ReadGuard(const ReadGuard&) = delete;
        ReadGuard& operator=(const ReadGuard&) = delete;
    };

    struct WriteGuard {
        RWSmartLock& lock;
        explicit WriteGuard(RWSmartLock& l) : lock(l) { lock.writeLock(); }
        ~WriteGuard() noexcept { lock.writeUnlock(); }
        WriteGuard(const WriteGuard&) = delete;
        WriteGuard& operator=(const WriteGuard&) = delete;
    };

    std::size_t capacityUnlocked() const noexcept {
        return _storage.byte_capacity() / sizeof(Slot);
    }

    std::size_t nextIndex(std::size_t index) const noexcept {
        return (index + 1) % capacityUnlocked();
    }

    void destroySlot(std::size_t index) noexcept {
        if (_buffer != nullptr && _buffer[index].occupied) {
            _buffer[index].value_ptr()->~T();
            _buffer[index].occupied = false;
        }
    }

    void initializeSlots(Slot* slots, std::size_t slotCount) noexcept {
        for (std::size_t i = 0; i < slotCount; ++i) {
            new (slots + i) Slot();
        }
    }

    void ensureCapacity(std::size_t minCapacity) {
        const std::size_t currentCapacity = capacityUnlocked();
        if (currentCapacity >= minCapacity) {
            return;
        }

        std::size_t newCapacity = currentCapacity == 0 ? 1 : currentCapacity;
        while (newCapacity < minCapacity) {
            if (newCapacity > std::numeric_limits<std::size_t>::max() / 2) {
                throw std::bad_alloc();
            }
            newCapacity *= 2;
        }
        if (newCapacity > std::numeric_limits<std::size_t>::max() / sizeof(Slot)) {
            throw std::bad_alloc();
        }

        BlockMemPool::ByteBlock newStorage = pool_instance().allocateAligned(sizeof(Slot) * newCapacity, alignof(Slot), true);
        Slot* newBuffer = reinterpret_cast<Slot*>(newStorage.bytes());
        const std::size_t actualCapacity = newStorage.byte_capacity() / sizeof(Slot);
        initializeSlots(newBuffer, actualCapacity);

        // 先完整构造新存储中的全部元素，异常时仅清理新存储，保证原队列完好无损。
        std::size_t constructed = 0;
        try {
            for (; constructed != _size; ++constructed) {
                const std::size_t oldIndex = (_head + constructed) % currentCapacity;
                new (newBuffer[constructed].value_ptr()) T(std::move_if_noexcept(*_buffer[oldIndex].value_ptr()));
                newBuffer[constructed].occupied = true;
            }
        } catch (...) {
            for (std::size_t j = 0; j < constructed; ++j) {
                newBuffer[j].value_ptr()->~T();
                newBuffer[j].occupied = false;
            }
            throw;
        }

        for (std::size_t i = 0; i != _size; ++i) {
            const std::size_t oldIndex = (_head + i) % currentCapacity;
            destroySlot(oldIndex);
        }

        _storage = std::move(newStorage);
        _buffer = newBuffer;
        _head = 0;
        _tail = _size;
    }

    template<typename ValueType>
    void overwriteTailLocked(ValueType&& temp) {
        if constexpr (std::is_nothrow_move_assignable_v<T>) {
            // 原位无异常移动赋值：旧元素无需提前析构，具备强异常保证。
            *_buffer[_tail].value_ptr() = std::move(temp);
            _buffer[_tail].occupied = true;
            _tail = nextIndex(_tail);
            _head = _tail;
        } else {
            destroySlot(_tail);
            try {
                new (_buffer[_tail].value_ptr()) T(std::move(temp));
            } catch (...) {
                // 旧槽位已销毁且新元素构造失败：前移 _head 并递减 _size，保持 _tail 指向空槽与不变量一致。
                _head = nextIndex(_head);
                --_size;
                throw;
            }
            _buffer[_tail].occupied = true;
            _tail = nextIndex(_tail);
            _head = _tail;
        }
    }

    template<typename ValueType>
    bool pushValue(ValueType&& value) {
        WriteGuard guard(_lock);

        if (_size == capacityUnlocked()) {
            if (_autoExpand) {
                ensureCapacity(capacityUnlocked() + 1);
            } else if (!_overwriteWhenFull) {
                return false;
            } else {
                // 先构造临时值，确保抛异常时不会破坏原有槽位与 _size 不变量。
                T temp(std::forward<ValueType>(value));
                overwriteTailLocked(std::move(temp));
                return true;
            }
        }

        new (_buffer[_tail].value_ptr()) T(std::forward<ValueType>(value));
        _buffer[_tail].occupied = true;
        _tail = nextIndex(_tail);
        ++_size;
        return true;
    }

public:
    static const std::size_t kDefaultCapacity = 128;

    explicit RWRingQueue(std::size_t capacity = kDefaultCapacity,
                         bool overwriteWhenFull = false,
                         bool autoExpand = true,
                         bool needSleep = true,
                         int spin = 5,
                         int yield = 8,
                         int sleep_us = 3)
        : _lock(needSleep, spin, yield, sleep_us),
          _storage(pool_instance().allocateAligned(sizeof(Slot) * capacity, alignof(Slot), true)),
          _buffer(reinterpret_cast<Slot*>(_storage.bytes())),
          _overwriteWhenFull(overwriteWhenFull),
          _autoExpand(autoExpand) {
        if (capacity == 0) {
            throw std::invalid_argument("RWRingQueue capacity must be greater than 0");
        }
        initializeSlots(_buffer, this->capacity());
    }

    ~RWRingQueue() {
        clear();
    }

    RWRingQueue(const RWRingQueue&) = delete;
    RWRingQueue& operator=(const RWRingQueue&) = delete;
    RWRingQueue(RWRingQueue&&) = delete;
    RWRingQueue& operator=(RWRingQueue&&) = delete;

    std::size_t capacity() const noexcept {
        ReadGuard guard(_lock);
        return capacityUnlocked();
    }

    bool overwriteWhenFull() const noexcept {
        ReadGuard guard(_lock);
        return _overwriteWhenFull;
    }

    bool autoExpand() const noexcept {
        ReadGuard guard(_lock);
        return _autoExpand;
    }

    void setOverwriteWhenFull(bool overwrite) {
        WriteGuard guard(_lock);
        _overwriteWhenFull = overwrite;
    }

    void setAutoExpand(bool autoExpand) {
        WriteGuard guard(_lock);
        _autoExpand = autoExpand;
    }

    void reserve(std::size_t requestedCapacity) {
        WriteGuard guard(_lock);
        ensureCapacity(requestedCapacity);
    }

    std::size_t size() const noexcept {
        ReadGuard guard(_lock);
        return _size;
    }

    bool empty() const noexcept {
        return size() == 0;
    }

    bool full() const noexcept {
        ReadGuard guard(_lock);
        return _size == capacityUnlocked();
    }

    template<typename ValueType>
    bool try_push(ValueType&& value) {
        return pushValue(std::forward<ValueType>(value));
    }

    template<typename... Args>
    bool emplace(Args&&... args) {
        WriteGuard guard(_lock);

        if (_size == capacityUnlocked()) {
            if (_autoExpand) {
                ensureCapacity(capacityUnlocked() + 1);
            } else if (!_overwriteWhenFull) {
                return false;
            } else {
                T temp(std::forward<Args>(args)...);
                overwriteTailLocked(std::move(temp));
                return true;
            }
        }

        new (_buffer[_tail].value_ptr()) T(std::forward<Args>(args)...);
        _buffer[_tail].occupied = true;
        _tail = nextIndex(_tail);
        ++_size;
        return true;
    }

    bool try_pop(T& out) {
        WriteGuard guard(_lock);

        if (_size == 0) {
            return false;
        }

        out = std::move(*_buffer[_head].value_ptr());
        destroySlot(_head);
        _head = nextIndex(_head);
        --_size;
        return true;
    }

    bool front_copy(T& out) const {
        ReadGuard guard(_lock);

        if (_size == 0) {
            return false;
        }

        out = *_buffer[_head].value_ptr();
        return true;
    }

    std::size_t pop_batch(PooledVector<T>& out, std::size_t maxCount) {
        WriteGuard guard(_lock);

        const std::size_t actualCount = (_size < maxCount) ? _size : maxCount;
        out.reserve(out.size() + actualCount);

        for (std::size_t i = 0; i < actualCount; ++i) {
            out.push_back(std::move(*_buffer[_head].value_ptr()));
            destroySlot(_head);
            _head = nextIndex(_head);
            --_size;
        }

        return actualCount;
    }

    PooledVector<T> snapshot() const {
        ReadGuard guard(_lock);

        PooledVector<T> result;
        result.reserve(_size);

        std::size_t index = _head;
        for (std::size_t i = 0; i < _size; ++i) {
            result.push_back(*_buffer[index].value_ptr());
            index = nextIndex(index);
        }

        return result;
    }

    void clear() {
        WriteGuard guard(_lock);

        const std::size_t cap = capacityUnlocked();
        for (std::size_t i = 0; i < cap; ++i) {
            destroySlot(i);
        }

        _head = 0;
        _tail = 0;
        _size = 0;
    }
};
