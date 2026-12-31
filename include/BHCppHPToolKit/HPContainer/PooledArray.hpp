// SPDX-License-Identifier: MIT
#pragma once

#include "../Memory/BlockMemPool.hpp"

#include <cstddef>
#include <limits>
#include <memory>
#include <new>
#include <utility>

// Fixed-size owned array. The supplied pool must outlive the array.
template<class T>
class PooledArray {
public:
    PooledArray() noexcept = default;

    PooledArray(BlockMemPool& pool, std::size_t count) {
        if (count > std::numeric_limits<std::size_t>::max() / sizeof(T))
            throw std::bad_array_new_length();
        if (!count) return;
        storage_ = pool.allocateAligned(count * sizeof(T), alignof(T));
        try {
            for (; size_ < count; ++size_) std::construct_at(data() + size_);
        } catch (...) {
            clear();
            throw;
        }
    }

    PooledArray(const PooledArray&) = delete;
    PooledArray& operator=(const PooledArray&) = delete;
    PooledArray(PooledArray&& other) noexcept
        : storage_(std::move(other.storage_)), size_(std::exchange(other.size_, 0)) {}
    PooledArray& operator=(PooledArray&& other) noexcept {
        if (this != &other) {
            clear();
            storage_ = std::move(other.storage_);
            size_ = std::exchange(other.size_, 0);
        }
        return *this;
    }
    ~PooledArray() { clear(); }

    T* data() noexcept { return reinterpret_cast<T*>(storage_.data()); }
    const T* data() const noexcept { return reinterpret_cast<const T*>(storage_.data()); }
    std::size_t size() const noexcept { return size_; }
    T& operator[](std::size_t index) noexcept { return data()[index]; }
    const T& operator[](std::size_t index) const noexcept { return data()[index]; }

private:
    void clear() noexcept {
        while (size_) std::destroy_at(data() + --size_);
        storage_ = {};
    }

    BlockMemPool::ByteBlock storage_;
    std::size_t size_ = 0;
};
