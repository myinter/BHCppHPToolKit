// SPDX-License-Identifier: MIT
#pragma once

#include "../Memory/BlockMemPool.hpp"

#include <charconv>
#include <functional>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

// Byte string with value semantics and tagged-pointer SSO (small string optimization).
// Reuses the 24B Block<char> handle (cached direct data pointer) for up to 22 inline bytes (+ NUL)
// before allocating from the backing BlockMemPool. sizeof(PooledString) == 32 bytes on 64-bit.
class PooledString {
    static_assert(alignof(BlockMemPool) >= 2, "BlockMemPool alignment must leave tag bit 0 free");

    static constexpr std::uintptr_t kInlineBit = 1;

public:
    using size_type = std::size_t;

    static constexpr size_type kInlineCapacity = sizeof(BlockMemPool::Block<char>) - 2;  // 1B len + NUL

    explicit PooledString(BlockMemPool& pool = BlockMemPool::global()) noexcept
        : poolTag_(reinterpret_cast<std::uintptr_t>(&pool) | kInlineBit) {
        storage_.sso.len = 0;
        storage_.sso.data[0] = '\0';
    }

    explicit PooledString(std::string_view text,
                          BlockMemPool& pool = BlockMemPool::global())
        : PooledString(pool) {
        append(text);
    }

    PooledString(const PooledString& other)
        : PooledString(other.view(), *other.pool()) {}

    PooledString(PooledString&& other) noexcept
        : poolTag_(other.poolTag_) {
        if (other.isInline()) {
            storage_.sso.len = other.storage_.sso.len;
            std::memcpy(storage_.sso.data, other.storage_.sso.data, other.storage_.sso.len + 1);
            other.storage_.sso.len = 0;
            other.storage_.sso.data[0] = '\0';
        } else {
            new (&storage_.block) BlockMemPool::Block<char>(std::move(other.storage_.block));
            other.resetToEmptyInline();
        }
    }

    ~PooledString() {
        if (!isInline()) {
            storage_.block.~Block();
        }
    }

    PooledString& operator=(const PooledString& other) {
        if (this != &other) assign(other.view());
        return *this;
    }

    PooledString& operator=(PooledString&& other) {
        if (this != &other) {
            if (pool() == other.pool() && !other.isInline()) {
                if (!isInline()) {
                    storage_.block = std::move(other.storage_.block);
                } else {
                    new (&storage_.block) BlockMemPool::Block<char>(std::move(other.storage_.block));
                    poolTag_ &= ~kInlineBit;
                }
                other.resetToEmptyInline();
            } else {
                assign(other.view());
                other.clear();
            }
        }
        return *this;
    }

    bool isInline() const noexcept { return (poolTag_ & kInlineBit) != 0; }

    const char* data() const noexcept {
        return isInline()
            ? storage_.sso.data
            : reinterpret_cast<const char*>(storage_.block.data());
    }

    char* data() noexcept {
        return isInline()
            ? storage_.sso.data
            : reinterpret_cast<char*>(storage_.block.data());
    }

    PooledString& operator=(std::string_view text) { return assign(text); }

    void resize(size_type count) {
        reserve(count);
        const size_type oldSize = size();
        char* buf = data();
        if (count > oldSize) std::memset(buf + oldSize, 0, count - oldSize);
        setSize(count);
        buf[count] = '\0';
    }

    // Grow without zero-filling the newly exposed bytes; the caller must write
    // every byte up to the resulting size before exposing the string.
    void resizeForOverwrite(size_type count) {
        reserve(count);
        setSize(count);
        data()[count] = '\0';
    }

    const BlockMemPool& memoryPool() const noexcept { return *pool(); }

    const char* c_str() const noexcept { return data(); }
    size_type size() const noexcept {
        return isInline() ? static_cast<size_type>(storage_.sso.len) : storage_.block.byte_size();
    }
    size_type capacity() const noexcept {
        return isInline() ? kInlineCapacity : (storage_.block.capacity() - 1);
    }
    bool empty() const noexcept { return size() == 0; }
    // Single inline-bit check for both data and size (hot path for hashing/equality).
    std::string_view view() const noexcept {
        if (isInline()) {
            return std::string_view(storage_.sso.data, static_cast<size_type>(storage_.sso.len));
        }
        const auto* block = &storage_.block;
        return std::string_view(reinterpret_cast<const char*>(block->data()), block->byte_size());
    }
    operator std::string_view() const noexcept { return view(); }
    char operator[](size_type i) const noexcept { return data()[i]; }
    char& operator[](size_type i) noexcept { return data()[i]; }

    void clear() noexcept {
        setSize(0);
        data()[0] = '\0';
    }

    void reserve(size_type count) {
        if (count <= capacity()) return;
        const size_type oldSize = size();
        auto storage = allocate(count);
        std::memcpy(storage.data(), c_str(), oldSize + 1);
        replaceWithHeap(std::move(storage), oldSize);
    }

    PooledString& assign(std::string_view text) {
        if (text.empty()) {
            clear();
        } else if (text.size() > capacity()) {
            auto storage = allocate(text.size());
            std::memcpy(storage.data(), text.data(), text.size());
            storage[text.size()] = '\0';
            replaceWithHeap(std::move(storage), text.size());
        } else {
            char* buf = data();
            std::memmove(buf, text.data(), text.size());
            setSize(text.size());
            buf[text.size()] = '\0';
        }
        return *this;
    }

    PooledString& append(std::string_view text) {
        if (text.empty()) return *this;
        const size_type oldSize = size();
        if (text.size() > maxSize() - oldSize) {
            throw std::length_error("PooledString size overflow");
        }

        const auto newSize = oldSize + text.size();
        if (newSize > capacity()) {
            // Keep the old buffer alive until a possibly aliased view is copied.
            auto storage = allocate(newSize);
            std::memcpy(storage.data(), c_str(), oldSize);
            std::memcpy(storage.data() + oldSize, text.data(), text.size());
            storage[newSize] = '\0';
            replaceWithHeap(std::move(storage), newSize);
        } else {
            char* buf = data();
            std::memmove(buf + oldSize, text.data(), text.size());
            setSize(newSize);
            buf[newSize] = '\0';
        }
        return *this;
    }

    // Append two non-overlapping views with a single capacity check and NUL write.
    PooledString& appendPair(std::string_view first, std::string_view second) {
        if (first.empty()) return append(second);
        if (second.empty()) return append(first);
        const size_type oldSize = size();
        if (first.size() > maxSize() - oldSize || second.size() > maxSize() - oldSize - first.size()) {
            throw std::length_error("PooledString size overflow");
        }
        const auto newSize = oldSize + first.size() + second.size();
        if (newSize > capacity()) {
            auto storage = allocate(newSize);
            if (oldSize > 0) std::memcpy(storage.data(), c_str(), oldSize);
            std::memcpy(storage.data() + oldSize, first.data(), first.size());
            std::memcpy(storage.data() + oldSize + first.size(), second.data(), second.size());
            storage[newSize] = '\0';
            replaceWithHeap(std::move(storage), newSize);
        } else {
            char* buf = data();
            std::memcpy(buf + oldSize, first.data(), first.size());
            std::memcpy(buf + oldSize + first.size(), second.data(), second.size());
            setSize(newSize);
            buf[newSize] = '\0';
        }
        return *this;
    }

    PooledString& operator+=(std::string_view text) { return append(text); }
    void push_back(char value) { append(std::string_view(&value, 1)); }

    // ---------- Numeric conversions (locale-independent via <charconv>) ----------

    // Format an integer (base 2..36) and append directly without intermediate allocation.
    template<typename T, std::enable_if_t<std::is_integral_v<T> && !std::is_same_v<std::remove_cv_t<T>, bool>, int> = 0>
    PooledString& appendNumber(T value, int base = 10) {
        char buf[80];
        auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value, base);
        if (ec != std::errc{}) {
            throw std::invalid_argument("PooledString::appendNumber integer format failed");
        }
        return append(std::string_view(buf, static_cast<std::size_t>(ptr - buf)));
    }

    // Format a floating-point value (shortest round-trip) and append directly.
    template<typename T, std::enable_if_t<std::is_floating_point_v<T>, int> = 0>
    PooledString& appendNumber(T value, std::chars_format fmt = std::chars_format::general) {
        char buf[128];
        auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value, fmt);
        if (ec != std::errc{}) {
            throw std::length_error("PooledString::appendNumber float format failed");
        }
        return append(std::string_view(buf, static_cast<std::size_t>(ptr - buf)));
    }

    // Format a floating-point value with explicit precision and append directly.
    template<typename T, std::enable_if_t<std::is_floating_point_v<T>, int> = 0>
    PooledString& appendNumber(T value, std::chars_format fmt, int precision) {
        char buf[256];
        auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value, fmt, precision);
        if (ec != std::errc{}) {
            throw std::length_error("PooledString::appendNumber float format failed");
        }
        return append(std::string_view(buf, static_cast<std::size_t>(ptr - buf)));
    }

    // Construct a PooledString from an integer (base 2..36). Short numbers stay inline (no pool alloc).
    template<typename T, std::enable_if_t<std::is_integral_v<T> && !std::is_same_v<std::remove_cv_t<T>, bool>, int> = 0>
    static PooledString fromNumber(T value, int base = 10,
                                   BlockMemPool& pool = BlockMemPool::global()) {
        PooledString out(pool);
        out.appendNumber(value, base);
        return out;
    }

    // Construct a PooledString from a floating-point value.
    template<typename T, std::enable_if_t<std::is_floating_point_v<T>, int> = 0>
    static PooledString fromNumber(T value,
                                   std::chars_format fmt = std::chars_format::general,
                                   BlockMemPool& pool = BlockMemPool::global()) {
        PooledString out(pool);
        out.appendNumber(value, fmt);
        return out;
    }

    // Construct a PooledString from a floating-point value with explicit precision.
    template<typename T, std::enable_if_t<std::is_floating_point_v<T>, int> = 0>
    static PooledString fromNumber(T value,
                                   std::chars_format fmt,
                                   int precision,
                                   BlockMemPool& pool = BlockMemPool::global()) {
        PooledString out(pool);
        out.appendNumber(value, fmt, precision);
        return out;
    }

    // Strictly parse the full string as an integer (rejects empty, trailing garbage, overflow).
    template<typename T, std::enable_if_t<std::is_integral_v<T> && !std::is_same_v<std::remove_cv_t<T>, bool>, int> = 0>
    bool tryParse(T& out, int base = 10) const noexcept {
        const std::string_view sv = view();
        if (sv.empty()) return false;
        const char* first = sv.data();
        const char* last = first + sv.size();
        T value{};
        auto [ptr, ec] = std::from_chars(first, last, value, base);
        if (ec != std::errc{} || ptr != last) return false;
        out = value;
        return true;
    }

    // Strictly parse the full string as a floating-point number.
    template<typename T, std::enable_if_t<std::is_floating_point_v<T>, int> = 0>
    bool tryParse(T& out, std::chars_format fmt = std::chars_format::general) const noexcept {
        const std::string_view sv = view();
        if (sv.empty()) return false;
        const char* first = sv.data();
        const char* last = first + sv.size();
        T value{};
        auto [ptr, ec] = std::from_chars(first, last, value, fmt);
        if (ec != std::errc{} || ptr != last) return false;
        out = value;
        return true;
    }

    template<typename T, std::enable_if_t<std::is_integral_v<T> && !std::is_same_v<std::remove_cv_t<T>, bool>, int> = 0>
    std::optional<T> parse(int base = 10) const noexcept {
        T value{};
        if (!tryParse(value, base)) return std::nullopt;
        return value;
    }

    template<typename T, std::enable_if_t<std::is_floating_point_v<T>, int> = 0>
    std::optional<T> parse(std::chars_format fmt = std::chars_format::general) const noexcept {
        T value{};
        if (!tryParse(value, fmt)) return std::nullopt;
        return value;
    }

    template<typename T, std::enable_if_t<std::is_integral_v<T> && !std::is_same_v<std::remove_cv_t<T>, bool>, int> = 0>
    T parseOr(T fallback, int base = 10) const noexcept {
        T value{};
        return tryParse(value, base) ? value : fallback;
    }

    template<typename T, std::enable_if_t<std::is_floating_point_v<T>, int> = 0>
    T parseOr(T fallback, std::chars_format fmt = std::chars_format::general) const noexcept {
        T value{};
        return tryParse(value, fmt) ? value : fallback;
    }

    friend PooledString operator+(PooledString left, std::string_view right) {
        left.append(right);
        return left;
    }

    friend PooledString operator+(std::string_view left, const PooledString& right) {
        PooledString result(*right.pool());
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
    struct InlineStorage {
        std::uint8_t len;
        char data[kInlineCapacity + 1];
    };

    union Storage {
        Storage() noexcept {}
        ~Storage() noexcept {}
        BlockMemPool::Block<char> block;
        InlineStorage sso;
    };

    static_assert(sizeof(InlineStorage) <= sizeof(BlockMemPool::Block<char>),
                  "InlineStorage must fit in Block<char>");
    static_assert(kInlineCapacity <= 255, "kInlineCapacity must fit in uint8_t");

    static constexpr size_type maxSize() noexcept {
        return static_cast<size_type>(std::numeric_limits<std::uint32_t>::max()) - 1;
    }

    BlockMemPool* pool() const noexcept {
        return reinterpret_cast<BlockMemPool*>(poolTag_ & ~kInlineBit);
    }

    void setSize(size_type newSize) noexcept {
        if (isInline()) {
            storage_.sso.len = static_cast<std::uint8_t>(newSize);
        } else {
            storage_.block.set_byte_size(newSize);
        }
    }

    void resetToEmptyInline() noexcept {
        storage_.block.~Block();
        poolTag_ |= kInlineBit;
        storage_.sso.len = 0;
        storage_.sso.data[0] = '\0';
    }

    void replaceWithHeap(BlockMemPool::Block<char>&& block, size_type newSize) noexcept {
        block.set_byte_size(newSize);
        if (isInline()) {
            new (&storage_.block) BlockMemPool::Block<char>(std::move(block));
            poolTag_ &= ~kInlineBit;
        } else {
            storage_.block = std::move(block);
        }
    }

    BlockMemPool::Block<char> allocate(size_type cap) {
        if (cap > maxSize()) throw std::length_error("PooledString size overflow");
        return pool()->allocateAs<char>(cap + 1);
    }

    std::uintptr_t poolTag_;
    Storage storage_;
};

// Transparent hash/equality helpers for string-like keys (std::string, PooledString,
// std::string_view, C strings). Pair them with PooledHashMap's heterogeneous lookup
// so find/contains/erase never construct a temporary owning key.
struct PooledStringHash {
    using is_transparent = void;

    std::size_t operator()(std::string_view text) const noexcept {
        return std::hash<std::string_view>{}(text);
    }
    std::size_t operator()(const PooledString& text) const noexcept {
        return operator()(text.view());
    }
};

struct PooledStringEqual {
    using is_transparent = void;

    bool operator()(std::string_view left, std::string_view right) const noexcept {
        return left == right;
    }
    bool operator()(const PooledString& left, const PooledString& right) const noexcept {
        const auto lv = left.view();
        const auto rv = right.view();
        return lv.size() == rv.size() &&
               (lv.empty() || std::memcmp(lv.data(), rv.data(), lv.size()) == 0);
    }
    bool operator()(const PooledString& left, std::string_view right) const noexcept {
        const auto lv = left.view();
        return lv.size() == right.size() &&
               (lv.empty() || std::memcmp(lv.data(), right.data(), lv.size()) == 0);
    }
    bool operator()(std::string_view left, const PooledString& right) const noexcept {
        return (*this)(right, left);
    }
};
