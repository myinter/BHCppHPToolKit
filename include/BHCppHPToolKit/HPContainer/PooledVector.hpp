// SPDX-License-Identifier: MIT
// Copyright (c) 2025 Bighiung
/*
 * PooledVector.hpp
 *
 * 基于 BlockMemPool 的动态数组容器，接口风格参考 std::vector。
 * 配合 24B Block 句柄（缓存直接地址）+ tagged-pointer 小对象内联存储（SBO），sizeof(PooledVector<T>) == 40B。
 */

#pragma once

#include "../Memory/BlockMemPool.hpp"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>

template<typename T>
class PooledVector {
    static_assert(alignof(BlockMemPool) >= 2, "BlockMemPool alignment must leave tag bit 0 free");

    static constexpr std::uintptr_t kInlineBit = 1;

    struct HeapStorage {
        BlockMemPool::ByteBlock storage;  // 24B (cached data pointer + Segment metadata)
        std::size_t size = 0;             // 8B
    };                                    // 32B total

    static constexpr bool kCanInline =
        (alignof(T) <= alignof(std::uintptr_t)) &&
        (sizeof(T) > 0) &&
        (sizeof(T) <= sizeof(HeapStorage) - alignof(T));

public:
    using value_type = T;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using reference = T&;
    using const_reference = const T&;
    using pointer = T*;
    using const_pointer = const T*;
    using iterator = T*;
    using const_iterator = const T*;

    static constexpr size_type kInlineCapacity =
        kCanInline
            ? (std::min<size_type>)((sizeof(HeapStorage) - alignof(T)) / sizeof(T), 255)
            : 0;

    PooledVector() noexcept : _poolTag(kInlineBit) {
        _storage.sso.size = 0;
    }

    explicit PooledVector(BlockMemPool& pool) noexcept
        : _poolTag(reinterpret_cast<std::uintptr_t>(&pool) | kInlineBit) {
        _storage.sso.size = 0;
    }

    PooledVector(BlockMemPool& pool, size_type count) : PooledVector(pool) {
        CtorGuard guard{this};
        resize(count);
        guard.release();
    }

    explicit PooledVector(size_type count) : PooledVector() {
        CtorGuard guard{this};
        resize(count);
        guard.release();
    }

    PooledVector(size_type count, const T& value) : PooledVector() {
        CtorGuard guard{this};
        reserve(count);
        for (size_type i = 0; i < count; ++i) {
            emplace_back(value);
        }
        guard.release();
    }

    PooledVector(std::initializer_list<T> init) : PooledVector() {
        CtorGuard guard{this};
        reserve(init.size());
        for (const auto& value : init) {
            emplace_back(value);
        }
        guard.release();
    }

    PooledVector(const PooledVector& other)
        : _poolTag(reinterpret_cast<std::uintptr_t>(other.poolPtr()) | kInlineBit) {
        _storage.sso.size = 0;
        CtorGuard guard{this};
        reserve(other.size());
        for (const auto& value : other) {
            emplace_back(value);
        }
        guard.release();
    }

    PooledVector(PooledVector&& other) noexcept
        : _poolTag(other._poolTag) {
        if (other.isInline()) {
            _storage.sso.size = 0;
            if constexpr (kCanInline) {
                const size_type n = other._storage.sso.size;
                T* dst = inlineData();
                T* src = other.inlineData();
                if constexpr (std::is_trivially_copyable_v<T>) {
                    if (n > 0) std::memcpy(dst, src, n * sizeof(T));
                } else {
                    for (size_type i = 0; i < n; ++i) {
                        new (dst + i) T(std::move(src[i]));
                        src[i].~T();
                    }
                }
                _storage.sso.size = static_cast<std::uint8_t>(n);
                other._storage.sso.size = 0;
            }
        } else {
            new (&_storage.heap) HeapStorage{
                std::move(other._storage.heap.storage),
                other._storage.heap.size};
            other.resetHeapToEmptyInline();
        }
    }

    ~PooledVector() {
        destroy_elements(0, size());
        if (!isInline()) {
            _storage.heap.~HeapStorage();
        }
    }

    PooledVector& operator=(const PooledVector& other) {
        if (this == &other) {
            return *this;
        }

        clear();
        if (poolPtr() != other.poolPtr() && !isInline()) {
            resetHeapToEmptyInline();
        }
        _poolTag = reinterpret_cast<std::uintptr_t>(other.poolPtr()) | (isInline() ? kInlineBit : 0);
        reserve(other.size());
        for (const auto& value : other) {
            emplace_back(value);
        }
        return *this;
    }

    PooledVector& operator=(PooledVector&& other) noexcept {
        if (this == &other) {
            return *this;
        }

        destroy_elements(0, size());
        if (!isInline()) {
            _storage.heap.~HeapStorage();
        }

        _poolTag = other._poolTag;
        if (other.isInline()) {
            _storage.sso.size = 0;
            if constexpr (kCanInline) {
                const size_type n = other._storage.sso.size;
                T* dst = inlineData();
                T* src = other.inlineData();
                if constexpr (std::is_trivially_copyable_v<T>) {
                    if (n > 0) std::memcpy(dst, src, n * sizeof(T));
                } else {
                    for (size_type i = 0; i < n; ++i) {
                        new (dst + i) T(std::move(src[i]));
                        src[i].~T();
                    }
                }
                _storage.sso.size = static_cast<std::uint8_t>(n);
                other._storage.sso.size = 0;
            }
        } else {
            new (&_storage.heap) HeapStorage{
                std::move(other._storage.heap.storage),
                other._storage.heap.size};
            other.resetHeapToEmptyInline();
        }
        return *this;
    }

    bool isInline() const noexcept { return (_poolTag & kInlineBit) != 0; }

    reference at(size_type pos) {
        if (pos >= size()) {
            throw std::out_of_range("PooledVector::at out of range");
        }
        return data()[pos];
    }

    const_reference at(size_type pos) const {
        if (pos >= size()) {
            throw std::out_of_range("PooledVector::at out of range");
        }
        return data()[pos];
    }

    reference operator[](size_type pos) noexcept { return data()[pos]; }
    const_reference operator[](size_type pos) const noexcept { return data()[pos]; }
    reference front() noexcept { return data()[0]; }
    const_reference front() const noexcept { return data()[0]; }
    reference back() noexcept { return data()[size() - 1]; }
    const_reference back() const noexcept { return data()[size() - 1]; }
    pointer data() noexcept { return dataPtr(); }
    const_pointer data() const noexcept { return dataPtr(); }

    iterator begin() noexcept { return dataPtr(); }
    const_iterator begin() const noexcept { return dataPtr(); }
    const_iterator cbegin() const noexcept { return dataPtr(); }
    iterator end() noexcept { return dataPtr() + size(); }
    const_iterator end() const noexcept { return dataPtr() + size(); }
    const_iterator cend() const noexcept { return dataPtr() + size(); }

    bool empty() const noexcept { return size() == 0; }
    size_type size() const noexcept {
        return isInline() ? static_cast<size_type>(_storage.sso.size) : _storage.heap.size;
    }
    size_type capacity() const noexcept {
        return isInline() ? kInlineCapacity : (_storage.heap.storage.byte_capacity() / sizeof(T));
    }

    void reserve(size_type newCapacity) {
        if (newCapacity <= capacity()) {
            return;
        }
        if (newCapacity > (std::numeric_limits<size_type>::max)() / sizeof(T)) {
            throw std::bad_array_new_length();
        }

        const size_type oldSize = size();
        T* oldData = dataPtr();
        auto newStorage = storagePool().allocate(std::max<std::size_t>(sizeof(T) * newCapacity, sizeof(T)));
        T* newData = reinterpret_cast<T*>(newStorage.bytes());

        if constexpr (std::is_trivially_copyable_v<T>) {
            if (oldSize > 0) {
                std::memcpy(newData, oldData, oldSize * sizeof(T));
            }
        } else {
            size_type i = 0;
            try {
                for (; i < oldSize; ++i) {
                    new (newData + i) T(std::move_if_noexcept(oldData[i]));
                }
            } catch (...) {
                for (size_type j = 0; j < i; ++j) {
                    newData[j].~T();
                }
                throw;
            }
        }

        destroy_elements(0, oldSize);
        replaceWithHeap(std::move(newStorage), oldSize);
    }

    void shrink_to_fit() {
        if (isInline()) {
            return;
        }
        const size_type curSize = _storage.heap.size;
        const size_type curCap = _storage.heap.storage.byte_capacity() / sizeof(T);
        if (curSize == curCap) {
            return;
        }
        if (curSize == 0) {
            resetHeapToEmptyInline();
            return;
        }
        if constexpr (kCanInline && (std::is_trivially_copyable_v<T> || std::is_nothrow_move_constructible_v<T>)) {
            if (curSize <= kInlineCapacity) {
                alignas(T) unsigned char tmp[sizeof(T) * kInlineCapacity];
                T* tmpPtr = reinterpret_cast<T*>(tmp);
                T* oldData = reinterpret_cast<T*>(_storage.heap.storage.bytes());
                if constexpr (std::is_trivially_copyable_v<T>) {
                    std::memcpy(tmpPtr, oldData, curSize * sizeof(T));
                } else {
                    for (size_type i = 0; i < curSize; ++i) {
                        new (tmpPtr + i) T(std::move(oldData[i]));
                        oldData[i].~T();
                    }
                }
                _storage.heap.~HeapStorage();
                _poolTag |= kInlineBit;
                T* dst = inlineData();
                if constexpr (std::is_trivially_copyable_v<T>) {
                    std::memcpy(dst, tmpPtr, curSize * sizeof(T));
                } else {
                    for (size_type i = 0; i < curSize; ++i) {
                        new (dst + i) T(std::move(tmpPtr[i]));
                        tmpPtr[i].~T();
                    }
                }
                _storage.sso.size = static_cast<std::uint8_t>(curSize);
                return;
            }
        }

        auto newStorage = storagePool().allocate(sizeof(T) * curSize);
        T* newData = reinterpret_cast<T*>(newStorage.bytes());
        T* oldData = reinterpret_cast<T*>(_storage.heap.storage.bytes());

        if constexpr (std::is_trivially_copyable_v<T>) {
            std::memcpy(newData, oldData, curSize * sizeof(T));
        } else {
            size_type i = 0;
            try {
                for (; i < curSize; ++i) {
                    new (newData + i) T(std::move_if_noexcept(oldData[i]));
                }
            } catch (...) {
                for (size_type j = 0; j < i; ++j) {
                    newData[j].~T();
                }
                throw;
            }
        }

        destroy_elements(0, curSize);
        _storage.heap.storage = std::move(newStorage);
    }

    void clear() noexcept {
        destroy_elements(0, size());
        setSize(0);
    }

    template<typename... Args>
    reference emplace_back(Args&&... args) {
        const size_type curSize = size();
        const size_type curCap = capacity();
        if (curSize < curCap) {
            T* dst = dataPtr();
            new (dst + curSize) T(std::forward<Args>(args)...);
            setSize(curSize + 1);
            return dst[curSize];
        }
        const size_type nextCapacity = curCap == 0
            ? 1
            : (curCap > (std::numeric_limits<size_type>::max)() / 2
                ? (std::numeric_limits<size_type>::max)()
                : curCap * 2);
        if (nextCapacity > (std::numeric_limits<size_type>::max)() / sizeof(T)) {
            throw std::bad_array_new_length();
        }
        auto newStorage = storagePool().allocate(std::max<std::size_t>(sizeof(T) * nextCapacity, sizeof(T)));
        T* newData = reinterpret_cast<T*>(newStorage.bytes());
        T* oldData = dataPtr();
        // 先在旧缓冲仍有效时构造新元素，确保 push_back(v[0]) 等自引用参数在扩容期间不会失效。
        new (newData + curSize) T(std::forward<Args>(args)...);
        size_type i = 0;
        try {
            for (; i < curSize; ++i) {
                new (newData + i) T(std::move_if_noexcept(oldData[i]));
            }
        } catch (...) {
            for (size_type j = 0; j < i; ++j) {
                newData[j].~T();
            }
            newData[curSize].~T();
            throw;
        }
        destroy_elements(0, curSize);
        replaceWithHeap(std::move(newStorage), curSize + 1);
        return newData[curSize];
    }

    void push_back(const T& value) { emplace_back(value); }
    void push_back(T&& value) { emplace_back(std::move(value)); }

    void pop_back() {
        const size_type curSize = size();
        if (curSize == 0) {
            return;
        }
        const size_type nextSize = curSize - 1;
        setSize(nextSize);
        dataPtr()[nextSize].~T();
    }

    template<typename... Args>
    iterator emplace(const_iterator pos, Args&&... args) {
        const size_type index = static_cast<size_type>(pos - cbegin());
        const size_type curSize = size();
        if (index == curSize) {
            emplace_back(std::forward<Args>(args)...);
            return begin() + index;
        }

        // 先构造临时值，确保自引用参数在扩容或移动前安全，且构造失败时不破坏原数组。
        T temp(std::forward<Args>(args)...);
        ensure_capacity_for_one_more();

        T* dst = dataPtr();
        new (dst + curSize) T(std::move_if_noexcept(dst[curSize - 1]));
        try {
            for (size_type i = curSize - 1; i > index; --i) {
                dst[i] = std::move_if_noexcept(dst[i - 1]);
            }
            dst[index] = std::move(temp);
        } catch (...) {
            dst[curSize].~T();
            throw;
        }
        setSize(curSize + 1);
        return dst + index;
    }

    iterator insert(const_iterator pos, const T& value) { return emplace(pos, value); }
    iterator insert(const_iterator pos, T&& value) { return emplace(pos, std::move(value)); }

    iterator erase(const_iterator pos) {
        const size_type index = static_cast<size_type>(pos - cbegin());
        const size_type curSize = size();
        if (index >= curSize) {
            return end();
        }

        T* dst = dataPtr();
        for (size_type i = index; i + 1 < curSize; ++i) {
            dst[i] = std::move_if_noexcept(dst[i + 1]);
        }
        const size_type nextSize = curSize - 1;
        setSize(nextSize);
        dst[nextSize].~T();
        return dst + index;
    }

    void resize(size_type count) {
        const size_type curSize = size();
        if (count < curSize) {
            destroy_elements(count, curSize);
            setSize(count);
            return;
        }

        reserve(count);
        if constexpr (std::is_trivial_v<T>) {
            if (count > curSize) {
                std::memset(dataPtr() + curSize, 0, (count - curSize) * sizeof(T));
                setSize(count);
            }
        } else {
            while (size() < count) {
                emplace_back();
            }
        }
    }

    void resize(size_type count, const value_type& value) {
        const size_type curSize = size();
        if (count < curSize) {
            destroy_elements(count, curSize);
            setSize(count);
            return;
        }

        // 若需要扩容且传入引用指向当前容器内部元素，先复制保存以避免 reserve() 后悬垂。
        if (count > capacity() && curSize > 0) {
            const value_type* valPtr = std::addressof(value);
            T* curData = dataPtr();
            const bool aliases = !std::less<const value_type*>{}(valPtr, curData) &&
                                 std::less<const value_type*>{}(valPtr, curData + curSize);
            if (aliases) {
                value_type copy(value);
                reserve(count);
                while (size() < count) {
                    emplace_back(copy);
                }
                return;
            }
        }

        reserve(count);
        while (size() < count) {
            emplace_back(value);
        }
    }

private:
    struct InlineStorage {
        std::uint8_t size = 0;
        alignas(kCanInline ? alignof(T) : 1) unsigned char raw[kCanInline ? sizeof(T) * kInlineCapacity : 1]{};
    };

    union Storage {
        Storage() noexcept {}
        ~Storage() noexcept {}
        HeapStorage heap;
        InlineStorage sso;
    };

    static_assert(sizeof(InlineStorage) <= sizeof(HeapStorage), "InlineStorage must fit in HeapStorage");

    struct CtorGuard {
        PooledVector* self;
        void release() noexcept { self = nullptr; }
        ~CtorGuard() noexcept {
            if (self) {
                self->clear();
            }
        }
    };

    BlockMemPool* poolPtr() const noexcept {
        return reinterpret_cast<BlockMemPool*>(_poolTag & ~kInlineBit);
    }

    BlockMemPool& storagePool() const {
        if (auto* p = poolPtr()) return *p;
        return BlockMemPool::global();
    }

    T* inlineData() noexcept {
        return reinterpret_cast<T*>(_storage.sso.raw);
    }

    const T* inlineData() const noexcept {
        return reinterpret_cast<const T*>(_storage.sso.raw);
    }

    T* dataPtr() noexcept {
        if (isInline()) {
            return kCanInline ? inlineData() : nullptr;
        }
        return reinterpret_cast<T*>(_storage.heap.storage.bytes());
    }

    const T* dataPtr() const noexcept {
        if (isInline()) {
            return kCanInline ? inlineData() : nullptr;
        }
        return reinterpret_cast<const T*>(_storage.heap.storage.bytes());
    }

    void setSize(size_type newSize) noexcept {
        if (isInline()) {
            _storage.sso.size = static_cast<std::uint8_t>(newSize);
        } else {
            _storage.heap.size = newSize;
        }
    }

    void resetHeapToEmptyInline() noexcept {
        _storage.heap.~HeapStorage();
        _poolTag |= kInlineBit;
        _storage.sso.size = 0;
    }

    void replaceWithHeap(BlockMemPool::ByteBlock&& block, size_type newSize) noexcept {
        if (isInline()) {
            new (&_storage.heap) HeapStorage{std::move(block), newSize};
            _poolTag &= ~kInlineBit;
        } else {
            _storage.heap.storage = std::move(block);
            _storage.heap.size = newSize;
        }
    }

    void ensure_capacity_for_one_more() {
        if (size() < capacity()) {
            return;
        }
        const size_type curCap = capacity();
        const size_type nextCapacity = curCap == 0
            ? 1
            : (curCap > (std::numeric_limits<size_type>::max)() / 2
                ? (std::numeric_limits<size_type>::max)()
                : curCap * 2);
        reserve(nextCapacity);
    }

    void destroy_elements(size_type from, size_type to) noexcept {
        if constexpr (!std::is_trivially_destructible_v<T>) {
            T* dst = dataPtr();
            for (size_type i = from; i < to; ++i) {
                dst[i].~T();
            }
        }
    }

private:
    std::uintptr_t _poolTag = kInlineBit;
    Storage _storage;
};
