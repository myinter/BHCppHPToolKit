// SPDX-License-Identifier: MIT
#pragma once

#include "SegmentedObjectPool.hpp"

namespace bh_pool_detail {

template <class T>
class SharedAllocator {
public:
    using value_type = T;
    using is_always_equal = std::true_type;

    SharedAllocator() noexcept = default;
    template <class U>
    SharedAllocator(const SharedAllocator<U>&) noexcept {}

    T* allocate(std::size_t count) {
        if (count == 1) return pool().atomic_allocate_storage();
        return std::allocator<T>{}.allocate(count);
    }

    void deallocate(T* ptr, std::size_t count) noexcept {
        if (count == 1) pool().atomic_deallocate_storage(ptr);
        else std::allocator<T>{}.deallocate(ptr, count);
    }

    template <class U>
    bool operator==(const SharedAllocator<U>&) const noexcept { return true; }

private:
    static SegmentedObjectPool<T>& pool() {
        // A weak pointer can keep a slot alive through static destruction.
        // Keep the per-control-block-type pool valid until the process exits.
        static auto* const storage = new SegmentedObjectPool<T>();
        return *storage;
    }
};

}  // namespace bh_pool_detail

// Keep the standard ownership API and pool the combined object/control block.
template <class T, class... Args>
std::shared_ptr<T> make_segmented_shared(Args&&... args) {
    return std::allocate_shared<T>(bh_pool_detail::SharedAllocator<std::remove_cv_t<T>>{},
                                   std::forward<Args>(args)...);
}

namespace bh_pool_detail {

template <class T>
struct SlotDeleter {
    void operator()(T* object) const noexcept {
        std::destroy_at(object);
        SharedAllocator<T>{}.deallocate(object, 1);
    }
};

}  // namespace bh_pool_detail

template <class T>
using SegmentedUniquePtr = std::unique_ptr<T, bh_pool_detail::SlotDeleter<T>>;

template <class T, class... Args>
SegmentedUniquePtr<T> make_segmented_unique(Args&&... args) {
    bh_pool_detail::SharedAllocator<T> allocator;
    auto* slot = allocator.allocate(1);
    try {
        return SegmentedUniquePtr<T>(std::construct_at(slot, std::forward<Args>(args)...));
    } catch (...) {
        allocator.deallocate(slot, 1);
        throw;
    }
}
