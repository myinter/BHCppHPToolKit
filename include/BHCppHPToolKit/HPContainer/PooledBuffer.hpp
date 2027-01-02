// SPDX-License-Identifier: MIT
#pragma once

#include "../Memory/BlockMemPool.hpp"
#include <cstddef>
#include <bit>
#include <cstring>
#include <algorithm>
#include <functional>
#include <stdexcept>
#include <string_view>
#include <utility>

// Owned binary bytes. Unlike PooledString, no trailing NUL is allocated.
class PooledBuffer {
public:
    explicit PooledBuffer(BlockMemPool& pool = BlockMemPool::global()) noexcept : pool_(&pool) {}
    PooledBuffer(const PooledBuffer& other) : PooledBuffer(*other.pool_) {
        resizeForOverwrite(other.size());
        if (size()) std::memcpy(data(), other.data(), size());
    }
    PooledBuffer(PooledBuffer&&) noexcept = default;
    PooledBuffer& operator=(const PooledBuffer& other) {
        if (this != &other) {
            PooledBuffer copy(other);
            *this = std::move(copy);
        }
        return *this;
    }
    PooledBuffer& operator=(PooledBuffer&&) noexcept = default;

    void reserve(std::size_t capacity) {
        if (capacity <= this->capacity()) return;
        // Preserve the buffer's geometric capacity contract as block classes
        // become finer grained.
        if (capacity > BlockMemPool::maxBlockBytes) throw std::bad_alloc();
        auto replacement = pool_->allocate(std::bit_ceil(capacity));
        if (size()) std::memcpy(replacement.bytes(), data(), size());
        replacement.set_byte_size(size());
        block_ = std::move(replacement);
    }
    void resizeForOverwrite(std::size_t size) {
        reserve(size);
        if (block_) block_.set_byte_size(size);
    }
    void append(std::string_view bytes) {
        if (bytes.empty()) return;
        const auto old = size();
        if (bytes.size() > BlockMemPool::maxBlockBytes - old) throw std::length_error("PooledBuffer size overflow");
        const auto next = old + bytes.size();
        const auto* base = reinterpret_cast<const char*>(data());
        std::less<const char*> less;
        const bool alias = base && !less(bytes.data(), base) && !less(base + old, bytes.data()) &&
                           bytes.size() <= static_cast<std::size_t>(base + old - bytes.data());
        const auto offset = alias ? static_cast<std::size_t>(bytes.data() - base) : 0;
        if (next > capacity()) {
            const auto grown = capacity() > BlockMemPool::maxBlockBytes / 2
                ? BlockMemPool::maxBlockBytes : capacity() * 2;
            reserve(std::max(next, grown));
        }
        auto* dst = reinterpret_cast<char*>(data());
        const char* src = alias ? dst + offset : bytes.data();
        std::memmove(dst + old, src, bytes.size());
        block_.set_byte_size(next);
    }
    void assign(std::string_view bytes) {
        if (bytes.empty()) return clear();
        if (bytes.size() <= capacity()) {
            std::memmove(data(), bytes.data(), bytes.size());
            block_.set_byte_size(bytes.size());
            return;
        }
        PooledBuffer copy(*pool_);
        copy.append(bytes);
        *this = std::move(copy);
    }
    void clear() noexcept { if (block_) block_.set_byte_size(0); }
    std::byte* data() noexcept { return reinterpret_cast<std::byte*>(block_.bytes()); }
    const std::byte* data() const noexcept { return reinterpret_cast<const std::byte*>(block_.bytes()); }
    std::size_t size() const noexcept { return block_.byte_size(); }
    std::size_t capacity() const noexcept { return block_.byte_capacity(); }
    bool empty() const noexcept { return size() == 0; }
    std::string_view view() const noexcept {
        return empty() ? std::string_view{} : std::string_view(reinterpret_cast<const char*>(data()), size());
    }
private:
    BlockMemPool* pool_;
    BlockMemPool::ByteBlock block_;
};
