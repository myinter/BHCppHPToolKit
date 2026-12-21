// SPDX-License-Identifier: MIT
#pragma once

#include "../Memory/BlockMemPool.hpp"

#include <cstring>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <utility>

// Byte string with value semantics. The backing pool must outlive the string.
class PooledString {
public:
    using size_type = std::size_t;

    explicit PooledString(BlockMemPool& pool = BlockMemPool::global()) noexcept
        : pool_(&pool) {}

    explicit PooledString(std::string_view text,
                          BlockMemPool& pool = BlockMemPool::global())
        : PooledString(pool) {
        append(text);
    }

    PooledString(const PooledString& other)
        : PooledString(other.view(), *other.pool_) {}

    PooledString(PooledString&& other) noexcept
        : pool_(other.pool_), block_(std::move(other.block_)),
          size_(std::exchange(other.size_, 0)) {}

    PooledString& operator=(const PooledString& other) {
        if (this != &other) assign(other.view());
        return *this;
    }

    PooledString& operator=(PooledString&& other) {
        if (this != &other) {
            if (pool_ == other.pool_) {
                block_ = std::move(other.block_);
                size_ = std::exchange(other.size_, 0);
            } else {
                assign(other.view());
                other.clear();
            }
        }
        return *this;
    }

    const char* data() const noexcept {
        return block_ ? reinterpret_cast<const char*>(block_.data()) : "";
    }

    char* data() {
        if (!block_) reserve(1);
        return reinterpret_cast<char*>(block_.data());
    }

    PooledString& operator=(std::string_view text) { return assign(text); }

    void resize(size_type count) {
        reserve(count);
        if (!block_) return;
        if (count > size_) std::memset(block_.data() + size_, 0, count - size_);
        size_ = count;
        block_[size_] = 0;
    }

    const BlockMemPool& memoryPool() const noexcept { return *pool_; }

    const char* c_str() const noexcept { return data(); }
    size_type size() const noexcept { return size_; }
    size_type capacity() const noexcept { return block_ ? block_.capacity() - 1 : 0; }
    bool empty() const noexcept { return size_ == 0; }
    std::string_view view() const noexcept { return {data(), size_}; }
    operator std::string_view() const noexcept { return view(); }
    char operator[](size_type i) const noexcept { return data()[i]; }
    char& operator[](size_type i) { return data()[i]; }

    void clear() noexcept {
        size_ = 0;
        if (block_) block_[0] = 0;
    }

    void reserve(size_type count) {
        if (count <= capacity()) return;
        auto storage = allocate(count);
        std::memcpy(storage.data(), c_str(), size_ + 1);
        block_ = std::move(storage);
    }

    PooledString& assign(std::string_view text) {
        if (text.empty()) {
            clear();
        } else if (text.size() > capacity()) {
            auto storage = allocate(text.size());
            std::memcpy(storage.data(), text.data(), text.size());
            storage[text.size()] = 0;
            block_ = std::move(storage);
            size_ = text.size();
        } else {
            std::memmove(block_.data(), text.data(), text.size());
            size_ = text.size();
            block_[size_] = 0;
        }
        return *this;
    }

    PooledString& append(std::string_view text) {
        if (text.empty()) return *this;
        if (text.size() > maxSize() - size_) {
            throw std::length_error("PooledString size overflow");
        }

        const auto newSize = size_ + text.size();
        if (newSize > capacity()) {
            // Keep the old block alive until a possibly aliased view is copied.
            auto storage = allocate(newSize);
            std::memcpy(storage.data(), c_str(), size_);
            std::memcpy(storage.data() + size_, text.data(), text.size());
            block_ = std::move(storage);
        } else {
            std::memmove(block_.data() + size_, text.data(), text.size());
        }

        size_ = newSize;
        block_[size_] = 0;
        return *this;
    }

    // Append two non-overlapping views with a single capacity check and NUL write.
    PooledString& appendPair(std::string_view first, std::string_view second) {
        if (first.empty()) return append(second);
        if (second.empty()) return append(first);
        if (first.size() > maxSize() - size_ || second.size() > maxSize() - size_ - first.size()) {
            throw std::length_error("PooledString size overflow");
        }
        const auto newSize = size_ + first.size() + second.size();
        if (newSize > capacity()) {
            auto storage = allocate(newSize);
            if (size_ > 0) std::memcpy(storage.data(), c_str(), size_);
            std::memcpy(storage.data() + size_, first.data(), first.size());
            std::memcpy(storage.data() + size_ + first.size(), second.data(), second.size());
            block_ = std::move(storage);
        } else {
            std::memcpy(block_.data() + size_, first.data(), first.size());
            std::memcpy(block_.data() + size_ + first.size(), second.data(), second.size());
        }
        size_ = newSize;
        block_[size_] = 0;
        return *this;
    }

    PooledString& operator+=(std::string_view text) { return append(text); }
    void push_back(char value) { append(std::string_view(&value, 1)); }

    friend PooledString operator+(PooledString left, std::string_view right) {
        left.append(right);
        return left;
    }

    friend PooledString operator+(std::string_view left, const PooledString& right) {
        PooledString result(*right.pool_);
        result.reserve(left.size() + right.size());
        result.append(left);
        result.append(right.view());
        return result;
    }

    friend PooledString operator+(PooledString left, const PooledString& right) {
        left.append(right.view());
        return left;
    }

    friend bool operator==(const PooledString& left, std::string_view right) noexcept {
        return left.view() == right;
    }

    friend bool operator==(const PooledString& left, const PooledString& right) noexcept {
        return left.view() == right.view();
    }

private:
    static constexpr size_type maxSize() noexcept {
        return std::numeric_limits<size_type>::max() - 1;
    }

    BlockMemPool::Block<char> allocate(size_type capacity) {
        if (capacity > maxSize()) throw std::length_error("PooledString size overflow");
        return pool_->allocateAs<char>(capacity + 1);
    }

    BlockMemPool* pool_;
    BlockMemPool::Block<char> block_;
    size_type size_{0};
};
