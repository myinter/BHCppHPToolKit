// SPDX-License-Identifier: MIT
// Copyright (c) 2025 Bighiung
//
// ThreadScratch<T>：每线程独享、跨调用复用的临时工作区。
// - acquire() 返回 RAII Lease：主槽位空闲时使用主槽位，同线程嵌套调用使用第二槽位，
//   更深嵌套回退到临时堆对象，避免同一线程内的缓冲区互相覆盖。
// - Lease 只能在同一同步调用栈内持有，禁止跨协程挂起点（co_await）保存。
// - Release 时若 T 提供 trim() 则调用，用于把异常扩大的缓冲区归还内存池；
//   T 需提供 clear()（获得租约时调用，逻辑清空但保留容量）。

#pragma once

#include "SegmentedShared.hpp"
#include <array>
#include <thread>
#include <exception>
#include <cstddef>
#include <memory>
#include <type_traits>
#include <utility>

namespace bhcpp_scratch_detail {

template <typename...>
using VoidT = void;

template <typename T, typename = void>
struct HasTrim : std::false_type {};

template <typename T>
struct HasTrim<T, VoidT<decltype(std::declval<T &>().trim())>> : std::true_type {};

}  // namespace bhcpp_scratch_detail

template <typename T>
class ThreadScratch {
public:
    class Lease {
    public:
        Lease() noexcept = default;
        Lease(Lease &&other) noexcept
            : ptr_(other.take()),
              slot_(other.slot_),
              heap_(other.heap_) {}
        Lease &operator=(Lease &&other) noexcept {
            if (this != &other) {
                release();
                ptr_ = other.take();
                owner_ = std::this_thread::get_id();
                slot_ = other.slot_;
                heap_ = other.heap_;
            }
            return *this;
        }
        Lease(const Lease &) = delete;
        Lease &operator=(const Lease &) = delete;
        ~Lease() { release(); }

        T &get() const noexcept { check(); return *ptr_; }
        T *operator->() const noexcept { check(); return ptr_; }
        T &operator*() const noexcept { check(); return *ptr_; }
        explicit operator bool() const noexcept { return ptr_ != nullptr; }

    private:
        friend class ThreadScratch;
        Lease(T *ptr, std::size_t slot, bool heap) noexcept
            : ptr_(ptr), slot_(slot), heap_(heap) {}

        // A foreign thread must never trim or return a thread-local slot.
        void check() const noexcept {
            if (ptr_ && owner_ != std::this_thread::get_id()) std::terminate();
        }
        T* take() noexcept {
            check();
            return std::exchange(ptr_, nullptr);
        }
        std::thread::id owner_ = std::this_thread::get_id();

        void release() noexcept {
            check();
            if (ptr_) {
                ThreadScratch::release(ptr_, slot_, heap_);
                ptr_ = nullptr;
            }
        }

        T *ptr_ = nullptr;
        std::size_t slot_ = 0;
        bool heap_ = false;
    };

    static Lease acquire() {
        auto &s = state();
        for (std::size_t i = 0; i < s.inUse.size(); ++i) {
            if (!s.inUse[i]) {
                if (!s.slots[i]) {
                    s.slots[i] = make_segmented_unique_local<T>();
                }
                s.inUse[i] = true;
                try {
                    s.slots[i]->clear();
                } catch (...) {
                    s.inUse[i] = false;
                    throw;
                }
                return Lease(s.slots[i].get(), i, false);
            }
        }
        auto tmp = make_segmented_unique_local<T>();
        tmp->clear();
        return Lease(tmp.release(), 0, true);
    }

private:
    struct State {
        std::array<SegmentedLocalUniquePtr<T>, 2> slots;
        std::array<bool, 2> inUse{false, false};

        State() {
            // 在主槽位构造前完成 T 依赖的 thread_local 资源初始化，
            // 保证线程退出时 State（及槽位析构）先于这些资源销毁。
            slots[0] = make_segmented_unique_local<T>();

        }
    };

    static State &state() {
        thread_local State s;
        return s;
    }

    static void release(T *ptr, std::size_t slot, bool heap) noexcept {
        if constexpr (bhcpp_scratch_detail::HasTrim<T>::value) {
            static_assert(noexcept(ptr->trim()), "scratch trim must be noexcept");
            ptr->trim();
        }
        if (heap) {
            SegmentedLocalUniquePtr<T> temporary(ptr);
        } else if (slot < state().inUse.size()) {
            state().inUse[slot] = false;
        }
    }
};
