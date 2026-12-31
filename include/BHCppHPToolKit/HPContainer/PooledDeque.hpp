// SPDX-License-Identifier: MIT
#pragma once
#include "PooledVector.hpp"
#include <algorithm>
#include <utility>

// FIFO with amortized compaction. Use a synchronized pool when ownership
// can move between threads.
template<class T>
class PooledDeque {
    PooledVector<T> data_{BlockMemPool::global()};
    std::size_t head_ = 0;
public:
    bool empty() const noexcept { return head_ == data_.size(); }
    std::size_t size() const noexcept { return data_.size() - head_; }
    auto begin() noexcept { return data_.begin() + head_; }
    auto end() noexcept { return data_.end(); }
    auto begin() const noexcept { return data_.begin() + head_; }
    auto end() const noexcept { return data_.end(); }
    T& front() noexcept { return data_[head_]; }
    const T& front() const noexcept { return data_[head_]; }
    void clear() noexcept { data_.clear(); head_ = 0; }
    template<class U> void push_back(U&& value) { data_.push_back(std::forward<U>(value)); }
    void push_back(T value) { data_.push_back(std::move(value)); }
    void pop_front() {
        // Release resources immediately, even while the slot remains allocated.
        T empty;
        data_[head_++] = std::move(empty);
        if (head_ == data_.size()) clear();
        else if (head_ >= 64 && head_ >= size()) {
            auto n = size();
            for (std::size_t i = 0; i < n; ++i) data_[i] = std::move(data_[head_ + i]);
            while (data_.size() > n) data_.pop_back();
            head_ = 0;
        }
    }
    auto erase(typename PooledVector<T>::const_iterator it) { return data_.erase(it); }
    template<class U> std::size_t eraseValue(const U& value) {
        std::size_t count = 0;
        for (auto it = begin(); it != end();) {
            if (*it == value) { it = erase(it); ++count; }
            else ++it;
        }
        return count;
    }
    void swap(PooledDeque& other) noexcept {
        using std::swap;
        swap(data_, other.data_);
        swap(head_, other.head_);
    }
};
