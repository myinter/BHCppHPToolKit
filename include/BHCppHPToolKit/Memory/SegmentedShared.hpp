// SPDX-License-Identifier: MIT
#pragma once

#include "SegmentedObjectPool.hpp"

namespace bh_pool_detail {

template <class T, SegmentedObjectPoolScope Scope = SegmentedObjectPoolScope::Global>
class SharedAllocator {
public:
    using value_type = T;
    using is_always_equal = std::true_type;

    template <class U>
    struct rebind {
        using other = SharedAllocator<U, Scope>;
    };

    SharedAllocator() noexcept = default;
    template <class U>
    SharedAllocator(const SharedAllocator<U, Scope>&) noexcept {}

    T* allocate(std::size_t count) {
        if (count == 1) {
            if constexpr (Scope == SegmentedObjectPoolScope::ThreadLocal) {
                return SegmentedObjectPool<T>::thread_local_instance().allocate_storage();
            } else {
                return SegmentedObjectPool<T>::instance().atomic_allocate_storage();
            }
        }
        return std::allocator<T>{}.allocate(count);
    }

    void deallocate(T* ptr, std::size_t count) noexcept {
        if (count == 1) {
            if constexpr (Scope == SegmentedObjectPoolScope::ThreadLocal) {
                SegmentedObjectPool<T>::thread_local_instance().deallocate_storage(ptr);
            } else {
                SegmentedObjectPool<T>::instance().atomic_deallocate_storage(ptr);
            }
        } else {
            std::allocator<T>{}.deallocate(ptr, count);
        }
    }

    template <class U>
    bool operator==(const SharedAllocator<U, Scope>&) const noexcept { return true; }
};

}  // namespace bh_pool_detail

// Keep the standard ownership API and pool the combined object/control block.
template <class T, class... Args>
std::shared_ptr<T> make_segmented_shared(Args&&... args) {
    return std::allocate_shared<T>(bh_pool_detail::SharedAllocator<std::remove_cv_t<T>, SegmentedObjectPoolScope::Global>{},
                                   std::forward<Args>(args)...);
}

template <class T, class... Args>
std::shared_ptr<T> make_segmented_shared_local(Args&&... args) {
    return std::allocate_shared<T>(bh_pool_detail::SharedAllocator<std::remove_cv_t<T>, SegmentedObjectPoolScope::ThreadLocal>{},
                                   std::forward<Args>(args)...);
}

namespace bh_pool_detail {

template <class T, SegmentedObjectPoolScope Scope = SegmentedObjectPoolScope::Global>
struct SlotDeleter {
    void operator()(T* object) const noexcept {
        std::destroy_at(object);
        SharedAllocator<T, Scope>{}.deallocate(object, 1);
    }
};

}  // namespace bh_pool_detail

template <class T>
using SegmentedUniquePtr = std::unique_ptr<T, bh_pool_detail::SlotDeleter<T, SegmentedObjectPoolScope::Global>>;

template <class T>
using SegmentedLocalUniquePtr = std::unique_ptr<T, bh_pool_detail::SlotDeleter<T, SegmentedObjectPoolScope::ThreadLocal>>;

template <class T, class... Args>
SegmentedUniquePtr<T> make_segmented_unique(Args&&... args) {
    bh_pool_detail::SharedAllocator<T, SegmentedObjectPoolScope::Global> allocator;
    auto* slot = allocator.allocate(1);
    try {
        return SegmentedUniquePtr<T>(std::construct_at(slot, std::forward<Args>(args)...));
    } catch (...) {
        allocator.deallocate(slot, 1);
        throw;
    }
}

template <class T, class... Args>
SegmentedLocalUniquePtr<T> make_segmented_unique_local(Args&&... args) {
    bh_pool_detail::SharedAllocator<T, SegmentedObjectPoolScope::ThreadLocal> allocator;
    auto* slot = allocator.allocate(1);
    try {
        return SegmentedLocalUniquePtr<T>(std::construct_at(slot, std::forward<Args>(args)...));
    } catch (...) {
        allocator.deallocate(slot, 1);
        throw;
    }
}

// 池化裸指针对象：生命周期严格绑定到单一持有者，由持有者在析构/重置时显式归还池，
// 省去智能指针的 deleter 封装与共享计数开销（适合缓存、暂存状态等内部小对象）。
template <class T, class... Args>
T* make_segmented_raw(Args&&... args) {
    bh_pool_detail::SharedAllocator<T, SegmentedObjectPoolScope::Global> allocator;
    auto* slot = allocator.allocate(1);
    try {
        return std::construct_at(slot, std::forward<Args>(args)...);
    } catch (...) {
        allocator.deallocate(slot, 1);
        throw;
    }
}

template <class T>
void destroy_segmented_raw(T* object) noexcept {
    if (!object) return;
    std::destroy_at(object);
    bh_pool_detail::SharedAllocator<T, SegmentedObjectPoolScope::Global>{}.deallocate(object, 1);
}

template <class T>
void reset_segmented_raw(T*& object) noexcept {
    if (!object) return;
    T* old = object;
    object = nullptr;
    destroy_segmented_raw(old);
}

// 线程本地池版本：对象始终在同一线程分配与归还时使用，免去全局池分片/锁与 owner 前缀开销。
template <class T, class... Args>
T* make_segmented_raw_local(Args&&... args) {
    bh_pool_detail::SharedAllocator<T, SegmentedObjectPoolScope::ThreadLocal> allocator;
    auto* slot = allocator.allocate(1);
    try {
        return std::construct_at(slot, std::forward<Args>(args)...);
    } catch (...) {
        allocator.deallocate(slot, 1);
        throw;
    }
}

template <class T>
void destroy_segmented_raw_local(T* object) noexcept {
    if (!object) return;
    std::destroy_at(object);
    bh_pool_detail::SharedAllocator<T, SegmentedObjectPoolScope::ThreadLocal>{}.deallocate(object, 1);
}

template <class T>
void reset_segmented_raw_local(T*& object) noexcept {
    if (!object) return;
    T* old = object;
    object = nullptr;
    destroy_segmented_raw_local(old);
}
