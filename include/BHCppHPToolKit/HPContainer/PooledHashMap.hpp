// SPDX-License-Identifier: MIT
// Copyright (c) 2025 Bighiung
/*
 * PooledHashMap.hpp
 *
 * 基于 BlockMemPool分配内存空间 的哈希映射容器，接口风格参考 std::unordered_map。
 * 相当于池化分配版本的 std::unordered_map，适用于频繁插入/删除且对性能敏感的场景。
 * 特别是局部临时对象，池化分配内部空间可以显著减少内存碎片和分配开销。
 */

#pragma once

#include "../Foundations/MathBits.hpp"
#include "../Memory/BlockMemPool.hpp"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iterator>
#include <stdexcept>
#include <type_traits>
#include <utility>

template<typename Key,
         typename T,
         typename Hash = std::hash<Key>,
         typename KeyEqual = std::equal_to<Key>>
class PooledHashMap {
public:
    using key_type = Key;
    using mapped_type = T;
    using value_type = std::pair<const Key, T>;
    using size_type = std::size_t;

private:
    template <typename H, typename E, typename = void>
    struct has_transparent_lookup : std::false_type {};

    template <typename H, typename E>
    struct has_transparent_lookup<
        H, E, std::void_t<typename H::is_transparent, typename E::is_transparent>>
        : std::true_type {};

    template <typename LookupKey>
    static constexpr bool is_transparent_lookup_v =
        !std::is_same_v<std::decay_t<LookupKey>, key_type> &&
        has_transparent_lookup<Hash, KeyEqual>::value;

private:
    struct Entry {
        enum State : uint8_t {
            Empty = 0,
            Occupied = 1,
            Erased = 2
        };

        // 32 位哈希足以索引当前规模的开放寻址表，条目缩小 8B。
        std::uint32_t hash = 0;
        uint8_t state = Empty;
        alignas(value_type) unsigned char storage[sizeof(value_type)];

        value_type* value_ptr() noexcept {
            return reinterpret_cast<value_type*>(storage);
        }

        const value_type* value_ptr() const noexcept {
            return reinterpret_cast<const value_type*>(storage);
        }
    };

public:
    class iterator {
    public:
        using difference_type = std::ptrdiff_t;
        using value_type = typename PooledHashMap::value_type;
        using pointer = value_type*;
        using reference = value_type&;
        using iterator_category = std::forward_iterator_tag;

        iterator() = default;

        reference operator*() const noexcept { return *_map->_entries[_index].value_ptr(); }
        pointer operator->() const noexcept { return _map->_entries[_index].value_ptr(); }

        iterator& operator++() {
            advance();
            return *this;
        }

        iterator operator++(int) {
            iterator temp(*this);
            advance();
            return temp;
        }

        friend bool operator==(const iterator& lhs, const iterator& rhs) noexcept {
            return lhs._map == rhs._map && lhs._index == rhs._index;
        }

        friend bool operator!=(const iterator& lhs, const iterator& rhs) noexcept {
            return !(lhs == rhs);
        }

    private:
        friend class PooledHashMap;

        iterator(PooledHashMap* map, size_type index) noexcept
            : _map(map), _index(index) {
            skip_to_occupied();
        }

        void advance() noexcept {
            ++_index;
            skip_to_occupied();
        }

        void skip_to_occupied() noexcept {
            while (_map && _index < _map->_bucketCount && _map->_entries[_index].state != Entry::Occupied) {
                ++_index;
            }
        }

        PooledHashMap* _map = nullptr;
        size_type _index = 0;
    };

    class const_iterator {
    public:
        using difference_type = std::ptrdiff_t;
        using value_type = const typename PooledHashMap::value_type;
        using pointer = const typename PooledHashMap::value_type*;
        using reference = const typename PooledHashMap::value_type&;
        using iterator_category = std::forward_iterator_tag;

        const_iterator() = default;
        const_iterator(const iterator& other) noexcept : _map(other._map), _index(other._index) {}

        reference operator*() const noexcept { return *_map->_entries[_index].value_ptr(); }
        pointer operator->() const noexcept { return _map->_entries[_index].value_ptr(); }

        const_iterator& operator++() {
            advance();
            return *this;
        }

        const_iterator operator++(int) {
            const_iterator temp(*this);
            advance();
            return temp;
        }

        friend bool operator==(const const_iterator& lhs, const const_iterator& rhs) noexcept {
            return lhs._map == rhs._map && lhs._index == rhs._index;
        }

        friend bool operator!=(const const_iterator& lhs, const const_iterator& rhs) noexcept {
            return !(lhs == rhs);
        }

    private:
        friend class PooledHashMap;

        const_iterator(const PooledHashMap* map, size_type index) noexcept
            : _map(map), _index(index) {
            skip_to_occupied();
        }

        void advance() noexcept {
            ++_index;
            skip_to_occupied();
        }

        void skip_to_occupied() noexcept {
            while (_map && _index < _map->_bucketCount && _map->_entries[_index].state != Entry::Occupied) {
                ++_index;
            }
        }

        const PooledHashMap* _map = nullptr;
        size_type _index = 0;
    };

    PooledHashMap() = default;

    explicit PooledHashMap(BlockMemPool& pool) noexcept : _pool(&pool) {}

    PooledHashMap(BlockMemPool& pool, size_type bucketCount) : _pool(&pool) {
        rehash(bucketCount);
    }

    explicit PooledHashMap(size_type bucketCount) {
        rehash(bucketCount);
    }

    PooledHashMap(const PooledHashMap& other)
        : _pool(other._pool),
          _hasher(other._hasher),
          _equal(other._equal),
          _maxLoadFactor(other._maxLoadFactor) {
        rehash(other._bucketCount == 0 ? 8 : other._bucketCount);
        for (const_iterator item = other.begin(); item != other.end(); ++item) {
            insert(*item);
        }
    }

    PooledHashMap(PooledHashMap&& other) noexcept
        : _pool(other._pool),
          _storage(std::move(other._storage)),
          _entries(other._entries),
          _bucketCount(other._bucketCount),
          _size(other._size),
          _erasedCount(other._erasedCount),
          _hasher(std::move(other._hasher)),
          _equal(std::move(other._equal)),
          _maxLoadFactor(other._maxLoadFactor) {
        other._entries = nullptr;
        other._bucketCount = 0;
        other._size = 0;
        other._erasedCount = 0;
    }

    ~PooledHashMap() {
        destroy_all_entries();
    }

    PooledHashMap& operator=(const PooledHashMap& other) {
        if (this == &other) {
            return *this;
        }

        clear();
        if (_pool != other._pool) {
            _storage = {};
            _entries = nullptr;
            _bucketCount = 0;
            _size = 0;
            _erasedCount = 0;
        }
        _pool = other._pool;
        _hasher = other._hasher;
        _equal = other._equal;
        _maxLoadFactor = other._maxLoadFactor;
        rehash(other._bucketCount == 0 ? 8 : other._bucketCount);
        for (const_iterator item = other.begin(); item != other.end(); ++item) {
            insert(*item);
        }
        return *this;
    }

    PooledHashMap& operator=(PooledHashMap&& other) noexcept {
        if (this == &other) {
            return *this;
        }

        destroy_all_entries();
        _storage = std::move(other._storage);
        _pool = other._pool;
        _entries = other._entries;
        _bucketCount = other._bucketCount;
        _size = other._size;
        _erasedCount = other._erasedCount;
        _hasher = std::move(other._hasher);
        _equal = std::move(other._equal);
        _maxLoadFactor = other._maxLoadFactor;

        other._entries = nullptr;
        other._bucketCount = 0;
        other._size = 0;
        other._erasedCount = 0;
        return *this;
    }

    bool empty() const noexcept { return _size == 0; }
    size_type size() const noexcept { return _size; }
    size_type bucket_count() const noexcept { return _bucketCount; }

    float load_factor() const noexcept {
        return _bucketCount == 0 ? 0.0f : static_cast<float>(_size) / static_cast<float>(_bucketCount);
    }

    float max_load_factor() const noexcept {
        return _maxLoadFactor;
    }

    void max_load_factor(float value) noexcept {
        if (!(value >= 0.1f)) {
            _maxLoadFactor = 0.1f;
        } else if (value > 0.98f) {
            _maxLoadFactor = 0.98f;
        } else {
            _maxLoadFactor = value;
        }
    }

    iterator begin() noexcept { return iterator(this, 0); }
    iterator end() noexcept { return iterator(this, _bucketCount); }
    const_iterator begin() const noexcept { return const_iterator(this, 0); }
    const_iterator end() const noexcept { return const_iterator(this, _bucketCount); }
    const_iterator cbegin() const noexcept { return const_iterator(this, 0); }
    const_iterator cend() const noexcept { return const_iterator(this, _bucketCount); }

    mapped_type& operator[](const key_type& key) {
        std::pair<iterator, bool> result = try_emplace(key);
        iterator it = result.first;
        bool inserted = result.second;
        (void)inserted;
        return it->second;
    }

    mapped_type& operator[](key_type&& key) {
        std::pair<iterator, bool> result = try_emplace(std::move(key));
        iterator it = result.first;
        bool inserted = result.second;
        (void)inserted;
        return it->second;
    }

    mapped_type& at(const key_type& key) {
        auto it = find(key);
        if (it == end()) {
            throw std::out_of_range("PooledHashMap::at key not found");
        }
        return it->second;
    }

    const mapped_type& at(const key_type& key) const {
        auto it = find(key);
        if (it == cend()) {
            throw std::out_of_range("PooledHashMap::at key not found");
        }
        return it->second;
    }

    std::pair<iterator, bool> insert(const value_type& value) {
        return emplace(value.first, value.second);
    }

    std::pair<iterator, bool> insert(value_type&& value) {
        return emplace(value.first, std::move(value.second));
    }

    template<typename... Args>
    std::pair<iterator, bool> emplace(Args&&... args) {
        value_type value(std::forward<Args>(args)...);
        return insert_value(std::move(value));
    }

    template<typename... Args>
    std::pair<iterator, bool> try_emplace(const key_type& key, Args&&... args) {
        ensure_capacity_for_insert();
        const std::uint32_t hashValue = static_cast<std::uint32_t>(_hasher(key));
        size_type index = 0;
        Entry* slot = find_slot_for_insert(key, hashValue, index);
        if (slot->state == Entry::Occupied) {
            return {iterator(this, index), false};
        }

        const bool reusingErased = (slot->state == Entry::Erased);
        // Construct the pair directly in its Entry slot so const key_type never goes
        // through an extra temporary pair move (which would copy string keys).
        new (slot->value_ptr()) value_type(key, mapped_type(std::forward<Args>(args)...));
        slot->hash = hashValue;
        slot->state = Entry::Occupied;
        ++_size;
        if (reusingErased && _erasedCount > 0) {
            --_erasedCount;
        }
        return {iterator(this, index), true};
    }

    template<typename... Args>
    std::pair<iterator, bool> try_emplace(key_type&& key, Args&&... args) {
        ensure_capacity_for_insert();
        const std::uint32_t hashValue = static_cast<std::uint32_t>(_hasher(key));
        size_type index = 0;
        Entry* slot = find_slot_for_insert(key, hashValue, index);
        if (slot->state == Entry::Occupied) {
            return {iterator(this, index), false};
        }

        const bool reusingErased = (slot->state == Entry::Erased);
        new (slot->value_ptr()) value_type(std::move(key), mapped_type(std::forward<Args>(args)...));
        slot->hash = hashValue;
        slot->state = Entry::Occupied;
        ++_size;
        if (reusingErased && _erasedCount > 0) {
            --_erasedCount;
        }
        return {iterator(this, index), true};
    }

    iterator find(const key_type& key) noexcept {
        if (_bucketCount == 0) {
            return end();
        }

        size_type index = find_existing_index(key);
        return index == _bucketCount ? end() : iterator(this, index);
    }

    const_iterator find(const key_type& key) const noexcept {
        if (_bucketCount == 0) {
            return cend();
        }

        size_type index = find_existing_index(key);
        return index == _bucketCount ? cend() : const_iterator(this, index);
    }

    template <typename LookupKey,
              std::enable_if_t<is_transparent_lookup_v<LookupKey>, int> = 0>
    iterator find(const LookupKey& key) noexcept {
        const size_type index = find_existing_index_transparent(key);
        return index == _bucketCount ? end() : iterator(this, index);
    }

    template <typename LookupKey,
              std::enable_if_t<is_transparent_lookup_v<LookupKey>, int> = 0>
    const_iterator find(const LookupKey& key) const noexcept {
        const size_type index = find_existing_index_transparent(key);
        return index == _bucketCount ? cend() : const_iterator(this, index);
    }

    bool contains(const key_type& key) const noexcept {
        return find_existing_index(key) != _bucketCount;
    }

    template <typename LookupKey,
              std::enable_if_t<is_transparent_lookup_v<LookupKey>, int> = 0>
    bool contains(const LookupKey& key) const noexcept {
        return find_existing_index_transparent(key) != _bucketCount;
    }

    size_type erase(const key_type& key) {
        const size_type index = find_existing_index(key);
        if (index == _bucketCount) {
            return 0;
        }

        destroy_entry(_entries + index);
        _entries[index].state = Entry::Erased;
        _entries[index].hash = 0;
        --_size;
        ++_erasedCount;
        return 1;
    }

    template <typename LookupKey,
              std::enable_if_t<is_transparent_lookup_v<LookupKey>, int> = 0>
    size_type erase(const LookupKey& key) {
        const size_type index = find_existing_index_transparent(key);
        if (index == _bucketCount) {
            return 0;
        }

        destroy_entry(_entries + index);
        _entries[index].state = Entry::Erased;
        _entries[index].hash = 0;
        --_size;
        ++_erasedCount;
        return 1;
    }

    iterator erase(iterator pos) {
        if (pos == end()) {
            return end();
        }
        const size_type index = pos._index;
        destroy_entry(_entries + index);
        _entries[index].state = Entry::Erased;
        _entries[index].hash = 0;
        --_size;
        ++_erasedCount;
        return iterator(this, index + 1);
    }

    void clear() noexcept {
        destroy_all_entries();
        if (_entries != nullptr && _bucketCount > 0) {
            for (size_type i = 0; i < _bucketCount; ++i) {
                _entries[i].state = Entry::Empty;
                _entries[i].hash = 0;
            }
        }
        _size = 0;
        _erasedCount = 0;
    }

    // O(1) exchange of storage/state; used by clients that swap a map out under a lock
    // before destroying connections without holding the lock.
    void swap(PooledHashMap& other) noexcept {
        if (this == &other) return;
        using std::swap;
        swap(_pool, other._pool);
        swap(_storage, other._storage);
        swap(_entries, other._entries);
        swap(_bucketCount, other._bucketCount);
        swap(_size, other._size);
        swap(_erasedCount, other._erasedCount);
        swap(_hasher, other._hasher);
        swap(_equal, other._equal);
        swap(_maxLoadFactor, other._maxLoadFactor);
    }

    void reserve(size_type count) {
        if (count == 0) return;
        const double needed = static_cast<double>(count) / static_cast<double>(_maxLoadFactor) + 1.0;
        if (needed >= static_cast<double>(std::numeric_limits<size_type>::max())) {
            throw std::bad_alloc();
        }
        const size_type required = static_cast<size_type>(needed);
        if (required > _bucketCount) {
            rehash(required);
        }
    }

    void rehash(size_type count) {
        size_type minBuckets = std::max<size_type>(count, 8);
        if (_size > 0) {
            const double needed = static_cast<double>(_size) / static_cast<double>(_maxLoadFactor);
            if (needed >= static_cast<double>(std::numeric_limits<size_type>::max())) {
                throw std::bad_alloc();
            }
            const size_type floorNeeded = static_cast<size_type>(needed);
            const size_type minForSize = floorNeeded + (needed > static_cast<double>(floorNeeded) ? 1 : 0);
            minBuckets = std::max(minBuckets, minForSize);
        }
        if (minBuckets > (std::numeric_limits<size_type>::max() >> 1) + 1) {
            throw std::bad_alloc();
        }
        const size_type newBucketCount = normalize_bucket_count(minBuckets);
        if (newBucketCount == 0 || newBucketCount > std::numeric_limits<size_type>::max() / sizeof(Entry)) {
            throw std::bad_alloc();
        }

        // 先在临时表中完成全部迁移，成功后再交换，确保异常时原表完好无损。
        PooledHashMap tmp(storagePool());
        tmp._maxLoadFactor = _maxLoadFactor;
        tmp._hasher = _hasher;
        tmp._equal = _equal;
        tmp._storage = tmp.storagePool().allocateAligned(sizeof(Entry) * newBucketCount, alignof(Entry), true);
        tmp._entries = reinterpret_cast<Entry*>(tmp._storage.bytes());
        tmp._bucketCount = newBucketCount;
        tmp._size = 0;
        tmp._erasedCount = 0;

        if (_entries != nullptr && _size > 0) {
            if constexpr (std::is_nothrow_move_constructible_v<value_type>) {
                // 快速路径：pair<const Key, T> 可无异常移动构造。
                for (size_type i = 0; i < _bucketCount; ++i) {
                    if (_entries[i].state != Entry::Occupied) {
                        continue;
                    }
                    tmp.insert_rehashed_value(std::move(*_entries[i].value_ptr()), _entries[i].hash);
                }
            } else if constexpr (std::is_copy_constructible_v<value_type>) {
                // 强异常保证：完整拷贝到临时表，失败时原表完全不受影响。
                for (size_type i = 0; i < _bucketCount; ++i) {
                    if (_entries[i].state != Entry::Occupied) {
                        continue;
                    }
                    tmp.insert_rehashed_value_copy(*_entries[i].value_ptr(), _entries[i].hash);
                }
            } else if constexpr (std::is_copy_constructible_v<key_type> &&
                                 std::is_nothrow_move_constructible_v<key_type> &&
                                 std::is_nothrow_move_constructible_v<mapped_type>) {
                // 分阶段迁移（针对 unique_ptr 等仅移动且移动不抛异常的值）：
                // 阶段一：仅拷贝可能抛异常的 Key 并预留目标槽位，不触碰原表中的 mapped_type；
                // 阶段二：全部 Key 拷贝成功后，以 noexcept 移动构造完成提交。
                if (_size > std::numeric_limits<size_type>::max() / sizeof(key_type) ||
                    _size > std::numeric_limits<size_type>::max() / sizeof(size_type)) {
                    throw std::bad_alloc();
                }
                BlockMemPool::ByteBlock keysBlock = storagePool().allocateAligned(sizeof(key_type) * _size, alignof(key_type));
                BlockMemPool::ByteBlock oldIdxBlock = storagePool().allocate(sizeof(size_type) * _size);
                BlockMemPool::ByteBlock dstIdxBlock = storagePool().allocate(sizeof(size_type) * _size);
                key_type* newKeys = reinterpret_cast<key_type*>(keysBlock.bytes());
                size_type* oldIndices = reinterpret_cast<size_type*>(oldIdxBlock.bytes());
                size_type* dstIndices = reinterpret_cast<size_type*>(dstIdxBlock.bytes());

                size_type copied = 0;
                try {
                    for (size_type i = 0; i < _bucketCount; ++i) {
                        if (_entries[i].state != Entry::Occupied) {
                            continue;
                        }
                        const std::uint32_t hashValue = _entries[i].hash;
                        size_type dstIdx = hashValue & (newBucketCount - 1);
                        while (tmp._entries[dstIdx].state != Entry::Empty) {
                            dstIdx = (dstIdx + 1) & (newBucketCount - 1);
                        }
                        new (newKeys + copied) key_type(_entries[i].value_ptr()->first);
                        tmp._entries[dstIdx].state = Entry::Occupied;
                        oldIndices[copied] = i;
                        dstIndices[copied] = dstIdx;
                        ++copied;
                    }
                } catch (...) {
                    for (size_type j = 0; j < copied; ++j) {
                        newKeys[j].~key_type();
                    }
                    // tmp 中预留的槽位尚未构造 value_type，禁止析构器对其调用 ~value_type()。
                    tmp._entries = nullptr;
                    tmp._bucketCount = 0;
                    tmp._size = 0;
                    throw;
                }

                // 阶段二：全部 Key 均已复制完成，Key 和 mapped_type 均为 nothrow move，此处不会抛异常。
                for (size_type k = 0; k < copied; ++k) {
                    Entry* src = _entries + oldIndices[k];
                    Entry* dst = tmp._entries + dstIndices[k];
                    new (dst->value_ptr()) value_type(std::move(newKeys[k]), std::move(src->value_ptr()->second));
                    dst->hash = src->hash;
                    dst->state = Entry::Occupied;
                    ++tmp._size;
                }
                if constexpr (!std::is_trivially_destructible_v<key_type>) {
                    for (size_type k = 0; k < copied; ++k) {
                        newKeys[k].~key_type();
                    }
                }
            } else {
                // 基本异常保证回退：值仅支持移动且键或值的移动可能抛异常时，无法无损回滚。
                for (size_type i = 0; i < _bucketCount; ++i) {
                    if (_entries[i].state != Entry::Occupied) {
                        continue;
                    }
                    tmp.insert_rehashed_value(std::move(*_entries[i].value_ptr()), _entries[i].hash);
                }
            }
        }

        std::swap(_storage, tmp._storage);
        std::swap(_entries, tmp._entries);
        std::swap(_bucketCount, tmp._bucketCount);
        std::swap(_size, tmp._size);
        std::swap(_erasedCount, tmp._erasedCount);
    }

private:
    BlockMemPool& storagePool() const {
        if (_pool) return *_pool;
        return BlockMemPool::global();
    }

    static size_type normalize_bucket_count(size_type value) noexcept {
        return foudations::round_up_power_of_two(value);
    }

    void ensure_capacity_for_insert() {
        if (_bucketCount == 0) {
            rehash(8);
            return;
        }

        if (static_cast<float>(_size + _erasedCount + 1) / static_cast<float>(_bucketCount) > _maxLoadFactor) {
            const bool liveLoadRequiresGrowth =
                static_cast<float>(_size + 1) / static_cast<float>(_bucketCount) > _maxLoadFactor;
            rehash(liveLoadRequiresGrowth ? _bucketCount * 2 : _bucketCount);
        }
    }

    std::pair<iterator, bool> insert_value(value_type&& value) {
        ensure_capacity_for_insert();
        const std::uint32_t hashValue = static_cast<std::uint32_t>(_hasher(value.first));
        size_type index = 0;
        Entry* slot = find_slot_for_insert(value.first, hashValue, index);
        if (slot->state == Entry::Occupied) {
            return {iterator(this, index), false};
        }

        const bool reusingErased = (slot->state == Entry::Erased);
        construct_entry(slot, hashValue, std::move(value));
        ++_size;
        if (reusingErased && _erasedCount > 0) {
            --_erasedCount;
        }
        return {iterator(this, index), true};
    }

    void insert_rehashed_value(value_type&& value, std::uint32_t hashValue) {
        size_type index = 0;
        Entry* slot = find_slot_for_insert(value.first, hashValue, index);
        construct_entry(slot, hashValue, std::move(value));
        ++_size;
    }

    void insert_rehashed_value_copy(const value_type& value, std::uint32_t hashValue) {
        size_type index = 0;
        Entry* slot = find_slot_for_insert(value.first, hashValue, index);
        new (slot->value_ptr()) value_type(value);
        slot->hash = hashValue;
        slot->state = Entry::Occupied;
        ++_size;
    }

    void construct_entry(Entry* entry, std::uint32_t hashValue, value_type&& value) {
        new (entry->value_ptr()) value_type(std::move(value));
        entry->hash = hashValue;
        entry->state = Entry::Occupied;
    }

    void destroy_entry(Entry* entry) noexcept {
        if (entry->state == Entry::Occupied) {
            entry->value_ptr()->~value_type();
        }
    }

    void destroy_all_entries() noexcept {
        if (_entries == nullptr) {
            return;
        }
        for (size_type i = 0; i < _bucketCount; ++i) {
            destroy_entry(_entries + i);
        }
    }

    size_type find_existing_index(const key_type& key) const noexcept {
        if (_bucketCount == 0) {
            return 0;
        }

        const std::uint32_t hashValue = static_cast<std::uint32_t>(_hasher(key));
        size_type index = hashValue & (_bucketCount - 1);

        for (size_type probe = 0; probe < _bucketCount; ++probe) {
            const Entry& entry = _entries[index];
            if (entry.state == Entry::Empty) {
                return _bucketCount;
            }
            if (entry.state == Entry::Occupied && entry.hash == hashValue && _equal(entry.value_ptr()->first, key)) {
                return index;
            }
            index = (index + 1) & (_bucketCount - 1);
        }

        return _bucketCount;
    }

    // Heterogeneous lookup uses the same stored entry hash/probe path, but hashes and
    // compares the caller's view key directly (no temporary key_type construction).
    // 透明查找：直接对调用方传入的视图键做哈希/比较，避免构造临时 key_type（如 std::string）。
    template <typename LookupKey>
    size_type find_existing_index_transparent(const LookupKey& key) const noexcept {
        if (_bucketCount == 0) {
            return 0;
        }

        const std::uint32_t hashValue = static_cast<std::uint32_t>(_hasher(key));
        size_type index = hashValue & (_bucketCount - 1);

        for (size_type probe = 0; probe < _bucketCount; ++probe) {
            const Entry& entry = _entries[index];
            if (entry.state == Entry::Empty) {
                return _bucketCount;
            }
            if (entry.state == Entry::Occupied && entry.hash == hashValue &&
                _equal(entry.value_ptr()->first, key)) {
                return index;
            }
            index = (index + 1) & (_bucketCount - 1);
        }

        return _bucketCount;
    }

    Entry* find_slot_for_insert(const key_type& key, std::uint32_t hashValue, size_type& foundIndex) noexcept {
        size_type index = hashValue & (_bucketCount - 1);
        Entry* firstErased = nullptr;
        size_type firstErasedIndex = _bucketCount;

        for (size_type probe = 0; probe < _bucketCount; ++probe) {
            Entry* entry = _entries + index;
            if (entry->state == Entry::Empty) {
                if (firstErased != nullptr) {
                    foundIndex = firstErasedIndex;
                    return firstErased;
                }
                foundIndex = index;
                return entry;
            }
            if (entry->state == Entry::Erased) {
                if (firstErased == nullptr) {
                    firstErased = entry;
                    firstErasedIndex = index;
                }
            } else if (entry->hash == hashValue && _equal(entry->value_ptr()->first, key)) {
                foundIndex = index;
                return entry;
            }
            index = (index + 1) & (_bucketCount - 1);
        }

        foundIndex = firstErasedIndex;
        return firstErased;
    }

    BlockMemPool* _pool = nullptr;
    BlockMemPool::ByteBlock _storage;
    Entry* _entries = nullptr;
    size_type _bucketCount = 0;
    size_type _size = 0;
    size_type _erasedCount = 0;
    Hash _hasher{};
    KeyEqual _equal{};
    float _maxLoadFactor = 0.75f;
};
