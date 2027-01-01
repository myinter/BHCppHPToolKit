// SPDX-License-Identifier: MIT
// Copyright (c) 2025 Bighiung
/*
 * BHSync.hpp
 *
 * 文件介绍 / Description:
 * 本文件提供一套基于 std::atomic 的同步工具，包括：
 *   - SmartLock         : 高性能自旋锁，支持自动让出 CPU / 休眠
 *   - RWSmartLock       : 高性能读写互斥自旋锁，支持自动让出 CPU / 休眠
 *   - RecursiveSmartLock: 支持同线程递归锁，不阻塞自身
 *   - AtomicSemaphore   : 原子信号量，多线程同步控制
 *   - BHGCDController   : 基于 SmartLock、原子变量与原子等待的队列任务式线程池管理器
 *                         支持 barrier 任务和普通任务的有序执行
 *                         借鉴了 MacOS/iOS GCD 的设计思想
 *
 * This file provides a set of synchronization tools based on std::atomic:
 *   - SmartLock         : high-performance spin lock with yield/sleep fallback
 *   - RWSmartLock       : high-performance read-write spin lock
 *   - RecursiveSmartLock: recursive lock that does not self-block
 *   - AtomicSemaphore   : atomic semaphore for multi-thread synchronization
 *   - BHGCDController   : queue-based task scheduler with barrier support
 *
 * 功能简述 / Features:
 * 1. 高性能线程同步，尽可能避免 mutex 和 condition_variable
 * 2. 支持递归锁和自动休眠策略，减少自旋消耗
 * 3. 支持读写互斥锁，单写入多读取
 * 4. 支持线程池优先级，统一管理任务调度
 * 5. barrier 任务可以阻塞普通任务，保证执行顺序
 * 6. barrier 可用于读写互斥场景，简化读写互斥操作
 * 7. group dispatch 可简化并行任务依赖关系，在多个任务完成后执行后续操作
 * 8. 线程池调度和 barrier 模仿 MacOS/iOS GCD 的设计思想
 */


#pragma once
#include "../MultiPlatforms/PlatformThread.hpp"
#include "../Memory/BlockMemPool.hpp"
#include "../Memory/SegmentedShared.hpp"
#include "../HPContainer/PooledVector.hpp"
#include "../HPContainer/PooledHashMap.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <new>
#include <thread>
#include <deque>
#include <functional>
#include <chrono>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include "BHLocks.hpp"
#include <random>


inline int randomInt(int min = 0, int max = 1000000) {
    thread_local std::mt19937 engine{std::random_device{}()};
    std::uniform_int_distribution<int> dist(min, max);
    return dist(engine);
}

// ================= AtomicSemaphore 原子信号量 =================
class AtomicSemaphore {
    std::atomic<int> count;  // 计数 / Counter
    uint32_t _sleepMicroseconds;

private:
    uint32_t _maxRepeatCount;
    uint32_t _maxYieldCount;

public:
    explicit AtomicSemaphore(int init = 0,
                             uint32_t maxRepeat = 3,
                             uint32_t maxYield = 3) :count(init),_sleepMicroseconds(3),_maxRepeatCount(maxRepeat),_maxYieldCount(maxYield) {}  // 构造函数 / Constructor

    // 释放n个资源 / Release n resources
    void release(int n = 1) {
        if (n <= 0) return;
        count.fetch_add(n, std::memory_order_release);
    }

    // 获取资源 / Acquire resource
    void acquire(int n = 1) {
        if (n <= 0) return;

        uint32_t repeatCount = 0,yieldCount = 0,actualSleepMicroseconds = 0;

        while (true) {
            // 读取当前计数 / Load current count

            int expected = count.load(std::memory_order_acquire);
            if (expected >= n && count.compare_exchange_weak(expected, expected - n,
                                                          std::memory_order_acq_rel)) {
                // 尝试减n成功则返回 / Try decrement and return if successful
                // 清空等待计数计数 / Clear count for waiting
                return;
            }

            if (repeatCount < _maxRepeatCount) {
                repeatCount++;
                continue;
            }

            if (yieldCount < _maxYieldCount) {
                yieldCount++;
                std::this_thread::yield();  // 失败则让出CPU / Yield CPU
                continue;
            }

            actualSleepMicroseconds += _sleepMicroseconds;
            actualSleepMicroseconds = wrap16(actualSleepMicroseconds);
            std::this_thread::sleep_for(std::chrono::microseconds(actualSleepMicroseconds));

        }
    }

    // 非阻塞尝试获取资源 / Try to acquire resources without blocking.
    bool try_acquire(int n = 1) {
        if (n <= 0) return false;
        int expected = count.load(std::memory_order_acquire);
        while (expected >= n) {
            if (count.compare_exchange_weak(expected, expected - n,
                                            std::memory_order_acq_rel,
                                            std::memory_order_relaxed)) {
                return true;
            }
        }
        return false;
    }

    // 在超时时间内等待资源，使用自适应休眠避免长时间忙等。
    // Wait for resources up to the timeout, sleeping with backoff while idle.
    bool try_acquire_for(std::chrono::nanoseconds timeout) {
        if (timeout.count() <= 0) return try_acquire();
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        auto sleepMicroseconds = std::chrono::microseconds(200);
        for (;;) {
            if (try_acquire()) return true;
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) return false;
            auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(deadline - now);
            auto slice = remaining < sleepMicroseconds ? remaining : sleepMicroseconds;
            if (slice.count() > 0) {
                std::this_thread::sleep_for(slice);
            }
            if (sleepMicroseconds < std::chrono::microseconds(10000)) {
                sleepMicroseconds *= 2;
            }
        }
    }

    template <typename Rep, typename Period>
    bool try_acquire_for(const std::chrono::duration<Rep, Period>& timeout) {
        return try_acquire_for(std::chrono::duration_cast<std::chrono::nanoseconds>(timeout));
    }

};

// ================= ThreadPriority 线程优先级枚举 =================
// 线程优先级 / Thread priorities
typedef multi_platforms::ThreadPriority ThreadPriority;

inline void setThreadPriority(std::thread &t, ThreadPriority p) {
    multi_platforms::setThreadPriority(t, p);
}

// ================= BHGCDController 线程池 with barrier and task groups =================

namespace BHGCD {

typedef multi_platforms::ThreadPriority ThreadPriority;

inline void setThreadPriority(std::thread &t, ThreadPriority p) {
    multi_platforms::setThreadPriority(t, p);
}

// 任务被拒绝（如队列已满或控制器正在关闭）时传递给 onError 的异常类型。
// Exception delivered to onError when a task is rejected (e.g. queue full or stopping).
class TaskRejectedException : public std::runtime_error {
public:
    explicit TaskRejectedException(const char* msg = "BHGCDController task rejected")
        : std::runtime_error(msg) {}
};

// 任务在 Cancel 停机模式下被取消时传递给 onError 的异常类型。
// Exception delivered to onError when a task is cancelled during Cancel shutdown.
class TaskCancelledException : public std::runtime_error {
public:
    explicit TaskCancelledException(const char* msg = "BHGCDController task cancelled")
        : std::runtime_error(msg) {}
};

// 控制器关闭模式：Drain 等待所有已接收任务和协程完成回调；Cancel 立即取消未执行任务并通知 onError。
// Shutdown mode: Drain finishes all accepted tasks/coroutines; Cancel aborts queued work and notifies onError.
enum class ShutdownMode : uint8_t {
    Drain = 0,
    Cancel = 1
};

// 基于 BlockMemPool::global() 的 STL 分配器，用于池化 std::deque 等内部容器节点。
// STL-compatible allocator backed by BlockMemPool::global() for pooling internal container storage.
template <typename T>
class BlockPoolAllocator {
    struct alignas(std::max_align_t) BlockHeader {
        BlockMemPool::ByteBlock storage;
    };

public:
    using value_type = T;
    using is_always_equal = std::true_type;

    template <typename U>
    struct rebind {
        using other = BlockPoolAllocator<U>;
    };

    BlockPoolAllocator() noexcept = default;
    template <typename U>
    BlockPoolAllocator(const BlockPoolAllocator<U>&) noexcept {}

    T* allocate(std::size_t n) {
        if (n == 0) return nullptr;
        if (n > (std::numeric_limits<std::size_t>::max() - sizeof(BlockHeader)) / sizeof(T)) {
            throw std::bad_alloc();
        }
        const std::size_t payloadBytes = n * sizeof(T);
        auto block = BlockMemPool::global().allocate(sizeof(BlockHeader) + payloadBytes);
        auto* header = new (block.data()) BlockHeader{std::move(block)};
        return reinterpret_cast<T*>(header + 1);
    }

    void deallocate(T* ptr, std::size_t) noexcept {
        if (!ptr) return;
        auto* header = reinterpret_cast<BlockHeader*>(
            reinterpret_cast<unsigned char*>(ptr) - sizeof(BlockHeader));
        auto block = std::move(header->storage);
        header->~BlockHeader();
    }

    template <typename U>
    bool operator==(const BlockPoolAllocator<U>&) const noexcept { return true; }
    template <typename U>
    bool operator!=(const BlockPoolAllocator<U>&) const noexcept { return false; }
};

template <typename T>
using PooledDeque = std::deque<T, BlockPoolAllocator<T>>;

class BHGCDController {
public:
    using ShutdownMode = BHGCD::ShutdownMode;

    enum class LifecycleState : uint8_t {
        Running = 0,
        Draining = 1,
        Cancelling = 2,
        Stopped = 3
    };

private:
    static constexpr size_t kMaxCoroBurst = 4;
    static constexpr size_t kMaxDirectedBurst = 4;

    struct TaskItem {
        TaskItem() : groupID(-1), isBarrier(false) {}
        TaskItem(int gid, const std::function<void()>& fn, bool barrier)
            : groupID(gid), func(fn), isBarrier(barrier) {}
        TaskItem(int gid, std::function<void()>&& fn, bool barrier)
            : groupID(gid), func(std::move(fn)), isBarrier(barrier) {}

        int groupID;
        std::function<void()> func;
        bool isBarrier;
    };

    struct InternalCoro {
        struct promise_type {
            struct alignas(std::max_align_t) FrameHeader {
                BlockMemPool::ByteBlock storage;
            };

            static void* operator new(std::size_t size) {
                if (size > std::numeric_limits<std::size_t>::max() - sizeof(FrameHeader)) {
                    throw std::bad_alloc();
                }
                auto block = BlockMemPool::global().allocate(sizeof(FrameHeader) + size);
                auto* header = new (block.data()) FrameHeader{std::move(block)};
                return header + 1;
            }

            static void operator delete(void* ptr, std::size_t) noexcept {
                if (!ptr) return;
                auto* header = reinterpret_cast<FrameHeader*>(
                    static_cast<unsigned char*>(ptr) - sizeof(FrameHeader));
                auto block = std::move(header->storage);
                header->~FrameHeader();
            }

            InternalCoro get_return_object() noexcept {
                return InternalCoro{std::coroutine_handle<promise_type>::from_promise(*this)};
            }
            std::suspend_always initial_suspend() noexcept { return {}; }
            std::suspend_always final_suspend() noexcept { return {}; }
            void return_void() noexcept {}
            void unhandled_exception() noexcept {
                try {
                    std::rethrow_exception(std::current_exception());
                } catch (const std::exception& e) {
                    std::cerr << "BHGCD::BHGCDController coroutine failed: " << e.what() << '\n';
                } catch (...) {
                    std::cerr << "BHGCD::BHGCDController coroutine failed: unknown exception\n";
                }
            }

            // 侵入式备用恢复链表节点：极端情况下 ReadyCoroRing 已满时提供零动态分配、noexcept 恢复兜底。
            std::coroutine_handle<promise_type> nextFallback{};
            bool inFallbackQueue = false;
        };

        using Handle = std::coroutine_handle<promise_type>;
        Handle handle{};

        explicit InternalCoro(Handle h = {}) noexcept : handle(h) {}
        InternalCoro(InternalCoro&& other) noexcept : handle(std::exchange(other.handle, {})) {}
        InternalCoro& operator=(InternalCoro&&) = delete;
        InternalCoro(const InternalCoro&) = delete;
        ~InternalCoro() {
            if (handle) handle.destroy();
        }
        Handle release() noexcept { return std::exchange(handle, {}); }
    };

    // 预分配的定长环形协程恢复队列（基于 BlockMemPool::global()），恢复路径零动态分配且 noexcept。
    // Pre-allocated ring buffer for ready coroutine handles; resume path is allocation-free and noexcept.
    struct ReadyCoroRing {
        ReadyCoroRing() noexcept = default;
        explicit ReadyCoroRing(size_t initialCap) {
            reserve(initialCap > 0 ? initialCap : 1);
        }

        void allocateOnly(size_t newCap) {
            if (newCap == 0) newCap = 1;
            if (newCap > std::numeric_limits<std::size_t>::max() / sizeof(InternalCoro::Handle)) {
                throw std::bad_alloc();
            }
            _block = BlockMemPool::global().allocate(newCap * sizeof(InternalCoro::Handle));
            _slots = reinterpret_cast<InternalCoro::Handle*>(_block.data());
            _cap = newCap;
            _head = 0;
            _tail = 0;
            _count = 0;
        }

        void migrateInto(ReadyCoroRing& target) noexcept {
            for (size_t i = 0; i < _count; ++i) {
                target._slots[i] = _slots[(_head + i) % _cap];
            }
            target._head = 0;
            target._tail = _count % target._cap;
            target._count = _count;
            _block = std::move(target._block);
            _slots = target._slots;
            _cap = target._cap;
            _head = target._head;
            _tail = target._tail;
            _count = target._count;
            target._slots = nullptr;
            target._cap = 0;
            target._head = 0;
            target._tail = 0;
            target._count = 0;
        }

        void reserve(size_t newCap) {
            if (newCap <= _cap) return;
            ReadyCoroRing next;
            next.allocateOnly(newCap);
            migrateInto(next);
        }

        bool push(InternalCoro::Handle h) noexcept {
            if (_count >= _cap || !_slots) return false;
            _slots[_tail] = h;
            _tail = (_tail + 1) % _cap;
            ++_count;
            return true;
        }

        InternalCoro::Handle pop() noexcept {
            if (_count == 0) return {};
            auto h = _slots[_head];
            _head = (_head + 1) % _cap;
            --_count;
            return h;
        }

        bool empty() const noexcept { return _count == 0; }
        size_t size() const noexcept { return _count; }
        size_t capacity() const noexcept { return _cap; }

        void swap(ReadyCoroRing& other) noexcept {
            std::swap(_block, other._block);
            std::swap(_slots, other._slots);
            std::swap(_cap, other._cap);
            std::swap(_head, other._head);
            std::swap(_tail, other._tail);
            std::swap(_count, other._count);
        }

    private:
        BlockMemPool::ByteBlock _block;
        InternalCoro::Handle* _slots = nullptr;
        size_t _cap = 0;
        size_t _head = 0;
        size_t _tail = 0;
        size_t _count = 0;
    };

    struct PendingCoroEntry {
        std::function<InternalCoro()> factory;
        std::function<void(std::exception_ptr)> errorNotifier;
    };

    struct WorkerState {
        explicit WorkerState(size_t limit)
            : maxCoroutines(limit > 0 ? limit : 1),
              readyCoros(limit > 0 ? limit : 1) {}
        size_t maxCoroutines = 1;
        size_t activeCoroutines = 0;
        bool waiting = false;
        std::atomic<std::uint64_t> wakeEpoch{0};
        ReadyCoroRing readyCoros;
        // 侵入式零动态分配备用恢复链表：严禁后台线程直接销毁协程帧或吞掉句柄，确保始终由所属 Worker 恢复或销毁。
        InternalCoro::Handle fallbackHead{};
        InternalCoro::Handle fallbackTail{};
        PooledDeque<PendingCoroEntry> pendingCoros;
        PooledDeque<TaskItem> directedTasks;
        // Cancel 停机阶段 O(1) swap 出的待取消批次，仅在 _lifecycle 首次转为 Cancelling 时转移所有权。
        PooledDeque<PendingCoroEntry> pendingCorosToCancel;
        PooledDeque<TaskItem> directedTasksToCancel;

        void pushFallbackCoroLocked(InternalCoro::Handle h) noexcept {
            if (!h) return;
            auto& p = h.promise();
            if (p.inFallbackQueue) return;
            p.nextFallback = {};
            p.inFallbackQueue = true;
            if (fallbackTail) {
                fallbackTail.promise().nextFallback = h;
                fallbackTail = h;
            } else {
                fallbackHead = h;
                fallbackTail = h;
            }
        }

        bool hasReadyCoros() const noexcept {
            return !readyCoros.empty() || static_cast<bool>(fallbackHead);
        }

        InternalCoro::Handle popReadyCoro() noexcept {
            if (!readyCoros.empty()) {
                return readyCoros.pop();
            }
            if (fallbackHead) {
                auto h = fallbackHead;
                auto& p = h.promise();
                fallbackHead = p.nextFallback;
                if (!fallbackHead) {
                    fallbackTail = {};
                }
                p.nextFallback = {};
                p.inFallbackQueue = false;
                return h;
            }
            return {};
        }
    };

    struct ControllerState;

    struct BlockingRunner {
        struct JobItem {
            std::function<void()> run;
            std::function<void()> cancel;
        };

        BlockingRunner(size_t count, ControllerState* owner) : ownerState(owner) {
            if (count == 0) count = 1;
            poolThreads.reserve(count);
            try {
                for (size_t i = 0; i < count; ++i) {
                    poolThreads.emplace_back([this]() { loop(); });
                }
            } catch (...) {
                requestStop(true);
                join();
                throw;
            }
        }
        ~BlockingRunner() {
            requestStop(false);
            join();
        }

        bool post(std::function<void()> runFn, std::function<void()> cancelFn = {}) {
            {
                SmartLock::Guard guard(mu);
                if (stopping) return false;
                jobs.push_back(JobItem{std::move(runFn), std::move(cancelFn)});
                epoch.fetch_add(1, std::memory_order_relaxed);
            }
            epoch.notify_one();
            return true;
        }

        // 非阻塞停止请求：可安全由任意线程重复调用，绝不持锁执行 cancel 回调或销毁用户对象。
        void requestStop(bool cancelPending) noexcept {
            PooledDeque<JobItem> cancelledJobs;
            {
                SmartLock::Guard guard(mu);
                stopping = true;
                if (cancelPending && !jobs.empty()) {
                    cancelledJobs.swap(jobs);
                }
                epoch.fetch_add(1, std::memory_order_relaxed);
            }
            epoch.notify_all();
            while (!cancelledJobs.empty()) {
                auto item = std::move(cancelledJobs.front());
                cancelledJobs.pop_front();
                if (item.cancel) {
                    try { item.cancel(); } catch (...) {}
                }
            }
        }

        // 仅由单一外部 join 拥有者线程调用。
        void join() noexcept {
            for (auto& t : poolThreads) {
                if (t.joinable()) t.join();
            }
            poolThreads.clear();
        }

        void loop() noexcept {
            struct BlockingThreadGuard {
                ControllerState* prev;
                explicit BlockingThreadGuard(ControllerState* s) noexcept
                    : prev(_currentBlockingState) {
                    _currentBlockingState = s;
                }
                ~BlockingThreadGuard() noexcept {
                    _currentBlockingState = prev;
                }
            } guard(ownerState);

            for (;;) {
                JobItem item;
                {
                    SmartLock::Guard guardLock(mu);
                    if (jobs.empty()) {
                        if (stopping) return;
                        const auto obs = epoch.load(std::memory_order_relaxed);
                        guardLock.unlock();
                        epoch.wait(obs, std::memory_order_relaxed);
                        continue;
                    }
                    item = std::move(jobs.front());
                    jobs.pop_front();
                }
                if (item.run) {
                    try { item.run(); } catch (...) {}
                }
            }
        }

        ControllerState* ownerState = nullptr;
        SmartLock mu;
        std::atomic<std::uint64_t> epoch{0};
        PooledDeque<JobItem> jobs;
        bool stopping = false;
        PooledVector<std::thread> poolThreads;
    };

    template <typename Fn>
    static void runCallableSafely(Fn&& fn) noexcept {
        try {
            std::forward<Fn>(fn)();
        } catch (const std::exception& error) {
            std::cerr << "BHGCD::BHGCDController task failed: " << error.what() << '\n';
        } catch (...) {
            std::cerr << "BHGCD::BHGCDController task failed: unknown exception\n";
        }
    }

    template <typename OnError>
    static void notifyErrorSafely(OnError&& onError, std::exception_ptr ep) noexcept {
        if constexpr (!std::is_same_v<std::decay_t<OnError>, std::nullptr_t>) {
            runCallableSafely([&]() { onError(std::move(ep)); });
        } else {
            logExceptionPtr(ep, "BHGCD::BHGCDController blocking task failed");
        }
    }

    static void logExceptionPtr(const std::exception_ptr& ep, const char* context) noexcept {
        if (!ep) return;
        try {
            std::rethrow_exception(ep);
        } catch (const std::exception& e) {
            std::cerr << context << ": " << e.what() << '\n';
        } catch (...) {
            std::cerr << context << ": unknown exception\n";
        }
    }

    // 区分“结果移动构造异常”与“用户 onComplete 回调内部异常”的零多余移动分发器。
    template <typename R>
    struct MoveDeliveryProbe {
        R& ref;
        bool* moveFailed;
        operator R() && {
            try {
                return std::move(ref);
            } catch (...) {
                *moveFailed = true;
                throw;
            }
        }
    };

    struct UnrelatedProbeTag {};

    template <typename T>
    struct CallableParamTrait {
        static constexpr bool known = false;
        static constexpr bool isByValue = false;
        static constexpr bool isByRRef = false;
        static constexpr bool isConstLRef = false;
    };

    template <typename Ret, typename Arg>
    struct CallableParamTrait<Ret(*)(Arg)> {
        static constexpr bool known = true;
        static constexpr bool isByValue = !std::is_reference_v<Arg>;
        static constexpr bool isByRRef = std::is_rvalue_reference_v<Arg>;
        static constexpr bool isConstLRef =
            std::is_lvalue_reference_v<Arg> && std::is_const_v<std::remove_reference_t<Arg>>;
    };

    template <typename C, typename Ret, typename Arg>
    struct CallableParamTrait<Ret(C::*)(Arg) const> : CallableParamTrait<Ret(*)(Arg)> {};
    template <typename C, typename Ret, typename Arg>
    struct CallableParamTrait<Ret(C::*)(Arg)> : CallableParamTrait<Ret(*)(Arg)> {};
    template <typename C, typename Ret, typename Arg>
    struct CallableParamTrait<Ret(C::*)(Arg) const noexcept> : CallableParamTrait<Ret(*)(Arg)> {};
    template <typename C, typename Ret, typename Arg>
    struct CallableParamTrait<Ret(C::*)(Arg) noexcept> : CallableParamTrait<Ret(*)(Arg)> {};

    template <typename Fn, typename = void>
    struct InspectCallable : CallableParamTrait<std::decay_t<Fn>> {};

    template <typename Fn>
    struct InspectCallable<Fn, std::void_t<decltype(&std::decay_t<Fn>::operator())>>
        : CallableParamTrait<decltype(&std::decay_t<Fn>::operator())> {};

    // 结果投递契约（消除不必要的移动并精确区分“结果传递异常”与“回调内部异常”）：
    // - [](R&&) / [](const R&) / nothrow move：0 次移动或不会抛异常，回调自身异常仅记录，绝不触发 onError。
    // - [](R)（非泛型按值接收）：通过 MoveDeliveryProbe 仅执行 1 次移动，精准区分移动异常（通知 onError）与回调异常（仅记录）。
    // - 泛型回调（如 [](auto)）：C++ 无法在进入模板按值参数后可靠区分参数移动异常与回调体异常，
    //   因此采用 staging 移动隔离首次移动异常；若类型仅在第 N>1 次移动抛异常，请显式使用 [](R&&)、[](const R&) 或 [](R) 安全接收。
    template <typename R, typename DoneFn, typename DeliverErrFn>
    static void deliverResultOnce(std::optional<R>& result, DoneFn& done, DeliverErrFn& deliverError) noexcept {
        if (!result.has_value()) return;
        using Trait = InspectCallable<DoneFn>;
        if constexpr (std::is_nothrow_move_constructible_v<R>) {
            // 移动不可能抛异常，任何异常均来自用户回调自身：仅记录，绝不触发 onError。
            runCallableSafely([&]() { done(std::move(*result)); });
        } else if constexpr (Trait::known && Trait::isByRRef) {
            // 明确按 R&& 接收：0 次移动直接绑定右值引用，异常仅来自回调自身。
            runCallableSafely([&]() { done(std::move(*result)); });
        } else if constexpr (Trait::known && Trait::isConstLRef) {
            // 明确按 const R& 接收：0 次移动直接绑定常量左值引用，异常仅来自回调自身。
            runCallableSafely([&]() { done(std::as_const(*result)); });
        } else if constexpr (std::is_invocable_v<DoneFn&, MoveDeliveryProbe<R>> &&
                             !std::is_invocable_v<DoneFn&, UnrelatedProbeTag>) {
            // 非泛型回调（按值或隐式转换接收 R）：1 次移动，精准区分移动异常与回调异常。
            bool moveFailed = false;
            std::exception_ptr moveErr;
            try {
                done(MoveDeliveryProbe<R>{*result, &moveFailed});
            } catch (...) {
                if (moveFailed) {
                    moveErr = std::current_exception();
                } else {
                    logExceptionPtr(std::current_exception(), "BHGCD::BHGCDController task failed");
                }
            }
            if (moveErr) {
                deliverError(std::move(moveErr));
            }
        } else {
            // 泛型回调或重载函数对象：先隔离 staging 移动阶段，避免首次移动异常丢失通知。
            std::optional<R> moved;
            std::exception_ptr moveErr;
            try {
                moved.emplace(std::move(*result));
            } catch (...) {
                moveErr = std::current_exception();
            }
            if (moveErr) {
                deliverError(std::move(moveErr));
                return;
            }
            runCallableSafely([&]() { done(std::move(*moved)); });
        }
    }

    // 与 BHGCDController 句柄解耦的共享运行状态，确保所有线程退出前状态始终存活。
    struct ControllerState {
        struct ActiveScopeNode {
            const ControllerState* state;
            ActiveScopeNode* prev;
        };

        struct StopScopeGuard {
            ActiveScopeNode node;
            explicit StopScopeGuard(const ControllerState* s) noexcept
                : node{s, _activeStopScopes} {
                _activeStopScopes = &node;
            }
            ~StopScopeGuard() noexcept {
                _activeStopScopes = node.prev;
            }
            StopScopeGuard(const StopScopeGuard&) = delete;
            StopScopeGuard& operator=(const StopScopeGuard&) = delete;
        };

        struct StopWorkGuard {
            ControllerState* state = nullptr;
            explicit StopWorkGuard(ControllerState* s) noexcept : state(s) {}
            StopWorkGuard(StopWorkGuard&& other) noexcept : state(std::exchange(other.state, nullptr)) {}
            StopWorkGuard& operator=(StopWorkGuard&& other) noexcept {
                if (this != &other) {
                    reset();
                    state = std::exchange(other.state, nullptr);
                }
                return *this;
            }
            StopWorkGuard(const StopWorkGuard&) = delete;
            StopWorkGuard& operator=(const StopWorkGuard&) = delete;
            void reset() noexcept {
                if (state) {
                    state->finishStopWork();
                    state = nullptr;
                }
            }
            ~StopWorkGuard() noexcept {
                reset();
            }
        };

        explicit ControllerState(ThreadPriority priority)
            : poolPriority(priority),
              _cancelException(std::make_exception_ptr(TaskCancelledException("BHGCDController cancelled pending task"))) {}

        ~ControllerState() {
            // 正常情况下已由外部线程或 ControllerReaper 完成 joinAndCleanup；此处兜底。
            if (!isReentrantThread()) {
                requestStop(ShutdownMode::Drain);
                joinAndCleanup();
            }
        }

        static bool isInStopScope(const ControllerState* s) noexcept {
            for (auto* node = _activeStopScopes; node != nullptr; node = node->prev) {
                if (node->state == s) return true;
            }
            return false;
        }

        bool isInternalThread() const noexcept {
            return (_currentWorkerState == this) || (_currentBlockingState == this);
        }

        bool isReentrantThread() const noexcept {
            return isInternalThread() || isInStopScope(this);
        }

        void finishStopWork() noexcept {
            bool wake = false;
            {
                SmartLock::Guard guard(_lock);
                if (_inFlightStopWork > 0) {
                    --_inFlightStopWork;
                    if (_inFlightStopWork == 0) {
                        _stopWorkEpoch.fetch_add(1, std::memory_order_release);
                        wake = true;
                    }
                }
            }
            if (wake) {
                _stopWorkEpoch.notify_all();
            }
        }

        void waitForStopWork() noexcept {
            for (;;) {
                std::uint64_t obs = 0;
                {
                    SmartLock::Guard guard(_lock);
                    if (_inFlightStopWork == 0) {
                        return;
                    }
                    obs = _stopWorkEpoch.load(std::memory_order_acquire);
                }
                _stopWorkEpoch.wait(obs, std::memory_order_relaxed);
            }
        }

        LifecycleState lifecycle() const noexcept {
            return _lifecycleAtomic.load(std::memory_order_acquire);
        }

        bool isRunning() const noexcept {
            return lifecycle() == LifecycleState::Running;
        }

        bool isCancelling() const noexcept {
            return lifecycle() == LifecycleState::Cancelling;
        }

        void startThreadsUniform(size_t count, size_t coroutinesPerThread) {
            if (count == 0) count = 1;
            if (coroutinesPerThread == 0) coroutinesPerThread = 1;
            _workers.reserve(count);
            threads.reserve(count);
            for (size_t i = 0; i < count; ++i) {
                _workers.push_back(make_segmented_unique<WorkerState>(coroutinesPerThread));
            }
            for (size_t i = 0; i < count; ++i) {
                threads.emplace_back([this, i]() { workLoop(i); });
                BHGCD::setThreadPriority(threads.back(), poolPriority);
            }
        }

        void startThreads(const size_t* coroutineLimits, size_t count) {
            if (count == 0 || !coroutineLimits) {
                startThreadsUniform(1, 1);
                return;
            }
            _workers.reserve(count);
            threads.reserve(count);
            for (size_t i = 0; i < count; ++i) {
                _workers.push_back(make_segmented_unique<WorkerState>(coroutineLimits[i] ? coroutineLimits[i] : 1));
            }
            for (size_t i = 0; i < count; ++i) {
                threads.emplace_back([this, i]() { workLoop(i); });
                BHGCD::setThreadPriority(threads.back(), poolPriority);
            }
        }

        void ensureBlockingRunner() {
            SmartLock::Guard guard(_blockingInitLock);
            if (!_blockingRunner && isRunning()) {
                const size_t n = std::max<size_t>(2, std::thread::hardware_concurrency());
                _blockingRunner = make_segmented_shared<BlockingRunner>(n, this);
            }
        }

        bool postBlocking(std::function<void()> runFn, std::function<void()> cancelFn = {}) {
            std::shared_ptr<BlockingRunner> runner;
            {
                SmartLock::Guard guard(_blockingInitLock);
                runner = _blockingRunner;
            }
            if (!runner) return false;
            return runner->post(std::move(runFn), std::move(cancelFn));
        }

        // 恢复路径：优先写入预分配的 ReadyCoroRing（零动态分配、noexcept）；
        // 极端情况下回落到侵入式备用恢复链表（零动态分配、noexcept），绝不吞掉句柄或后台销毁协程帧。
        void resumeCoroutine(WorkerState& worker, InternalCoro::Handle h) noexcept {
            if (!h) return;
            {
                SmartLock::Guard guard(_lock);
                if (!worker.readyCoros.push(h)) {
                    worker.pushFallbackCoroLocked(h);
                }
                worker.wakeEpoch.fetch_add(1, std::memory_order_relaxed);
            }
            worker.wakeEpoch.notify_one();
        }

        WorkerState* pickWorkerToWakeLocked() noexcept {
            const size_t n = _workers.size();
            if (n == 0) return nullptr;
            const size_t start = _wakeCursor % n;
            for (size_t i = 0; i < n; ++i) {
                auto* w = _workers[(start + i) % n].get();
                if (w->waiting) {
                    w->waiting = false;
                    w->wakeEpoch.fetch_add(1, std::memory_order_relaxed);
                    _wakeCursor = (start + i + 1) % n;
                    return w;
                }
            }
            auto* fallback = _workers[start].get();
            fallback->wakeEpoch.fetch_add(1, std::memory_order_relaxed);
            _wakeCursor = (start + 1) % n;
            return fallback;
        }

        void bumpAllWorkersLocked() noexcept {
            for (auto& w : _workers) {
                w->waiting = false;
                w->wakeEpoch.fetch_add(1, std::memory_order_relaxed);
            }
        }

        void notifyAllWorkers() noexcept {
            for (auto& w : _workers) {
                w->wakeEpoch.notify_one();
            }
        }

        // 阶段一：非阻塞发起停止请求（可并发调用、可由内部线程调用、支持 Drain 升级为 Cancel、禁止反向降级）。
        // 所有被取消的任务、协程入口与 Group 回调均通过 O(1) swap 在锁外通知和销毁，
        // 并通过 _inFlightStopWork 计数确保其他外部线程等待全部取消通知与清理完成后才发布 Stopped。
        void requestStop(ShutdownMode mode) noexcept {
            PooledDeque<TaskItem> cancelledTasks;
            PooledHashMap<int, std::function<void()>> cancelledGroupCallbacks;
            PooledHashMap<int, PooledVector<std::function<void()>>> cancelledGroupTasks;
            bool needCancelBatch = false;
            StopWorkGuard stopWorkGuard(nullptr);

            {
                SmartLock::Guard guard(_lock);
                if (_lifecycle == LifecycleState::Stopped) {
                    return;
                }
                if (mode == ShutdownMode::Cancel) {
                    if (_lifecycle != LifecycleState::Cancelling) {
                        _lifecycle = LifecycleState::Cancelling;
                        _lifecycleAtomic.store(LifecycleState::Cancelling, std::memory_order_release);
                        needCancelBatch = true;
                        ++_inFlightStopWork;
                        stopWorkGuard = StopWorkGuard(this);
                        cancelledTasks.swap(_tasksQ);
                        for (auto& w : _workers) {
                            w->pendingCorosToCancel.swap(w->pendingCoros);
                            w->directedTasksToCancel.swap(w->directedTasks);
                        }
                        cancelledGroupCallbacks = std::move(_groupIdCallback);
                        cancelledGroupTasks = std::move(_pendingGroupTasks);
                        _groupTaskCounts.clear();
                        _existGroups.clear();
                        _firedGroups.clear();
                    }
                } else {
                    // Drain 模式：仅在 Running 时转移到 Draining，禁止从 Cancelling 降级。
                    if (_lifecycle == LifecycleState::Running) {
                        _lifecycle = LifecycleState::Draining;
                        _lifecycleAtomic.store(LifecycleState::Draining, std::memory_order_release);
                    }
                }
                bumpAllWorkersLocked();
                _normalDoneEpoch.fetch_add(1, std::memory_order_relaxed);
            }
            notifyAllWorkers();
            _normalDoneEpoch.notify_all();

            if (!needCancelBatch) {
                return;
            }

            // 标记当前线程处于该控制器的停止回调作用域，防止重入 shutdown() 时等待自身死锁。
            StopScopeGuard scopeGuard(this);

            // 先锁外非阻塞取消后台排队任务（释放 _blockingInitLock 后执行），
            // 确保即使析构函数重入 shutdown() 也不会等待未取消的后台队列或触发锁重入。
            {
                std::shared_ptr<BlockingRunner> runner;
                {
                    SmartLock::Guard guard(_blockingInitLock);
                    runner = _blockingRunner;
                }
                if (runner) {
                    runner->requestStop(true);
                }
                {
                    SmartLock::Guard guard(_lock);
                    bumpAllWorkersLocked();
                }
                notifyAllWorkers();
            }

            // 锁外执行取消通知与对象销毁（全程 O(1) swap，零动态分配）。
            const std::exception_ptr cancelEp = _cancelException;
            for (auto& w : _workers) {
                PooledDeque<PendingCoroEntry> batch;
                {
                    SmartLock::Guard guard(_lock);
                    batch.swap(w->pendingCorosToCancel);
                }
                while (!batch.empty()) {
                    auto entry = std::move(batch.front());
                    batch.pop_front();
                    if (entry.errorNotifier) {
                        entry.errorNotifier(cancelEp);
                    }
                }
            }
            for (auto& w : _workers) {
                PooledDeque<TaskItem> directedBatch;
                {
                    SmartLock::Guard guard(_lock);
                    directedBatch.swap(w->directedTasksToCancel);
                }
                directedBatch.clear();
            }
            cancelledTasks.clear();
            cancelledGroupCallbacks.clear();
            cancelledGroupTasks.clear();
            // stopWorkGuard 在此处析构归还 _inFlightStopWork，并唤醒等待者。
        }

        // 阶段二与三：唯一 join 拥有者负责等待所有工作线程、后台阻塞线程、在途取消回调及资源清理完成后
        // 才发布 Stopped；其他外部停机调用者仅在锁外原子等待 Stopped 状态。
        // 内部线程或处于当前控制器停机回调作用域的重入线程禁止等待自身。
        void joinAndCleanup() noexcept {
            if (isReentrantThread()) {
                return;
            }
            if (_joinClaimed.exchange(true, std::memory_order_acq_rel)) {
                for (;;) {
                    if (_lifecycleAtomic.load(std::memory_order_acquire) == LifecycleState::Stopped) {
                        return;
                    }
                    const auto obs = _stoppedEpoch.load(std::memory_order_acquire);
                    if (_lifecycleAtomic.load(std::memory_order_acquire) == LifecycleState::Stopped) {
                        return;
                    }
                    _stoppedEpoch.wait(obs, std::memory_order_relaxed);
                }
            }

            // 1. 等待所有 Worker 线程排空/取消完毕并退出。
            for (auto& t : threads) {
                if (t.joinable()) t.join();
            }
            threads.clear();

            // 2. 所有 Worker 均已退出，不再有新的 postBlocking，安全取出并 join 后台阻塞执行器。
            std::shared_ptr<BlockingRunner> runnerToJoin;
            {
                SmartLock::Guard guard(_blockingInitLock);
                runnerToJoin = std::move(_blockingRunner);
            }
            if (runnerToJoin) {
                runnerToJoin->requestStop(false);
                runnerToJoin->join();
                runnerToJoin.reset();
            }

            // 3. 等待所有在途取消通知与资源清理批次完成（锁外等待，绝不提前发布 Stopped）。
            waitForStopWork();

            // 4. 在锁外销毁所有残留协程与对象（零动态分配 swap），并保护重入析构。
            {
                StopScopeGuard scopeGuard(this);
                for (auto& w : _workers) {
                    ReadyCoroRing readyToDestroy;
                    InternalCoro::Handle fallbackToDestroy{};
                    PooledDeque<PendingCoroEntry> pendingToDestroy;
                    PooledDeque<TaskItem> directedToDestroy;
                    {
                        SmartLock::Guard guard(_lock);
                        readyToDestroy.swap(w->readyCoros);
                        fallbackToDestroy = std::exchange(w->fallbackHead, {});
                        w->fallbackTail = {};
                        pendingToDestroy.swap(w->pendingCoros);
                        directedToDestroy.swap(w->directedTasks);
                        w->activeCoroutines = 0;
                    }
                    while (auto h = readyToDestroy.pop()) {
                        h.destroy();
                    }
                    while (fallbackToDestroy) {
                        auto next = fallbackToDestroy.promise().nextFallback;
                        fallbackToDestroy.promise().nextFallback = {};
                        fallbackToDestroy.promise().inFallbackQueue = false;
                        fallbackToDestroy.destroy();
                        fallbackToDestroy = next;
                    }
                    pendingToDestroy.clear();
                    directedToDestroy.clear();
                }

                PooledDeque<TaskItem> residualTasks;
                PooledHashMap<int, std::function<void()>> residualCallbacks;
                PooledHashMap<int, PooledVector<std::function<void()>>> residualGroupTasks;
                {
                    SmartLock::Guard guard(_lock);
                    residualTasks.swap(_tasksQ);
                    residualCallbacks = std::move(_groupIdCallback);
                    residualGroupTasks = std::move(_pendingGroupTasks);
                    _groupTaskCounts.clear();
                    _existGroups.clear();
                    _firedGroups.clear();
                }
                residualTasks.clear();
                residualCallbacks.clear();
                residualGroupTasks.clear();
            }

            // 5. 全部 Worker、BlockingRunner、协程、取消通知与资源清理均完成后，发布 Stopped 并唤醒外部等待者。
            {
                SmartLock::Guard guard(_lock);
                _lifecycle = LifecycleState::Stopped;
                _lifecycleAtomic.store(LifecycleState::Stopped, std::memory_order_release);
                _stoppedEpoch.fetch_add(1, std::memory_order_release);
            }
            _stoppedEpoch.notify_all();
        }

        // 触发一个组任务开始工作；若全局队列剩余容量不足以容纳整组任务，则完整保留待执行组并返回 false，允许后续重试。
        bool fireGroup(int groupId) {
            bool active = false;
            bool wakeWorkers = false;
            {
                SmartLock::Guard guard(_lock);
                if (_lifecycle != LifecycleState::Running) return false;
                auto countIt = _groupTaskCounts.find(groupId);
                if (countIt == _groupTaskCounts.end() || countIt->second == 0) {
                    return false;
                }
                if (_firedGroups.find(groupId) != _firedGroups.end()) {
                    return true;
                }
                auto pending = _pendingGroupTasks.find(groupId);
                if (pending != _pendingGroupTasks.end()) {
                    if (_maxQueueSize > 0 &&
                        (_tasksQ.size() + pending->second.size() > _maxQueueSize)) {
                        return false;
                    }
                    _firedGroups[groupId] = 1;
                    for (auto& task : pending->second) {
                        _tasksQ.push_back(TaskItem{groupId, std::move(task), false});
                    }
                    _pendingGroupTasks.erase(pending);
                    bumpAllWorkersLocked();
                    wakeWorkers = true;
                    active = true;
                } else {
                    _firedGroups[groupId] = 1;
                    active = true;
                }
            }
            if (wakeWorkers) notifyAllWorkers();
            return active;
        }

        std::function<void()> finishGroupTask(int groupId) {
            std::function<void()> callback;
            PooledVector<std::function<void()>> droppedPending;
            {
                SmartLock::Guard guard(_lock);
                auto countIt = _groupTaskCounts.find(groupId);
                if (countIt == _groupTaskCounts.end()) {
                    return callback;
                }
                if (countIt->second > 0) {
                    --countIt->second;
                }
                if (countIt->second == 0) {
                    auto callbackIt = _groupIdCallback.find(groupId);
                    if (callbackIt != _groupIdCallback.end()) {
                        callback.swap(callbackIt->second);
                        _groupIdCallback.erase(callbackIt);
                    }
                    auto pendingIt = _pendingGroupTasks.find(groupId);
                    if (pendingIt != _pendingGroupTasks.end()) {
                        droppedPending = std::move(pendingIt->second);
                        _pendingGroupTasks.erase(pendingIt);
                    }
                    _groupTaskCounts.erase(countIt);
                    _existGroups.erase(groupId);
                    _firedGroups.erase(groupId);
                }
            }
            return callback;
        }

        void finishActiveStep() noexcept {
            bool wakeBarrier = false;
            {
                SmartLock::Guard guard(_lock);
                if (_activeNormal > 0) {
                    --_activeNormal;
                    if (_activeNormal == 0) {
                        _normalDoneEpoch.fetch_add(1, std::memory_order_relaxed);
                        wakeBarrier = true;
                    }
                }
            }
            if (wakeBarrier) _normalDoneEpoch.notify_all();
        }

        void workLoop(size_t workerIdx) {
            struct CurrentWorkerGuard {
                ControllerState* prevState;
                size_t prevIdx;
                CurrentWorkerGuard(ControllerState* self, size_t idx) noexcept
                    : prevState(_currentWorkerState), prevIdx(_currentWorkerIdx) {
                    _currentWorkerState = self;
                    _currentWorkerIdx = idx;
                }
                ~CurrentWorkerGuard() noexcept {
                    _currentWorkerState = prevState;
                    _currentWorkerIdx = prevIdx;
                }
            } workerGuard(this, workerIdx);

            auto& self = *_workers[workerIdx];
            size_t coroBurst = 0;
            size_t directedBurst = 0;

            for (;;) {
                TaskItem task;
                InternalCoro::Handle coroToResume{};
                PendingCoroEntry coroToStart;
                bool barrier = false;
                bool haveWork = false;

                for (;;) {
                    std::uint64_t observed = 0;
                    {
                        SmartLock::Guard guard(_lock);
                        self.waiting = false;

                        const bool isCancelShutdown = (_lifecycle == LifecycleState::Cancelling);
                        const bool isDrainShutdown = (_lifecycle == LifecycleState::Draining);

                        if (isCancelShutdown && !self.hasReadyCoros() && self.activeCoroutines == 0) {
                            return;
                        }
                        if (isDrainShutdown && !self.hasReadyCoros() && self.activeCoroutines == 0 &&
                            self.pendingCoros.empty() && self.directedTasks.empty() && _tasksQ.empty()) {
                            return;
                        }

                        const bool allowNewWork = !isCancelShutdown && !_barrierActive;
                        const bool hasNormalWork = allowNewWork && (!self.directedTasks.empty() || !_tasksQ.empty());
                        const bool yieldCoroToNormal = (coroBurst >= kMaxCoroBurst) && hasNormalWork;

                        if (!yieldCoroToNormal && (isCancelShutdown || !_barrierActive) && self.hasReadyCoros()) {
                            coroToResume = self.popReadyCoro();
                            ++_activeNormal;
                            ++coroBurst;
                            haveWork = true;
                            break;
                        }
                        if (!yieldCoroToNormal && allowNewWork && !self.pendingCoros.empty() &&
                            self.activeCoroutines < self.maxCoroutines) {
                            coroToStart = std::move(self.pendingCoros.front());
                            self.pendingCoros.pop_front();
                            ++self.activeCoroutines;
                            ++_activeNormal;
                            ++coroBurst;
                            haveWork = true;
                            break;
                        }

                        const bool yieldDirectedToGlobal = (directedBurst >= kMaxDirectedBurst) && !_tasksQ.empty();

                        if (allowNewWork && !yieldDirectedToGlobal && !self.directedTasks.empty()) {
                            task = std::move(self.directedTasks.front());
                            self.directedTasks.pop_front();
                            ++_activeNormal;
                            coroBurst = 0;
                            ++directedBurst;
                            haveWork = true;
                            break;
                        }
                        if (allowNewWork && !_tasksQ.empty()) {
                            task = std::move(_tasksQ.front());
                            _tasksQ.pop_front();
                            if (task.isBarrier) {
                                _barrierActive = true;
                                barrier = true;
                            } else {
                                ++_activeNormal;
                            }
                            coroBurst = 0;
                            directedBurst = 0;
                            haveWork = true;
                            break;
                        }
                        coroBurst = 0;
                        directedBurst = 0;
                        self.waiting = true;
                        observed = self.wakeEpoch.load(std::memory_order_relaxed);
                    }
                    self.wakeEpoch.wait(observed, std::memory_order_relaxed);
                }
                if (!haveWork) continue;

                if (coroToStart.factory) {
                    try {
                        InternalCoro created = coroToStart.factory();
                        coroToResume = created.release();
                    } catch (...) {
                        auto ep = std::current_exception();
                        bool wakeSelf = false;
                        {
                            SmartLock::Guard guard(_lock);
                            if (self.activeCoroutines > 0) --self.activeCoroutines;
                            if (!self.pendingCoros.empty() || _lifecycle != LifecycleState::Running) {
                                self.wakeEpoch.fetch_add(1, std::memory_order_relaxed);
                                wakeSelf = true;
                            }
                        }
                        if (wakeSelf) self.wakeEpoch.notify_one();
                        finishActiveStep();
                        if (coroToStart.errorNotifier) {
                            coroToStart.errorNotifier(ep);
                        } else {
                            logExceptionPtr(ep, "BHGCD::BHGCDController coroutine creation failed");
                        }
                        continue;
                    }
                }

                if (coroToResume) {
                    coroToResume.resume();
                    if (coroToResume.done()) {
                        coroToResume.destroy();
                        bool wakeSelf = false;
                        {
                            SmartLock::Guard guard(_lock);
                            if (self.activeCoroutines > 0) --self.activeCoroutines;
                            if (!self.pendingCoros.empty() || _lifecycle != LifecycleState::Running) {
                                self.wakeEpoch.fetch_add(1, std::memory_order_relaxed);
                                wakeSelf = true;
                            }
                        }
                        if (wakeSelf) self.wakeEpoch.notify_one();
                    }
                    finishActiveStep();
                    continue;
                }

                if (barrier) {
                    bool cancelledEarly = false;
                    for (;;) {
                        std::uint64_t observed = 0;
                        bool ready = false;
                        {
                            SmartLock::Guard guard(_lock);
                            if (_lifecycle == LifecycleState::Cancelling) {
                                cancelledEarly = true;
                                ready = true;
                            } else if (_activeNormal == 0) {
                                ready = true;
                            } else {
                                observed = _normalDoneEpoch.load(std::memory_order_relaxed);
                            }
                        }
                        if (ready) break;
                        _normalDoneEpoch.wait(observed, std::memory_order_relaxed);
                    }
                    if (cancelledEarly) {
                        {
                            SmartLock::Guard guard(_lock);
                            _barrierActive = false;
                            bumpAllWorkersLocked();
                        }
                        notifyAllWorkers();
                        continue;
                    }
                    if (task.func) runCallableSafely(task.func);
                    {
                        SmartLock::Guard guard(_lock);
                        _barrierActive = false;
                        bumpAllWorkersLocked();
                    }
                    notifyAllWorkers();
                    continue;
                }

                if (task.func) runCallableSafely(task.func);
                std::function<void()> callback;
                if (task.groupID >= 0) {
                    callback = finishGroupTask(task.groupID);
                }
                if (callback) {
                    runCallableSafely(callback);
                }
                finishActiveStep();
            }
        }

        SmartLock _lock{true, 20};
        std::atomic<std::uint64_t> _normalDoneEpoch{0};
        std::atomic<std::uint64_t> _stoppedEpoch{0};
        std::atomic<std::uint64_t> _stopWorkEpoch{0};
        std::size_t _inFlightStopWork = 0;
        PooledDeque<TaskItem> _tasksQ;
        LifecycleState _lifecycle = LifecycleState::Running;
        std::atomic<LifecycleState> _lifecycleAtomic{LifecycleState::Running};
        std::atomic<bool> _joinClaimed{false};
        bool _barrierActive = false;
        std::size_t _activeNormal = 0;
        std::size_t _maxQueueSize = 0;
        std::size_t _wakeCursor = 0;
        PooledHashMap<int, std::function<void()>> _groupIdCallback;
        PooledHashMap<int, uint32_t> _groupTaskCounts;
        PooledHashMap<int, PooledVector<std::function<void()>>> _pendingGroupTasks;
        PooledHashMap<int, uint8_t> _existGroups;
        PooledHashMap<int, uint8_t> _firedGroups;
        PooledVector<SegmentedUniquePtr<WorkerState>> _workers;
        PooledVector<std::thread> threads;
        SmartLock _blockingInitLock;
        std::shared_ptr<BlockingRunner> _blockingRunner;
        std::atomic<size_t> _nextBlockingWorker{0};
        const ThreadPriority poolPriority;
        std::exception_ptr _cancelException;
        // 侵入式 ControllerReaper 队列指针（仅由 ControllerReaper::mu 保护，无循环引用）。
        std::shared_ptr<ControllerState> _reaperNext;
    };

    // 安全的外部回收线程：当内部线程（Worker 或 BlockingRunner）释放最后一个控制器句柄时，
    // 由外部专属回收线程完成 joinAndCleanup，避免 self-join 与 std::terminate，且绝不 detach。
    // 使用侵入式链表避免 deferReclaim 动态分配；在控制器构造阶段预先启动，保证运行期可用及静态析构顺序正确。
    struct ControllerReaper {
        static ControllerReaper& instance() {
            static ControllerReaper reaper;
            return reaper;
        }

        void ensureStarted() {
            SmartLock::Guard guard(mu);
            if (!started && !stopping) {
                reaperThread = std::thread([this]() { loop(); });
                started = true;
            }
        }

        void deferReclaim(std::shared_ptr<ControllerState> state) noexcept {
            if (!state) return;
            {
                SmartLock::Guard guard(mu);
                if (!started && !stopping) {
                    try {
                        reaperThread = std::thread([this]() { loop(); });
                        started = true;
                    } catch (const std::exception& e) {
                        std::cerr << "BHGCD::ControllerReaper thread start failed: " << e.what() << '\n';
                        return;
                    } catch (...) {
                        std::cerr << "BHGCD::ControllerReaper thread start failed: unknown exception\n";
                        return;
                    }
                }
                state->_reaperNext.reset();
                if (tail) {
                    tail->_reaperNext = state;
                    tail = state.get();
                } else {
                    head = std::move(state);
                    tail = head.get();
                }
                epoch.fetch_add(1, std::memory_order_relaxed);
            }
            epoch.notify_one();
        }

        ~ControllerReaper() {
            {
                SmartLock::Guard guard(mu);
                stopping = true;
                epoch.fetch_add(1, std::memory_order_relaxed);
            }
            epoch.notify_one();
            if (reaperThread.joinable()) {
                reaperThread.join();
            }
        }

    private:
        ControllerReaper() = default;
        void loop() noexcept {
            for (;;) {
                std::shared_ptr<ControllerState> state;
                {
                    SmartLock::Guard guard(mu);
                    if (!head) {
                        if (stopping) return;
                        const auto obs = epoch.load(std::memory_order_relaxed);
                        guard.unlock();
                        epoch.wait(obs, std::memory_order_relaxed);
                        continue;
                    }
                    state = std::move(head);
                    head = std::move(state->_reaperNext);
                    if (!head) {
                        tail = nullptr;
                    }
                }
                if (state) {
                    state->joinAndCleanup();
                    state.reset();
                }
            }
        }

        SmartLock mu;
        std::atomic<std::uint64_t> epoch{0};
        std::shared_ptr<ControllerState> head;
        ControllerState* tail = nullptr;
        std::thread reaperThread;
        bool started = false;
        bool stopping = false;
    };

    template <typename R, typename WorkPtr>
    struct OffloadAwaitable {
        struct Empty {};
        using StorageT = std::conditional_t<std::is_void_v<R>, Empty, std::optional<R>>;

        ControllerState& state;
        WorkerState& worker;
        WorkPtr work;
        StorageT result{};
        std::exception_ptr error{};
        bool cancelled = false;

        bool await_ready() const noexcept { return false; }
        bool await_suspend(InternalCoro::Handle h) {
            auto runJob = [this, h]() {
                if (state.isCancelling()) {
                    cancelled = true;
                    state.resumeCoroutine(worker, h);
                    return;
                }
                try {
                    if constexpr (std::is_void_v<R>) {
                        (*work)();
                    } else {
                        struct EmplaceResult {
                            WorkPtr& fn;
                            operator R() const { return (*fn)(); }
                        };
                        result.emplace(EmplaceResult{work});
                    }
                } catch (...) {
                    error = std::current_exception();
                }
                state.resumeCoroutine(worker, h);
            };
            auto cancelJob = [this, h]() {
                cancelled = true;
                state.resumeCoroutine(worker, h);
            };
            const bool posted = state.postBlocking(std::move(runJob), std::move(cancelJob));
            if (!posted) {
                cancelled = true;
                return false; // 投递失败时不挂起，所有权留在当前 Worker 立即完成清理
            }
            return true;
        }
        decltype(auto) await_resume() noexcept {
            if constexpr (!std::is_void_v<R>) {
                return (result);
            }
        }
    };

    template <typename ResultT, typename WorkPtr, typename DonePtr, typename ErrorPtr>
    static InternalCoro runBlockingCoro(ControllerState* state, WorkerState* worker,
                                        WorkPtr work, DonePtr done, ErrorPtr onError) {
        OffloadAwaitable<ResultT, WorkPtr> awaitable{
            *state,
            *worker,
            std::move(work)
        };

        auto deliverError = [&](std::exception_ptr ep) noexcept {
            if constexpr (!std::is_same_v<ErrorPtr, std::nullptr_t>) {
                runCallableSafely([&]() { (*onError)(std::move(ep)); });
            } else {
                logExceptionPtr(ep, "BHGCD::BHGCDController blocking task failed");
            }
        };

        if constexpr (std::is_void_v<ResultT>) {
            co_await awaitable;
            if (awaitable.cancelled || state->isCancelling()) {
                if constexpr (!std::is_same_v<ErrorPtr, std::nullptr_t>) {
                    deliverError(std::make_exception_ptr(TaskCancelledException("BHGCDController task cancelled")));
                }
                co_return;
            }
            if (awaitable.error) {
                deliverError(awaitable.error);
                co_return;
            }
            // 一旦进入成功回调，其内部异常仅记录，不再触发 onError。
            runCallableSafely([&]() { (*done)(); });
        } else {
            auto& result = co_await awaitable;
            if (awaitable.cancelled || state->isCancelling()) {
                if constexpr (!std::is_same_v<ErrorPtr, std::nullptr_t>) {
                    deliverError(std::make_exception_ptr(TaskCancelledException("BHGCDController task cancelled")));
                }
                co_return;
            }
            if (awaitable.error) {
                deliverError(awaitable.error);
                co_return;
            }
            deliverResultOnce(result, *done, deliverError);
        }
        co_return;
    }

    template <typename BlockingFn, typename OnComplete, typename OnError>
    bool tryExecBlockingOnThreadImpl(size_t threadIndex, BlockingFn&& blockingFn,
                                     OnComplete&& onComplete, OnError&& onError) {
        auto state = _state;
        auto* st = state.get();
        if (!st || st->_workers.empty() || !st->isRunning()) {
            notifyErrorSafely(onError, std::make_exception_ptr(TaskRejectedException("BHGCDController is stopping")));
            return false;
        }
        const size_t idx = threadIndex % st->_workers.size();
        st->ensureBlockingRunner();
        if (!st->isRunning()) {
            notifyErrorSafely(onError, std::make_exception_ptr(TaskRejectedException("BHGCDController is stopping")));
            return false;
        }

        using ResultT = std::invoke_result_t<std::decay_t<BlockingFn>>;
        auto work = make_segmented_shared<std::decay_t<BlockingFn>>(std::forward<BlockingFn>(blockingFn));
        auto done = make_segmented_shared<std::decay_t<OnComplete>>(std::forward<OnComplete>(onComplete));

        PendingCoroEntry entry;
        std::shared_ptr<std::decay_t<OnError>> errPtr;
        if constexpr (std::is_same_v<std::decay_t<OnError>, std::nullptr_t>) {
            entry.factory = [st, idx, work = std::move(work), done = std::move(done)]() -> InternalCoro {
                return runBlockingCoro<ResultT>(st, st->_workers[idx].get(), work, done, nullptr);
            };
        } else {
            auto errFn = make_segmented_shared<std::decay_t<OnError>>(std::forward<OnError>(onError));
            errPtr = errFn;
            entry.errorNotifier = [errFn](std::exception_ptr ep) {
                runCallableSafely([&]() { (*errFn)(std::move(ep)); });
            };
            entry.factory = [st, idx, work = std::move(work), done = std::move(done), errFn = std::move(errFn)]() -> InternalCoro {
                return runBlockingCoro<ResultT>(st, st->_workers[idx].get(), work, done, errFn);
            };
        }

        WorkerState* target = nullptr;
        const char* rejectReason = nullptr;
        {
            SmartLock::Guard guard(st->_lock);
            if (st->_lifecycle != LifecycleState::Running) {
                rejectReason = "BHGCDController is stopping";
            } else {
                target = st->_workers[idx].get();
                if (st->_maxQueueSize > 0 && target->pendingCoros.size() >= st->_maxQueueSize) {
                    rejectReason = "BHGCDController pending coroutine queue is full";
                } else {
                    target->pendingCoros.push_back(std::move(entry));
                    target->wakeEpoch.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        if (rejectReason) {
            if constexpr (!std::is_same_v<std::decay_t<OnError>, std::nullptr_t>) {
                if (errPtr) {
                    runCallableSafely([&]() { (*errPtr)(std::make_exception_ptr(TaskRejectedException(rejectReason))); });
                }
            }
            return false;
        }
        target->wakeEpoch.notify_one();
        return true;
    }

    std::shared_ptr<ControllerState> _state;
    inline static thread_local ControllerState* _currentWorkerState = nullptr;
    inline static thread_local size_t _currentWorkerIdx = 0;
    inline static thread_local ControllerState* _currentBlockingState = nullptr;
    inline static thread_local typename ControllerState::ActiveScopeNode* _activeStopScopes = nullptr;

public:
    explicit BHGCDController(size_t threadCount = std::thread::hardware_concurrency(),
                             ThreadPriority priority = ThreadPriority::Normal,
                             size_t coroutinesPerThread = 1)
        : _state(make_segmented_shared<ControllerState>(priority)) {
        if (threadCount == 0) threadCount = 1;
        if (coroutinesPerThread == 0) coroutinesPerThread = 1;
        try {
            ControllerReaper::instance().ensureStarted();
            _state->startThreadsUniform(threadCount, coroutinesPerThread);
        } catch (...) {
            auto state = _state;
            state->requestStop(ShutdownMode::Cancel);
            state->joinAndCleanup();
            throw;
        }
    }

    // 为每个工作线程单独指定协程并发上限（使用 std::array 避免堆分配）
    // Configure per-thread coroutine concurrency limits individually (uses std::array to avoid heap allocation).
    template <size_t N>
    explicit BHGCDController(const std::array<size_t, N>& coroutinesPerThreadList,
                             ThreadPriority priority = ThreadPriority::Normal)
        : _state(make_segmented_shared<ControllerState>(priority)) {
        try {
            ControllerReaper::instance().ensureStarted();
            if constexpr (N == 0) {
                _state->startThreadsUniform(1, 1);
            } else {
                _state->startThreads(coroutinesPerThreadList.data(), N);
            }
        } catch (...) {
            auto state = _state;
            state->requestStop(ShutdownMode::Cancel);
            state->joinAndCleanup();
            throw;
        }
    }

    ~BHGCDController() {
        auto state = std::move(_state);
        if (!state) return;
        state->requestStop(ShutdownMode::Drain);
        if (state->isInternalThread()) {
            ControllerReaper::instance().deferReclaim(std::move(state));
        } else {
            state->joinAndCleanup();
        }
    }

    BHGCDController(const BHGCDController&) = delete;
    BHGCDController& operator=(const BHGCDController&) = delete;

    // 显式关闭控制器：
    // - 外部线程调用：发起停止并等待所有线程、取消通知及资源清理完成（支持 Drain 升级为 Cancel，并发安全幂等）；
    // - 内部线程（Worker / BlockingRunner）或停机回调重入线程调用：仅发起非阻塞停止请求，禁止等待自身。
    void shutdown(ShutdownMode mode = ShutdownMode::Drain) {
        auto state = _state;
        if (!state) return;
        state->requestStop(mode);
        if (!state->isReentrantThread()) {
            state->joinAndCleanup();
        }
    }

    size_t threadCount() const noexcept {
        auto state = _state;
        return state ? state->_workers.size() : 0;
    }

    // 设置队列容量上限（默认 0 表示无限排队，仅在业务主动设置 >0 时生效）
    void setMaxQueueSize(size_t maxQueueSize) noexcept {
        auto state = _state;
        if (!state) return;
        SmartLock::Guard guard(state->_lock);
        state->_maxQueueSize = maxQueueSize;
    }

    size_t maxQueueSize() const noexcept {
        auto state = _state;
        if (!state) return 0;
        SmartLock::Guard guard(const_cast<SmartLock&>(state->_lock));
        return state->_maxQueueSize;
    }

    void setThreadCoroutineLimit(size_t threadIndex, size_t maxCoroutines) {
        auto state = _state;
        if (!state || threadIndex >= state->_workers.size()) return;
        if (maxCoroutines == 0) maxCoroutines = 1;
        ReadyCoroRing expanded;
        WorkerState* target = nullptr;
        for (;;) {
            bool needExpand = false;
            {
                SmartLock::Guard guard(state->_lock);
                target = state->_workers[threadIndex].get();
                if (maxCoroutines > target->readyCoros.capacity()) {
                    if (expanded.capacity() >= maxCoroutines) {
                        target->readyCoros.migrateInto(expanded);
                    } else {
                        needExpand = true;
                    }
                }
                if (!needExpand) {
                    target->maxCoroutines = maxCoroutines;
                    target->wakeEpoch.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
            }
            expanded.allocateOnly(maxCoroutines);
        }
        target->wakeEpoch.notify_one();
    }

    size_t threadCoroutineLimit(size_t threadIndex) const {
        auto state = _state;
        if (!state || threadIndex >= state->_workers.size()) return 0;
        SmartLock::Guard guard(const_cast<SmartLock&>(state->_lock));
        return state->_workers[threadIndex]->maxCoroutines;
    }

    bool tryEnqueue(const std::function<void()>& func) {
        auto state = _state;
        if (!state) return false;
        WorkerState* wakeTarget = nullptr;
        {
            SmartLock::Guard guard(state->_lock);
            if (state->_lifecycle != LifecycleState::Running) return false;
            if (state->_maxQueueSize > 0 && state->_tasksQ.size() >= state->_maxQueueSize) return false;
            state->_tasksQ.push_back(TaskItem{-1, func, false});
            wakeTarget = state->pickWorkerToWakeLocked();
        }
        if (wakeTarget) wakeTarget->wakeEpoch.notify_one();
        return true;
    }

    void enqueue(const std::function<void()>& func) {
        (void)tryEnqueue(func);
    }

    bool tryEnqueueOnThread(size_t threadIndex, std::function<void()> func) {
        auto state = _state;
        if (!state || state->_workers.empty()) return false;
        const size_t idx = threadIndex % state->_workers.size();
        WorkerState* target = nullptr;
        {
            SmartLock::Guard guard(state->_lock);
            if (state->_lifecycle != LifecycleState::Running) return false;
            target = state->_workers[idx].get();
            if (state->_maxQueueSize > 0 && target->directedTasks.size() >= state->_maxQueueSize) return false;
            target->directedTasks.push_back(TaskItem{-1, std::move(func), false});
            target->wakeEpoch.fetch_add(1, std::memory_order_relaxed);
        }
        target->wakeEpoch.notify_one();
        return true;
    }

    void enqueueOnThread(size_t threadIndex, std::function<void()> func) {
        (void)tryEnqueueOnThread(threadIndex, std::move(func));
    }

    template <typename BlockingFn, typename OnComplete>
    bool tryExecBlocking(BlockingFn&& blockingFn, OnComplete&& onComplete) {
        auto state = _state;
        if (!state || state->_workers.empty()) return false;
        const size_t idx = (_currentWorkerState == state.get())
            ? _currentWorkerIdx
            : (state->_nextBlockingWorker.fetch_add(1, std::memory_order_relaxed) % state->_workers.size());
        return tryExecBlockingOnThread(idx, std::forward<BlockingFn>(blockingFn), std::forward<OnComplete>(onComplete));
    }

    template <typename BlockingFn, typename OnComplete, typename OnError>
    bool tryExecBlocking(BlockingFn&& blockingFn, OnComplete&& onComplete, OnError&& onError) {
        auto state = _state;
        if (!state || state->_workers.empty()) {
            notifyErrorSafely(onError, std::make_exception_ptr(TaskRejectedException("BHGCDController has no workers")));
            return false;
        }
        const size_t idx = (_currentWorkerState == state.get())
            ? _currentWorkerIdx
            : (state->_nextBlockingWorker.fetch_add(1, std::memory_order_relaxed) % state->_workers.size());
        return tryExecBlockingOnThread(idx,
                                       std::forward<BlockingFn>(blockingFn),
                                       std::forward<OnComplete>(onComplete),
                                       std::forward<OnError>(onError));
    }

    template <typename BlockingFn>
    bool tryExecBlocking(BlockingFn&& blockingFn) {
        using ResultT = std::invoke_result_t<std::decay_t<BlockingFn>>;
        if constexpr (std::is_void_v<ResultT>) {
            return tryExecBlocking(std::forward<BlockingFn>(blockingFn), []() {});
        } else {
            return tryExecBlocking(std::forward<BlockingFn>(blockingFn), [](ResultT&&) {});
        }
    }

    template <typename BlockingFn, typename OnComplete>
    bool tryExecBlockingOnThread(size_t threadIndex, BlockingFn&& blockingFn, OnComplete&& onComplete) {
        return tryExecBlockingOnThreadImpl(threadIndex,
                                           std::forward<BlockingFn>(blockingFn),
                                           std::forward<OnComplete>(onComplete),
                                           std::nullptr_t{});
    }

    template <typename BlockingFn, typename OnComplete, typename OnError>
    bool tryExecBlockingOnThread(size_t threadIndex, BlockingFn&& blockingFn, OnComplete&& onComplete, OnError&& onError) {
        return tryExecBlockingOnThreadImpl(threadIndex,
                                           std::forward<BlockingFn>(blockingFn),
                                           std::forward<OnComplete>(onComplete),
                                           std::forward<OnError>(onError));
    }

    template <typename BlockingFn, typename OnComplete>
    void execBlocking(BlockingFn&& blockingFn, OnComplete&& onComplete) {
        (void)tryExecBlocking(std::forward<BlockingFn>(blockingFn), std::forward<OnComplete>(onComplete));
    }

    template <typename BlockingFn, typename OnComplete, typename OnError>
    void execBlocking(BlockingFn&& blockingFn, OnComplete&& onComplete, OnError&& onError) {
        (void)tryExecBlocking(std::forward<BlockingFn>(blockingFn),
                              std::forward<OnComplete>(onComplete),
                              std::forward<OnError>(onError));
    }

    template <typename BlockingFn>
    void execBlocking(BlockingFn&& blockingFn) {
        (void)tryExecBlocking(std::forward<BlockingFn>(blockingFn));
    }

    template <typename BlockingFn, typename OnComplete>
    void execBlockingOnThread(size_t threadIndex, BlockingFn&& blockingFn, OnComplete&& onComplete) {
        (void)tryExecBlockingOnThread(threadIndex,
                                      std::forward<BlockingFn>(blockingFn),
                                      std::forward<OnComplete>(onComplete));
    }

    template <typename BlockingFn, typename OnComplete, typename OnError>
    void execBlockingOnThread(size_t threadIndex, BlockingFn&& blockingFn, OnComplete&& onComplete, OnError&& onError) {
        (void)tryExecBlockingOnThread(threadIndex,
                                      std::forward<BlockingFn>(blockingFn),
                                      std::forward<OnComplete>(onComplete),
                                      std::forward<OnError>(onError));
    }

    bool tryEnqueueBarrier(const std::function<void()>& func) {
        auto state = _state;
        if (!state) return false;
        WorkerState* wakeTarget = nullptr;
        {
            SmartLock::Guard guard(state->_lock);
            if (state->_lifecycle != LifecycleState::Running) return false;
            if (state->_maxQueueSize > 0 && state->_tasksQ.size() >= state->_maxQueueSize) return false;
            state->_tasksQ.push_back(TaskItem{-1, func, true});
            wakeTarget = state->pickWorkerToWakeLocked();
        }
        if (wakeTarget) wakeTarget->wakeEpoch.notify_one();
        return true;
    }

    void enqueueBarrier(const std::function<void()>& func) {
        (void)tryEnqueueBarrier(func);
    }

    int getGroupId() {
        auto state = _state;
        if (!state) return -1;
        SmartLock::Guard guard(state->_lock);
        int groupId = randomInt();
        size_t repeatCount = 0;
        while (state->_existGroups.find(groupId) != state->_existGroups.end()) {
            groupId = randomInt();
            repeatCount++;
            if (repeatCount > 100) {
                return -1;
            }
        }
        state->_existGroups[groupId] = 1;
        return groupId;
    }

    bool tryEnqueueGroup(int groupId, const std::function<void()>& func) {
        auto state = _state;
        if (!state) return false;
        WorkerState* wakeTarget = nullptr;
        {
            SmartLock::Guard guard(state->_lock);
            if (state->_lifecycle != LifecycleState::Running) return false;
            if (state->_existGroups.find(groupId) == state->_existGroups.end() ||
                state->_firedGroups.find(groupId) != state->_firedGroups.end()) {
                if (state->_maxQueueSize > 0 && state->_tasksQ.size() >= state->_maxQueueSize) return false;
                state->_tasksQ.push_back(TaskItem{-1, func, false});
                wakeTarget = state->pickWorkerToWakeLocked();
            } else {
                auto& pendingVec = state->_pendingGroupTasks[groupId];
                if (state->_maxQueueSize > 0 && pendingVec.size() >= state->_maxQueueSize) return false;
                pendingVec.push_back(func);
                ++state->_groupTaskCounts[groupId];
            }
        }
        if (wakeTarget) wakeTarget->wakeEpoch.notify_one();
        return true;
    }

    void enqueueGroup(int groupId, const std::function<void()>& func) {
        (void)tryEnqueueGroup(groupId, func);
    }

    void setCallbackForGroup(int groupId,
                             const std::function<void()>& func,
                             bool fireInstantly = true) {
        auto state = _state;
        if (!state) return;
        bool trigger = false;
        std::function<void()> oldCallback;
        {
            SmartLock::Guard guard(state->_lock);
            if (state->_existGroups.find(groupId) != state->_existGroups.end()) {
                auto& slot = state->_groupIdCallback[groupId];
                oldCallback = std::move(slot);
                slot = func;
                auto countIt = state->_groupTaskCounts.find(groupId);
                if (fireInstantly && countIt != state->_groupTaskCounts.end() && countIt->second > 0) {
                    trigger = true;
                }
            }
        }
        // oldCallback 在锁外销毁，避免重入死锁；后续仅操作局部 state，绝不访问 this。
        oldCallback = {};
        if (trigger) state->fireGroup(groupId);
    }

    // 触发一个组任务开始工作；若全局队列剩余容量不足以容纳整组任务，则完整保留待执行组并返回 false，允许后续重试。
    bool fireGroup(int groupId) {
        auto state = _state;
        if (!state) return false;
        return state->fireGroup(groupId);
    }
};
// 默认全局控制器实例 / Default global controllers
struct GlobalBHGCDControllers {
    BHGCDController ui{4, ThreadPriority::UI};
    BHGCDController high{4, ThreadPriority::High};
    BHGCDController normal{std::thread::hardware_concurrency(), ThreadPriority::Normal};
    BHGCDController background{2, ThreadPriority::Background};
};

// 以任务队列的名义对外暴露 Expose it externally in the name of a task queue.
#if defined(BH_ENABLE_GLOBAL_QUEUES) && !defined(BH_DISABLE_GLOBAL_QUEUES)
inline GlobalBHGCDControllers queues;
#endif

}
