// SPDX-License-Identifier: MIT
// Copyright (c) 2025 Bighiung
/*
 * SegmentedObjectPool.hpp
 *
 * SegmentedObjectPool 对象池模板 / Segmented Object Pool Template
 *
 * 功能 / Features:
 * 1. 统一分配对象 / Unified object allocation
 * 2. 避免对象反复申请释放 / Avoid frequent allocation/deallocation
 * 3. 对象在内存中连续地址分配 / Objects allocated in contiguous memory
 * 4. 对象连续分配，极大提高遍历对象过程中的缓存命中率 / Continuous object allocation significantly reduces cache misses during traversal.
 * 5. 使用数组索引代替链表管理可用对象，提高内存局部性 / Use array indices instead of linked lists to manage free objects, improving memory locality.
 * 6. 申请空间大小依据操作系统内存页面大小，并以分段方式动态扩容 / Segment size follows OS page size and grows dynamically by segments.
 * 7. 适用于即时消息、高频交易系统、游戏数据等性能敏感场景 / Suitable for IM, HFT, game data, and other performance-sensitive scenarios.
 * 8. 带有 Atomic APIs，可用于并发环境中的创建和回收 / Provides atomic APIs for concurrent allocation and reclamation.
 */

#pragma once
#include "../Foundations/MathBits.hpp"
#include "../MultiPlatforms/PlatformMemory.hpp"
#include <cstddef>
#include <cstdint>
#include <new>
#include <vector>
#include <memory>
#include <type_traits>
#include <cassert>
#include <utility>
#include <iostream>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <limits>
#include <thread>

// ----------------------------
// SegmentedObjectPool 定义 / Definition
// ----------------------------
template <class T>
class SegmentedObjectPool {
    static_assert(!std::is_abstract<T>::value, "T must be a complete, non-abstract type");

    struct Segment {
        unsigned char* data = nullptr;                // 内存块 / Memory block
        std::size_t capacity = 0;                 // 可容纳对象数 / Number of objects
        std::size_t next_uninit = 0;              // 尚未构造的下一个索引 / Next uninitialized index

        Segment() = default;
        Segment(unsigned char* d, std::size_t cap) : data(d), capacity(cap), next_uninit(0) /*free_flags(cap, 0), free_hint(0)*/ {}
    };

    // 用于线程安全场景的自旋锁 Spin lock for thread-safe scenarios
    // 用于确保对象回收的线程安全 Used to ensure thread safety for object recycling
    struct SpinLock {
        std::atomic<bool> flag{false};
        inline void lock() noexcept {
            unsigned spins = 0;
            for (;;) {
                if (!flag.load(std::memory_order_relaxed) &&
                    !flag.exchange(true, std::memory_order_acquire)) {
                    return;
                }
                if (spins < 16) {
                    ++spins;
#if (defined(__x86_64__) || defined(__i386__)) && (defined(__GNUC__) || defined(__clang__))
                    __builtin_ia32_pause();
#elif defined(__aarch64__) && (defined(__GNUC__) || defined(__clang__))
                    asm volatile("yield" ::: "memory");
#endif
                } else {
                    std::this_thread::yield();
                }
            }
        }
        inline void unlock() noexcept {
            flag.store(false, std::memory_order_release);
        }
    };

    // RAII LockGuard for facilitating the use of spin locks
    // 简化自旋锁使用的 RAII LockGuard
    struct LockGuard {
        SpinLock& lock;
        explicit LockGuard(SpinLock& l) : lock(l) { lock.lock(); }
        ~LockGuard() { lock.unlock(); }
    };

    void* freeHead_ = nullptr;  // Free slots store the next pointer in place.

public:
    using value_type = T;

    inline static SegmentedObjectPool& instance() {
        // Static caches can outlive a lazily initialized per-type pool.
        // Match SegmentedShared: keep singleton storage until process exit.
        // Explicitly constructed pools still release their segments via RAII.
        static auto* const inst = new SegmentedObjectPool();
        return *inst;
    }

    explicit SegmentedObjectPool(std::size_t min_pages_per_segment = 0, double growth = 1.0)
    : page_size_(multi_platforms::os_page_size()),
      slot_size_(foudations::round_up(std::max(sizeof(T), sizeof(void*)), alignof(T))),
      pages_per_segment_base_(compute_min_pages(min_pages_per_segment)),
      growth_factor_(growth > 1.0 ? growth : 1.0) {}

    ~SegmentedObjectPool() { clear(); }
    SegmentedObjectPool(const SegmentedObjectPool&) = delete;
    SegmentedObjectPool& operator=(const SegmentedObjectPool&) = delete;

    template <class... Args>
    T* allocate(Args&&... args) {
        auto* slot = takeSlot();
        try {
            auto* object = new (slot) T(std::forward<Args>(args)...);
            object->mark_in_use();
            return object;
        } catch (...) {
            returnSlot(slot);
            throw;
        }
    }

    void deallocate(T* object) noexcept {
        if (!object) return;
        object->~T();
        returnSlot(object);
    }

    // Raw slots let allocate_shared construct and destroy its control block
    // outside the pool lock, including callbacks that may re-enter this pool.
    T* atomic_allocate_storage() {
        LockGuard guard(lock_);
        return static_cast<T*>(takeSlot());
    }

    void atomic_deallocate_storage(T* slot) noexcept {
        if (!slot) return;
        LockGuard guard(lock_);
        returnSlot(slot);
    }

    // =============================================================
    // 🔒 线程安全 API（池内部同步）
    // Thread-safe API (internal synchronization within the pool)
    // Construct and destroy outside the pool lock to avoid re-entrancy deadlocks.
    // =============================================================
    template <class... Args>
    T* atomic_allocate(Args&&... args) {
        void* slot = nullptr;
        {
            LockGuard g(lock_);
            slot = takeSlot();
        }
        try {
            auto* object = new (slot) T(std::forward<Args>(args)...);
            object->mark_in_use();
            return object;
        } catch (...) {
            LockGuard g(lock_);
            returnSlot(slot);
            throw;
        }
    }

    void atomic_deallocate(T* p) noexcept {
        if (!p) return;
        p->~T();
        LockGuard g(lock_);
        returnSlot(p);
    }

    void atomic_clear() noexcept {
        LockGuard g(lock_);
        clear();
    }

    // 清空池子 / Clear all memory
    void clear() noexcept {
        for (auto& seg : segments_) {
            freeStorage(seg.data);
            seg.data = nullptr;
        }
        segments_.clear();
        freeHead_ = nullptr;
        live_count_ = 0;
        next_pages_hint_ = pages_per_segment_base_;
    }

    std::size_t live() const noexcept { return live_count_; }
    std::size_t segments() const noexcept { return segments_.size(); }
    std::size_t capacity_total() const noexcept {
        std::size_t c = 0; for (auto const& s : segments_) c += s.capacity; return c; }

private:
    
    // 分配和回收操作的具体实现
    // The specific implementation of allocation and recycling operations

    void* takeSlot() {
        void* slot;
        if (freeHead_) {
            slot = freeHead_;
            std::memcpy(&freeHead_, slot, sizeof(freeHead_));
        } else {
            if (segments_.empty() || segments_.back().next_uninit == segments_.back().capacity)
                add_segment_();
            auto& segment = segments_.back();
            slot = segment.data + segment.next_uninit++ * slot_size_;
        }
        ++live_count_;
        return slot;
    }

    void returnSlot(void* slot) noexcept {
        std::memcpy(slot, &freeHead_, sizeof(freeHead_));
        freeHead_ = slot;
        --live_count_;
    }

    std::size_t compute_min_pages(std::size_t requested) const noexcept {
        const auto needed = slot_size_ / page_size_ + (slot_size_ % page_size_ != 0);
        return std::max(needed, requested);
    }

    static void* allocateStorage(std::size_t bytes) {
        if constexpr (alignof(T) > __STDCPP_DEFAULT_NEW_ALIGNMENT__)
            return ::operator new(bytes, std::align_val_t{alignof(T)});
        return ::operator new(bytes);
    }

    static void freeStorage(void* data) noexcept {
        if constexpr (alignof(T) > __STDCPP_DEFAULT_NEW_ALIGNMENT__)
            ::operator delete(data, std::align_val_t{alignof(T)});
        else
            ::operator delete(data);
    }

    void add_segment_() {
        std::size_t nextPages = pages_per_segment_base_;
        if (!segments_.empty()) {
            if (growth_factor_ > 1.0) {
                double target = static_cast<double>(next_pages_hint_) * growth_factor_;
                std::size_t pages = target >= static_cast<double>(std::numeric_limits<std::size_t>::max())
                    ? std::numeric_limits<std::size_t>::max()
                    : static_cast<std::size_t>(target);
                if (pages < next_pages_hint_) pages = next_pages_hint_;
                if (pages < pages_per_segment_base_) pages = pages_per_segment_base_;
                std::size_t rem = pages % pages_per_segment_base_;
                if (rem && pages <= std::numeric_limits<std::size_t>::max() - (pages_per_segment_base_ - rem)) {
                    pages += (pages_per_segment_base_ - rem);
                }
                nextPages = pages;
            } else {
                nextPages = pages_per_segment_base_;
            }
        }
        if (nextPages > std::numeric_limits<std::size_t>::max() / page_size_) {
            throw std::bad_alloc();
        }
        const std::size_t seg_bytes = nextPages * page_size_;
        const std::size_t capacity = seg_bytes / slot_size_;
        unsigned char* raw = static_cast<unsigned char*>(allocateStorage(seg_bytes));
        try {
            segments_.emplace_back(raw, capacity);
            next_pages_hint_ = nextPages;
        } catch (...) {
            freeStorage(raw);
            throw;
        }
    }

private:
    std::vector<Segment> segments_;
    std::size_t page_size_ = multi_platforms::os_page_size();
    std::size_t slot_size_ = 0;
    std::size_t pages_per_segment_base_ = 0;
    double growth_factor_ = 1.0;
    std::size_t next_pages_hint_ = 0;
    std::size_t live_count_ = 0;

    // Thread-safe lock
    SpinLock lock_;
};

// ----------------------------
// PooledObject 基类 / Base class for pooled objects
// ----------------------------
template <class T>
class PooledSharedPtr;

template <class Derived>
struct PooledObject {
    virtual ~PooledObject() = default;
    virtual void reset() {}

    // 用于极致性能场景的线程不安全创建方法 / Thread-unsafe creation method for extreme performance scenarios
    template <class... Args>
    static Derived* create(Args&&... args) {
        return SegmentedObjectPool<Derived>::instance().allocate(std::forward<Args>(args)...);
    }

    // 线程安全版本的创建方法 Thread-safe version of the create method
    template <class... Args>
    static Derived* atomic_create(Args&&... args) {
        return SegmentedObjectPool<Derived>::instance().atomic_allocate(std::forward<Args>(args)...);
    }

    // 用于极致性能场景的线程不安全回收方法 / Thread-unsafe recycle method for extreme performance scenarios
    inline void recycle() {
        this->reset();
        recycled_ = true;
        SegmentedObjectPool<Derived>::instance().deallocate(static_cast<Derived*>(this));
    }

    // 线程安全版本的回收方法 Thread-safe version of the recycling method
    inline void atomic_recycle() {
        this->reset();
        recycled_ = true;
        SegmentedObjectPool<Derived>::instance().atomic_deallocate(static_cast<Derived*>(this));
    }

    inline bool is_recycled() const noexcept { return recycled_; }
    inline void mark_in_use() noexcept { recycled_ = false; }

private:
    bool recycled_ = false;
};

// ----------------------------
// PooledSharedPtr 智能指针 / Smart pointer for pooled shared objects
// ----------------------------
template <class T>
class PooledSharedPtr {
public:
    typedef T element_type;

    PooledSharedPtr() noexcept : ptr_(nullptr) {}
    PooledSharedPtr(std::nullptr_t) noexcept : ptr_(nullptr) {}

    PooledSharedPtr(const PooledSharedPtr& other) noexcept : ptr_(other.ptr_) {
        add_ref_if_needed();
    }

    template <class U>
    PooledSharedPtr(const PooledSharedPtr<U>& other,
                    typename std::enable_if<std::is_convertible<U*, T*>::value>::type* = nullptr) noexcept
        : ptr_(other.get()) {
        add_ref_if_needed();
    }

    PooledSharedPtr(PooledSharedPtr&& other) noexcept : ptr_(other.ptr_) {
        other.ptr_ = nullptr;
    }

    template <class U>
    PooledSharedPtr(PooledSharedPtr<U>&& other,
                    typename std::enable_if<std::is_convertible<U*, T*>::value>::type* = nullptr) noexcept
        : ptr_(other.get()) {
        other.reset_without_release();
    }

    ~PooledSharedPtr() {
        release_ref_if_needed();
    }

    PooledSharedPtr& operator=(const PooledSharedPtr& other) noexcept {
        if (this != &other) {
            PooledSharedPtr temp(other);
            swap(temp);
        }
        return *this;
    }

    PooledSharedPtr& operator=(PooledSharedPtr&& other) noexcept {
        if (this != &other) {
            release_ref_if_needed();
            ptr_ = other.ptr_;
            other.ptr_ = nullptr;
        }
        return *this;
    }

    void reset() noexcept {
        release_ref_if_needed();
    }

    template <class U>
    void reset(U* ptr,
               typename std::enable_if<std::is_convertible<U*, T*>::value>::type* = nullptr) {
        if (ptr_ == ptr) return;
        PooledSharedPtr temp = adopt(ptr);
        swap(temp);
    }

    void swap(PooledSharedPtr& other) noexcept {
        T* temp = ptr_;
        ptr_ = other.ptr_;
        other.ptr_ = temp;
    }

    T* get() const noexcept { return ptr_; }
    T& operator*() const noexcept { return *ptr_; }
    T* operator->() const noexcept { return ptr_; }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }
    bool operator==(const PooledSharedPtr& other) const noexcept { return ptr_ == other.ptr_; }
    bool operator!=(const PooledSharedPtr& other) const noexcept { return ptr_ != other.ptr_; }

    std::size_t use_count() const noexcept {
        return ptr_ ? ptr_->use_count() : 0u;
    }

    bool unique() const noexcept {
        return use_count() == 1u;
    }

    static PooledSharedPtr adopt(T* ptr) noexcept {
        return PooledSharedPtr(ptr, false);
    }

private:
    template <class U>
    friend class PooledSharedPtr;

    explicit PooledSharedPtr(T* ptr, bool add_ref) noexcept : ptr_(ptr) {
        if (add_ref) {
            add_ref_if_needed();
        }
    }

    void add_ref_if_needed() noexcept {
        if (ptr_) {
            ptr_->add_ref();
        }
    }

    void release_ref_if_needed() noexcept {
        if (ptr_) {
            ptr_->release_ref();
            ptr_ = nullptr;
        }
    }

    void reset_without_release() noexcept {
        ptr_ = nullptr;
    }

    T* ptr_;
};

template <class T>
inline void swap(PooledSharedPtr<T>& lhs, PooledSharedPtr<T>& rhs) noexcept {
    lhs.swap(rhs);
}

// ----------------------------
// 引用计数池化对象基类 / Ref-counted base class for pooled objects
// ----------------------------
template <class Derived>
struct RefCountedPooledObject {
    virtual ~RefCountedPooledObject() {}
    virtual void reset() {}

    template <class... Args>
    static PooledSharedPtr<Derived> make_shared(Args&&... args) {
        return atomic_make_shared(std::forward<Args>(args)...);
    }

    template <class... Args>
    static PooledSharedPtr<Derived> atomic_make_shared(Args&&... args) {
        Derived* obj = SegmentedObjectPool<Derived>::instance().atomic_allocate(std::forward<Args>(args)...);
        obj->init_shared_owner_count_();
        return PooledSharedPtr<Derived>::adopt(obj);
    }

    PooledSharedPtr<Derived> shared_from_this() {
        add_ref();
        return PooledSharedPtr<Derived>::adopt(static_cast<Derived*>(this));
    }

    void add_ref() noexcept {
        ref_count_.fetch_add(1u, std::memory_order_relaxed);
    }

    void release_ref() noexcept {
        const unsigned int previous = ref_count_.fetch_sub(1u, std::memory_order_acq_rel);
        assert(previous > 0u);
        if (previous == 1u) {
            this->reset();
            recycled_ = true;
            SegmentedObjectPool<Derived>::instance().atomic_deallocate(static_cast<Derived*>(this));
        }
    }

    std::size_t use_count() const noexcept {
        return static_cast<std::size_t>(ref_count_.load(std::memory_order_acquire));
    }

    bool unique() const noexcept {
        return use_count() == 1u;
    }

    bool is_recycled() const noexcept { return recycled_; }

    void mark_in_use() noexcept {
        recycled_ = false;
        ref_count_.store(0u, std::memory_order_release);
    }

private:
    friend class PooledSharedPtr<Derived>;

    void init_shared_owner_count_() noexcept {
        ref_count_.store(1u, std::memory_order_release);
    }

    std::atomic<unsigned int> ref_count_{0u};
    bool recycled_ = false;
};

template <class T, class... Args>
inline PooledSharedPtr<T> make_pooled_shared(Args&&... args) {
    static_assert(std::is_base_of<RefCountedPooledObject<T>, T>::value,
                  "T must derive from RefCountedPooledObject<T>");
    return T::make_shared(std::forward<Args>(args)...);
}

template <class T, class... Args>
inline PooledSharedPtr<T> atomic_make_pooled_shared(Args&&... args) {
    static_assert(std::is_base_of<RefCountedPooledObject<T>, T>::value,
                  "T must derive from RefCountedPooledObject<T>");
    return T::atomic_make_shared(std::forward<Args>(args)...);
}
