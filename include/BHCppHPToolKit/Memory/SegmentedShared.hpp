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
                return SegmentedObjectPool<T>::atomic_allocate_storage_global();
            }
        }
        return std::allocator<T>{}.allocate(count);
    }

    void deallocate(T* ptr, std::size_t count) noexcept {
        if (count == 1) {
            if constexpr (Scope == SegmentedObjectPoolScope::ThreadLocal) {
                SegmentedObjectPool<T>::thread_local_instance().deallocate_storage(ptr);
            } else {
                SegmentedObjectPool<T>::atomic_deallocate_storage_global(ptr);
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

// =========================================================================
// 批量智能指针分配 API / Batch Smart-Pointer Allocation APIs
// - unique: 单次批量申请原始槽位，异常安全回滚，零控制块开销。
//           Allocates raw slots in one batch with exception-safe rollback and zero control-block overhead.
// - shared: 通过 std::allocate_shared + SharedAllocator<T, Scope> 将对象与引用控制块合并在同一池槽位中分配。
//           Allocates object and reference control block together in one pooled slot via std::allocate_shared.
// - maximizeFragmentReuse (默认 true / default true): 优先排空 localFree 复用碎片槽位，避免创建新段。
//           When true, drains localFree first to reuse fragmented slots before bumping or mapping new segments.
// =========================================================================

// 批量创建全局池 unique 指针（裸数组输出）
// Batch-create global-pool SegmentedUniquePtr objects into a raw array.
// 按 64 槽栈分块批量申请，避免任何临时堆分配 / Chunks in 64-slot stack buffers (zero temp heap alloc).
template <class T, class... Args>
void makeUniqueBatch(SegmentedUniquePtr<T>* out, std::size_t count,
                     bool maximizeFragmentReuse = true,
                     const Args&... args) {
    if (!out || count == 0) return;
    static constexpr std::size_t kChunk = 64;
    T* chunk[kChunk];
    std::size_t done = 0;
    try {
        while (done < count) {
            const std::size_t n = std::min(count - done, kChunk);
            const std::size_t got =
                SegmentedObjectPool<T>::atomicAllocSlotsBatchGlobal(
                    chunk, n, maximizeFragmentReuse);
            std::size_t c = 0;
            try {
                for (; c < got; ++c) {
                    out[done + c].reset(std::construct_at(chunk[c], args...));
                }
            } catch (...) {
                if (got > c) {
                    SegmentedObjectPool<T>::atomicFreeSlotsBatchGlobal(chunk + c, got - c);
                }
                done += c;
                throw;
            }
            done += got;
            if (got < n) break;
        }
    } catch (...) {
        for (std::size_t i = 0; i < done; ++i) out[i].reset();
        throw;
    }
}

// 批量创建全局池 unique 指针（std::array 输出）
// Batch-create global-pool SegmentedUniquePtr objects into a std::array.
template <class T, std::size_t N, class... Args>
void makeUniqueBatch(std::array<SegmentedUniquePtr<T>, N>& out,
                     bool maximizeFragmentReuse = true,
                     const Args&... args) {
    makeUniqueBatch<T>(out.data(), N, maximizeFragmentReuse, args...);
}

// 批量创建全局池 unique 指针（PooledVector 输出）
// Batch-create global-pool SegmentedUniquePtr objects into a PooledVector.
// 使用 clear()+reserve() 避免 resize() 的冗余默认初始化 / Uses clear()+reserve() to skip redundant default-init.
template <class T, class... Args>
void makeUniqueBatch(PooledVector<SegmentedUniquePtr<T>>& out, std::size_t count,
                     bool maximizeFragmentReuse = true,
                     const Args&... args) {
    out.clear();
    if (count == 0) return;
    out.reserve(count);
    static constexpr std::size_t kChunk = 64;
    T* chunk[kChunk];
    std::size_t done = 0;
    try {
        while (done < count) {
            const std::size_t n = std::min(count - done, kChunk);
            const std::size_t got =
                SegmentedObjectPool<T>::atomicAllocSlotsBatchGlobal(
                    chunk, n, maximizeFragmentReuse);
            std::size_t c = 0;
            try {
                for (; c < got; ++c) {
                    out.emplace_back(std::construct_at(chunk[c], args...));
                }
            } catch (...) {
                if (got > c) {
                    SegmentedObjectPool<T>::atomicFreeSlotsBatchGlobal(chunk + c, got - c);
                }
                throw;
            }
            done += got;
            if (got < n) break;
        }
    } catch (...) {
        out.clear();
        throw;
    }
}

// 批量创建线程本地池 unique 指针（裸数组输出）
// Batch-create thread-local-pool SegmentedLocalUniquePtr objects into a raw array.
template <class T, class... Args>
void makeUniqueLocalBatch(SegmentedLocalUniquePtr<T>* out, std::size_t count,
                          bool maximizeFragmentReuse = true,
                          const Args&... args) {
    if (!out || count == 0) return;
    static constexpr std::size_t kChunk = 64;
    T* chunk[kChunk];
    auto& localPool = SegmentedObjectPool<T>::thread_local_instance();
    std::size_t done = 0;
    try {
        while (done < count) {
            const std::size_t n = std::min(count - done, kChunk);
            const std::size_t got =
                localPool.allocSlotsBatch(chunk, n, maximizeFragmentReuse);
            std::size_t c = 0;
            try {
                for (; c < got; ++c) {
                    out[done + c].reset(std::construct_at(chunk[c], args...));
                }
            } catch (...) {
                if (got > c) {
                    localPool.deallocSlotsBatch(chunk + c, got - c);
                }
                done += c;
                throw;
            }
            done += got;
            if (got < n) break;
        }
    } catch (...) {
        for (std::size_t i = 0; i < done; ++i) out[i].reset();
        throw;
    }
}

template <class T, std::size_t N, class... Args>
void makeUniqueLocalBatch(std::array<SegmentedLocalUniquePtr<T>, N>& out,
                          bool maximizeFragmentReuse = true,
                          const Args&... args) {
    makeUniqueLocalBatch<T>(out.data(), N, maximizeFragmentReuse, args...);
}

template <class T, class... Args>
void makeUniqueLocalBatch(PooledVector<SegmentedLocalUniquePtr<T>>& out, std::size_t count,
                          bool maximizeFragmentReuse = true,
                          const Args&... args) {
    out.clear();
    if (count == 0) return;
    out.reserve(count);
    static constexpr std::size_t kChunk = 64;
    T* chunk[kChunk];
    auto& localPool = SegmentedObjectPool<T>::thread_local_instance();
    std::size_t done = 0;
    try {
        while (done < count) {
            const std::size_t n = std::min(count - done, kChunk);
            const std::size_t got =
                localPool.allocSlotsBatch(chunk, n, maximizeFragmentReuse);
            std::size_t c = 0;
            try {
                for (; c < got; ++c) {
                    out.emplace_back(std::construct_at(chunk[c], args...));
                }
            } catch (...) {
                if (got > c) {
                    localPool.deallocSlotsBatch(chunk + c, got - c);
                }
                throw;
            }
            done += got;
            if (got < n) break;
        }
    } catch (...) {
        out.clear();
        throw;
    }
}

namespace bh_pool_detail {

// 仅用于 makeSharedBatch 的线程局部批量槽位缓冲（对单次 make_segmented_shared 零开销）。
// Thread-local chunked slot buffer used exclusively by makeSharedBatch (zero overhead for single-op calls).
struct SharedBatchState {
    static constexpr std::size_t kChunk = 64;
    void* slots[kChunk]{};
    std::size_t index = 0;
    std::size_t count = 0;
    std::size_t remaining = 0;
    bool maximizeFragmentReuse = true;
    void (*releaseLeftover)(void**, std::size_t) noexcept = nullptr;

    ~SharedBatchState() {
        if (releaseLeftover && index < count) {
            releaseLeftover(slots + index, count - index);
        }
    }
};

inline thread_local SharedBatchState* activeSharedBatch = nullptr;

template <class T, SegmentedObjectPoolScope Scope = SegmentedObjectPoolScope::Global>
class BatchSharedAllocator {
public:
    using value_type = T;
    using is_always_equal = std::true_type;

    template <class U>
    struct rebind {
        using other = BatchSharedAllocator<U, Scope>;
    };

    BatchSharedAllocator() noexcept = default;
    template <class U>
    BatchSharedAllocator(const BatchSharedAllocator<U, Scope>&) noexcept {}

    T* allocate(std::size_t count) {
        if (count == 1) {
            auto* state = activeSharedBatch;
            if (state) {
                if (state->index < state->count) {
                    return static_cast<T*>(state->slots[state->index++]);
                }
                if (state->remaining > 0) {
                    const std::size_t want =
                        std::min(state->remaining, SharedBatchState::kChunk);
                    std::size_t got = 0;
                    if constexpr (Scope == SegmentedObjectPoolScope::ThreadLocal) {
                        auto& localPool = SegmentedObjectPool<T>::thread_local_instance();
                        got = localPool.allocSlotsBatch(
                            reinterpret_cast<T**>(state->slots),
                            want,
                            state->maximizeFragmentReuse);
                        state->releaseLeftover = +[](void** p, std::size_t n) noexcept {
                            SegmentedObjectPool<T>::thread_local_instance().deallocSlotsBatch(
                                reinterpret_cast<T* const*>(p), n);
                        };
                    } else {
                        got = SegmentedObjectPool<T>::atomicAllocSlotsBatchGlobal(
                            reinterpret_cast<T**>(state->slots),
                            want,
                            state->maximizeFragmentReuse);
                        state->releaseLeftover = +[](void** p, std::size_t n) noexcept {
                            SegmentedObjectPool<T>::atomicFreeSlotsBatchGlobal(
                                reinterpret_cast<T* const*>(p), n);
                        };
                    }
                    state->index = 0;
                    state->count = got;
                    state->remaining = state->remaining >= got ? state->remaining - got : 0;
                    if (state->index < state->count) {
                        return static_cast<T*>(state->slots[state->index++]);
                    }
                }
            }
            if constexpr (Scope == SegmentedObjectPoolScope::ThreadLocal) {
                return SegmentedObjectPool<T>::thread_local_instance().allocate_storage();
            } else {
                return SegmentedObjectPool<T>::atomic_allocate_storage_global();
            }
        }
        return std::allocator<T>{}.allocate(count);
    }

    void deallocate(T* ptr, std::size_t count) noexcept {
        if (count == 1) {
            if constexpr (Scope == SegmentedObjectPoolScope::ThreadLocal) {
                SegmentedObjectPool<T>::thread_local_instance().deallocate_storage(ptr);
            } else {
                SegmentedObjectPool<T>::atomic_deallocate_storage_global(ptr);
            }
        } else {
            std::allocator<T>{}.deallocate(ptr, count);
        }
    }

    template <class U>
    bool operator==(const BatchSharedAllocator<U, Scope>&) const noexcept { return true; }
};

}  // namespace bh_pool_detail

template <class T, SegmentedObjectPoolScope Scope = SegmentedObjectPoolScope::Global, class... Args>
void makeSharedBatchImpl(std::shared_ptr<T>* out, std::size_t count,
                         bool maximizeFragmentReuse,
                         const Args&... args) {
    if (!out || count == 0) return;
    bh_pool_detail::SharedBatchState state;
    state.remaining = count;
    state.maximizeFragmentReuse = maximizeFragmentReuse;
    auto* prev = bh_pool_detail::activeSharedBatch;
    bh_pool_detail::activeSharedBatch = &state;
    using Alloc = bh_pool_detail::BatchSharedAllocator<std::remove_cv_t<T>, Scope>;
    Alloc allocator;
    std::size_t constructed = 0;
    try {
        for (; constructed < count; ++constructed) {
            out[constructed] = std::allocate_shared<T>(allocator, args...);
        }
        bh_pool_detail::activeSharedBatch = prev;
    } catch (...) {
        bh_pool_detail::activeSharedBatch = prev;
        for (std::size_t i = 0; i < constructed; ++i) out[i].reset();
        throw;
    }
}

template <class T, class... Args>
void makeSharedBatch(std::shared_ptr<T>* out, std::size_t count,
                     bool maximizeFragmentReuse = true,
                     const Args&... args) {
    makeSharedBatchImpl<T, SegmentedObjectPoolScope::Global>(
        out, count, maximizeFragmentReuse, args...);
}

// 批量创建全局池 shared_ptr（对象与控制块同槽分配，std::array 输出）
// Batch-create global-pool std::shared_ptr objects (combined object + control block) into a std::array.
template <class T, std::size_t N, class... Args>
void makeSharedBatch(std::array<std::shared_ptr<T>, N>& out,
                     bool maximizeFragmentReuse = true,
                     const Args&... args) {
    makeSharedBatch<T>(out.data(), N, maximizeFragmentReuse, args...);
}

// 批量创建全局池 shared_ptr（对象与控制块同槽分配，PooledVector 输出）
// Batch-create global-pool std::shared_ptr objects (combined object + control block) into a PooledVector.
template <class T, class... Args>
void makeSharedBatch(PooledVector<std::shared_ptr<T>>& out, std::size_t count,
                     bool maximizeFragmentReuse = true,
                     const Args&... args) {
    out.clear();
    if (count == 0) return;
    out.reserve(count);
    bh_pool_detail::SharedBatchState state;
    state.remaining = count;
    state.maximizeFragmentReuse = maximizeFragmentReuse;
    auto* prev = bh_pool_detail::activeSharedBatch;
    bh_pool_detail::activeSharedBatch = &state;
    using Alloc = bh_pool_detail::BatchSharedAllocator<std::remove_cv_t<T>, SegmentedObjectPoolScope::Global>;
    Alloc allocator;
    try {
        for (std::size_t i = 0; i < count; ++i) {
            out.emplace_back(std::allocate_shared<T>(allocator, args...));
        }
        bh_pool_detail::activeSharedBatch = prev;
    } catch (...) {
        bh_pool_detail::activeSharedBatch = prev;
        out.clear();
        throw;
    }
}

template <class T, class... Args>
void makeSharedLocalBatch(std::shared_ptr<T>* out, std::size_t count,
                          bool maximizeFragmentReuse = true,
                          const Args&... args) {
    makeSharedBatchImpl<T, SegmentedObjectPoolScope::ThreadLocal>(
        out, count, maximizeFragmentReuse, args...);
}

template <class T, std::size_t N, class... Args>
void makeSharedLocalBatch(std::array<std::shared_ptr<T>, N>& out,
                          bool maximizeFragmentReuse = true,
                          const Args&... args) {
    makeSharedLocalBatch<T>(out.data(), N, maximizeFragmentReuse, args...);
}

template <class T, class... Args>
void makeSharedLocalBatch(PooledVector<std::shared_ptr<T>>& out, std::size_t count,
                          bool maximizeFragmentReuse = true,
                          const Args&... args) {
    out.clear();
    if (count == 0) return;
    out.reserve(count);
    bh_pool_detail::SharedBatchState state;
    state.remaining = count;
    state.maximizeFragmentReuse = maximizeFragmentReuse;
    auto* prev = bh_pool_detail::activeSharedBatch;
    bh_pool_detail::activeSharedBatch = &state;
    using Alloc = bh_pool_detail::BatchSharedAllocator<std::remove_cv_t<T>, SegmentedObjectPoolScope::ThreadLocal>;
    Alloc allocator;
    try {
        for (std::size_t i = 0; i < count; ++i) {
            out.emplace_back(std::allocate_shared<T>(allocator, args...));
        }
        bh_pool_detail::activeSharedBatch = prev;
    } catch (...) {
        bh_pool_detail::activeSharedBatch = prev;
        out.clear();
        throw;
    }
}
