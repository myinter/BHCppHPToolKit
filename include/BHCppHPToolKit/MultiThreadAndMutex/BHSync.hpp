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
#include <array>
#include <atomic>
#include <coroutine>
#include <thread>
#include <vector>
#include <deque>
#include <functional>
#include <chrono>
#include <iostream>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include "BHLocks.hpp"
#include <unordered_map>
#include <unordered_set>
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

class BHGCDController {
public:
    explicit BHGCDController(size_t threadCount = std::thread::hardware_concurrency(),
                             ThreadPriority priority = ThreadPriority::Normal,
                             size_t coroutinesPerThread = 1)
        : poolPriority(priority) {
        if (threadCount == 0) threadCount = 1;
        if (coroutinesPerThread == 0) coroutinesPerThread = 1;
        try {
            startThreadsUniform(threadCount, coroutinesPerThread);
        } catch (...) {
            stop(); // Join any workers created before a thread allocation failure.
            throw;
        }
    }

    // 为每个工作线程单独指定协程并发上限（使用 std::array 避免堆分配）
    // Configure per-thread coroutine concurrency limits individually (uses std::array to avoid heap allocation).
    template <size_t N>
    explicit BHGCDController(const std::array<size_t, N>& coroutinesPerThreadList,
                             ThreadPriority priority = ThreadPriority::Normal)
        : poolPriority(priority) {
        try {
            if constexpr (N == 0) {
                startThreadsUniform(1, 1);
            } else {
                startThreads(coroutinesPerThreadList.data(), N);
            }
        } catch (...) {
            stop();
            throw;
        }
    }

    ~BHGCDController() { stop(); }

    BHGCDController(const BHGCDController&) = delete;
    BHGCDController& operator=(const BHGCDController&) = delete;

    size_t threadCount() const noexcept { return _workers.size(); }

    void setThreadCoroutineLimit(size_t threadIndex, size_t maxCoroutines) {
        if (threadIndex >= _workers.size()) return;
        if (maxCoroutines == 0) maxCoroutines = 1;
        {
            SmartLock::Guard guard(_lock);
            _workers[threadIndex]->maxCoroutines = maxCoroutines;
            _taskEpoch.fetch_add(1, std::memory_order_relaxed);
        }
        _taskEpoch.notify_all();
    }

    size_t threadCoroutineLimit(size_t threadIndex) const {
        if (threadIndex >= _workers.size()) return 0;
        SmartLock::Guard guard(const_cast<SmartLock&>(_lock));
        return _workers[threadIndex]->maxCoroutines;
    }

    // 普通任务
    void enqueue(const std::function<void()>& func) {
        {
            SmartLock::Guard guard(_lock);
            if (_stopping) return;
            _tasksQ.push_back(TaskItem{-1, func, false});
            _taskEpoch.fetch_add(1, std::memory_order_relaxed);
        }
        _taskEpoch.notify_one();
    }

    // 定向投递到指定工作线程的普通任务
    void enqueueOnThread(size_t threadIndex, std::function<void()> func) {
        if (_workers.empty()) return;
        const size_t idx = threadIndex % _workers.size();
        {
            SmartLock::Guard guard(_lock);
            if (_stopping) return;
            _workers[idx]->directedTasks.push_back(TaskItem{-1, std::move(func), false});
            _taskEpoch.fetch_add(1, std::memory_order_relaxed);
        }
        _taskEpoch.notify_all();
    }

    // 执行阻塞型重 I/O 任务（免 co_await）：
    // 若在当前 BHGCDController 的工作线程内调用（例如在 enqueue 闭包中），协程与完成回调均绑定到该原发起线程；
    // 若在外部线程调用，则绑定到一个固定的工作线程，协程与 onComplete 均在该同一工作线程上执行。
    // blockingFn 会自动卸载到内部后台阻塞执行器运行，期间当前工作线程挂起并立即让出给同线程的其他任务或协程。
    //
    // Execute a blocking / heavy-I/O task without requiring co_await:
    // When called from a worker thread of this BHGCDController (e.g. inside an enqueue closure),
    // both the coroutine and onComplete are pinned to that exact issuing worker thread; when called
    // from an external thread, they are pinned to a single assigned worker thread.
    // blockingFn is offloaded to an internal background runner while the worker thread yields
    // immediately to other tasks or coroutines on the same thread.
    template <typename BlockingFn, typename OnComplete>
    void execBlocking(BlockingFn&& blockingFn, OnComplete&& onComplete) {
        if (_workers.empty()) return;
        const size_t idx = (_currentController == this)
            ? _currentWorkerIdx
            : (_nextBlockingWorker.fetch_add(1, std::memory_order_relaxed) % _workers.size());
        execBlockingOnThread(idx, std::forward<BlockingFn>(blockingFn), std::forward<OnComplete>(onComplete));
    }

    // 执行无完成回调的阻塞型重 I/O 任务（免 co_await）。
    // Execute a blocking / heavy-I/O task without a completion callback (no co_await required).
    template <typename BlockingFn>
    void execBlocking(BlockingFn&& blockingFn) {
        execBlocking(std::forward<BlockingFn>(blockingFn), []() {});
    }

    // 在指定工作线程上执行阻塞型重 I/O 任务（受该线程的协程并发上限约束），
    // 阻塞阶段自动卸载不占该线程，完成后自动切回该指定工作线程执行 onComplete(result)。
    //
    // Execute a blocking / heavy-I/O task pinned to a specific worker thread (bounded by that
    // thread's coroutine limit). The blocking work is offloaded so the thread remains free for
    // other tasks/coroutines, and onComplete(result) automatically resumes on the same thread.
    template <typename BlockingFn, typename OnComplete>
    void execBlockingOnThread(size_t threadIndex, BlockingFn&& blockingFn, OnComplete&& onComplete) {
        if (_workers.empty()) return;
        const size_t idx = threadIndex % _workers.size();
        ensureBlockingRunner();

        using ResultT = std::invoke_result_t<std::decay_t<BlockingFn>>;
        auto work = std::make_shared<std::decay_t<BlockingFn>>(std::forward<BlockingFn>(blockingFn));
        auto done = std::make_shared<std::decay_t<OnComplete>>(std::forward<OnComplete>(onComplete));

        auto factory = [this, idx, work = std::move(work), done = std::move(done)]() -> InternalCoro {
            return runBlockingCoro<ResultT>(this, _workers[idx].get(), work, done);
        };

        {
            SmartLock::Guard guard(_lock);
            if (_stopping) return;
            _workers[idx]->pendingCoros.push_back(std::move(factory));
            _taskEpoch.fetch_add(1, std::memory_order_relaxed);
        }
        _taskEpoch.notify_all();
    }

    // barrier 任务
    void enqueueBarrier(const std::function<void()>& func) {
        {
            SmartLock::Guard guard(_lock);
            if (_stopping) return;
            _tasksQ.push_back(TaskItem{-1, func, true});
            _taskEpoch.fetch_add(1, std::memory_order_relaxed);
        }
        _taskEpoch.notify_one();
    }

    // 派发组任务
    int getGroupId() {
        SmartLock::Guard guard(_lock);
        // 随机生成一个groupId
        int groupId = randomInt();
        size_t repeatCount = 0;
        while (_existGroups.count(groupId)) {
            groupId = randomInt();
            repeatCount++;
            if (repeatCount > 100) {
                // 获取groupId 失败
                return -1;
            }
        }
        // 添加一个存在的group
        _existGroups.insert(groupId);
        return groupId;
    }

    // 将一个任务添加到一个组
    void enqueueGroup(int groupId, const std::function<void()>& func) {
        bool wakeWorker = false;
        {
            SmartLock::Guard guard(_lock);
            if (_stopping) return;
            if (_existGroups.count(groupId) == 0) {
                // 不存在的groupId，作为普通任务入队。
                _tasksQ.push_back(TaskItem{-1, func, false});
                _taskEpoch.fetch_add(1, std::memory_order_relaxed);
                wakeWorker = true;
            } else if (_firedGroups.count(groupId) != 0) {
                // 这个组已经处于活跃状态，不能继续添加组任务，只能作为普通任务入队。
                _tasksQ.push_back(TaskItem{-1, func, false});
                _taskEpoch.fetch_add(1, std::memory_order_relaxed);
                wakeWorker = true;
            } else {
                // 暂存组任务，等待 fireGroup 后再进入工作队列。
                _pendingGroupTasks[groupId].push_back(func);
                ++_groupTaskCounts[groupId];
            }
        }
        if (wakeWorker) _taskEpoch.notify_one();
    }

    // 设置某一个组任务，完成后的回调
    void setCallbackForGroup(int groupId,
                             const std::function<void()>& func,
                             bool fireInstantly = true) {
        bool trigger = false;
        {
            SmartLock::Guard guard(_lock);
            if (_existGroups.count(groupId) != 0) {
                // 已经添加了group对应的任务，申请过groupId。
                _groupIdCallback[groupId] = func;
                auto countIt = _groupTaskCounts.find(groupId);
                if (fireInstantly && countIt != _groupTaskCounts.end() && countIt->second > 0) {
                    trigger = true;
                }
            }
        }
        // 锁外触发，避免重入组锁。
        if (trigger) fireGroup(groupId);
    }

    // 触发一个组任务开始工作
    bool fireGroup(int groupId) {
        bool active = false;
        bool wakeWorkers = false;
        {
            SmartLock::Guard guard(_lock);
            if (_stopping) return false;
            auto countIt = _groupTaskCounts.find(groupId);
            if (countIt == _groupTaskCounts.end() || countIt->second == 0) {
                return false;
            }
            active = true;
            if (_firedGroups.insert(groupId).second) {
                auto pending = _pendingGroupTasks.find(groupId);
                if (pending != _pendingGroupTasks.end()) {
                    for (auto& task : pending->second) {
                        _tasksQ.push_back(TaskItem{groupId, std::move(task), false});
                    }
                    _pendingGroupTasks.erase(pending);
                    _taskEpoch.fetch_add(1, std::memory_order_relaxed);
                    wakeWorkers = true;
                }
            }
        }
        if (wakeWorkers) _taskEpoch.notify_all();
        return active;
    }

private:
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

    struct WorkerState {
        explicit WorkerState(size_t limit) : maxCoroutines(limit > 0 ? limit : 1) {}
        size_t maxCoroutines = 1;
        size_t activeCoroutines = 0;
        std::deque<InternalCoro::Handle> readyCoros;
        std::deque<std::function<InternalCoro()>> pendingCoros;
        std::deque<TaskItem> directedTasks;
    };

    struct BlockingRunner {
        explicit BlockingRunner(size_t count) {
            if (count == 0) count = 1;
            poolThreads.reserve(count);
            for (size_t i = 0; i < count; ++i) {
                poolThreads.emplace_back([this]() { loop(); });
            }
        }
        ~BlockingRunner() { shutdown(); }
        void post(std::function<void()> fn) {
            {
                SmartLock::Guard guard(mu);
                if (stopping) return;
                jobs.push_back(std::move(fn));
                epoch.fetch_add(1, std::memory_order_relaxed);
            }
            epoch.notify_one();
        }
        void shutdown() noexcept {
            {
                SmartLock::Guard guard(mu);
                if (stopping) return;
                stopping = true;
                epoch.fetch_add(1, std::memory_order_relaxed);
            }
            epoch.notify_all();
            for (auto& t : poolThreads) {
                if (t.joinable()) t.join();
            }
            poolThreads.clear();
        }
        void loop() noexcept {
            for (;;) {
                std::function<void()> fn;
                {
                    SmartLock::Guard guard(mu);
                    if (jobs.empty()) {
                        if (stopping) return;
                        const auto obs = epoch.load(std::memory_order_relaxed);
                        guard.unlock();
                        epoch.wait(obs, std::memory_order_relaxed);
                        continue;
                    }
                    fn = std::move(jobs.front());
                    jobs.pop_front();
                }
                if (fn) {
                    try { fn(); } catch (...) {}
                }
            }
        }
        SmartLock mu;
        std::atomic<std::uint64_t> epoch{0};
        std::deque<std::function<void()>> jobs;
        bool stopping = false;
        std::vector<std::thread> poolThreads;
    };

    template <typename R>
    struct OffloadAwaitable {
        struct Empty {};
        using StorageT = std::conditional_t<std::is_void_v<R>, Empty, std::optional<R>>;

        BHGCDController& controller;
        WorkerState& worker;
        std::function<R()> fn;
        StorageT result{};

        bool await_ready() const noexcept { return false; }
        void await_suspend(InternalCoro::Handle h) {
            controller.postBlocking([this, h]() {
                try {
                    if constexpr (std::is_void_v<R>) {
                        fn();
                    } else {
                        result.emplace(fn());
                    }
                } catch (const std::exception& e) {
                    std::cerr << "BHGCD::BHGCDController blocking task failed: " << e.what() << '\n';
                } catch (...) {
                    std::cerr << "BHGCD::BHGCDController blocking task failed: unknown exception\n";
                }
                controller.resumeCoroutine(worker, h);
            });
        }
        auto await_resume() noexcept {
            if constexpr (!std::is_void_v<R>) {
                return std::move(result);
            }
        }
    };

    template <typename ResultT, typename WorkPtr, typename DonePtr>
    static InternalCoro runBlockingCoro(BHGCDController* self, WorkerState* worker,
                                        WorkPtr work, DonePtr done) {
        if constexpr (std::is_void_v<ResultT>) {
            co_await OffloadAwaitable<void>{*self, *worker, [work]() { (*work)(); }};
            runTaskSafely([done]() { (*done)(); });
        } else {
            auto result = co_await OffloadAwaitable<ResultT>{*self, *worker, [work]() { return (*work)(); }};
            if (result.has_value()) {
                runTaskSafely([done, val = std::move(*result)]() mutable { (*done)(std::move(val)); });
            }
        }
        co_return;
    }

    void ensureBlockingRunner() {
        SmartLock::Guard guard(_blockingInitLock);
        if (!_blockingRunner) {
            const size_t n = std::max<size_t>(2, std::thread::hardware_concurrency());
            _blockingRunner = std::make_unique<BlockingRunner>(n);
        }
    }

    void postBlocking(std::function<void()> fn) {
        _blockingRunner->post(std::move(fn));
    }

    void resumeCoroutine(WorkerState& worker, InternalCoro::Handle h) {
        {
            SmartLock::Guard guard(_lock);
            worker.readyCoros.push_back(h);
            _taskEpoch.fetch_add(1, std::memory_order_relaxed);
        }
        _taskEpoch.notify_all();
    }

    SmartLock _lock;
    // 只负责唤醒等待线程；共享状态的可见性由 _lock 的 acquire/release 保证。
    std::atomic<std::uint64_t> _taskEpoch{0};
    std::atomic<std::uint64_t> _normalDoneEpoch{0};
    std::deque<TaskItem> _tasksQ;
    bool _stopping = false;
    bool _barrierActive = false;
    std::size_t _activeNormal = 0;
    std::unordered_map<int, std::function<void()>> _groupIdCallback;
    std::unordered_map<int, uint32_t> _groupTaskCounts;
    std::unordered_map<int, std::vector<std::function<void()>>> _pendingGroupTasks;
    std::unordered_set<int> _existGroups;
    std::unordered_set<int> _firedGroups;
    std::vector<std::unique_ptr<WorkerState>> _workers;
    std::vector<std::thread> threads;
    SmartLock _blockingInitLock;
    std::unique_ptr<BlockingRunner> _blockingRunner;
    std::atomic<size_t> _nextBlockingWorker{0};
    inline static thread_local BHGCDController* _currentController = nullptr;
    inline static thread_local size_t _currentWorkerIdx = 0;
    const ThreadPriority poolPriority;

    static void runTaskSafely(const std::function<void()>& func) {
        if (!func) return;
        try {
            func();
        } catch (const std::exception& error) {
            std::cerr << "BHGCD::BHGCDController task failed: " << error.what() << '\n';
        } catch (...) {
            std::cerr << "BHGCD::BHGCDController task failed: unknown exception\n";
        }
    }

    void startThreadsUniform(size_t count, size_t coroutinesPerThread) {
        if (count == 0) count = 1;
        if (coroutinesPerThread == 0) coroutinesPerThread = 1;
        _workers.reserve(count);
        threads.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            _workers.push_back(std::make_unique<WorkerState>(coroutinesPerThread));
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
            _workers.push_back(std::make_unique<WorkerState>(coroutineLimits[i] ? coroutineLimits[i] : 1));
        }
        for (size_t i = 0; i < count; ++i) {
            threads.emplace_back([this, i]() { workLoop(i); });
            BHGCD::setThreadPriority(threads.back(), poolPriority);
        }
    }

    void stop() {
        if (_blockingRunner) {
            _blockingRunner->shutdown();
        }
        {
            SmartLock::Guard guard(_lock);
            if (!_stopping) {
                _stopping = true;
            }
            _taskEpoch.fetch_add(1, std::memory_order_relaxed);
            _normalDoneEpoch.fetch_add(1, std::memory_order_relaxed);
        }
        _taskEpoch.notify_all();
        _normalDoneEpoch.notify_all();
        for (auto& t : threads) {
            if (t.joinable()) t.join();
        }
        threads.clear();
        for (auto& w : _workers) {
            while (!w->readyCoros.empty()) {
                auto h = w->readyCoros.front();
                w->readyCoros.pop_front();
                if (h) h.destroy();
            }
            w->pendingCoros.clear();
            w->directedTasks.clear();
        }
    }

    std::function<void()> finishGroupTask(int groupId) {
        std::function<void()> callback;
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
            _groupTaskCounts.erase(countIt);
            _existGroups.erase(groupId);
            _firedGroups.erase(groupId);
            _pendingGroupTasks.erase(groupId);
        }
        return callback;
    }

    void workLoop(size_t workerIdx) {
        struct CurrentWorkerGuard {
            BHGCDController* prevController;
            size_t prevIdx;
            CurrentWorkerGuard(BHGCDController* self, size_t idx) noexcept
                : prevController(_currentController), prevIdx(_currentWorkerIdx) {
                _currentController = self;
                _currentWorkerIdx = idx;
            }
            ~CurrentWorkerGuard() noexcept {
                _currentController = prevController;
                _currentWorkerIdx = prevIdx;
            }
        } workerGuard(this, workerIdx);

        auto& self = *_workers[workerIdx];
        for (;;) {
            TaskItem task;
            InternalCoro::Handle coroToResume{};
            std::function<InternalCoro()> coroToStart;
            bool barrier = false;
            bool haveWork = false;

            // 优先恢复本线程已就绪协程，其次在未达本线程协程上限时启动新协程，
            // 再执行本线程定向任务或全局任务队列。
            for (;;) {
                std::uint64_t observed = 0;
                {
                    SmartLock::Guard guard(_lock);
                    if (_stopping && self.readyCoros.empty()) return;
                    if (!self.readyCoros.empty()) {
                        coroToResume = self.readyCoros.front();
                        self.readyCoros.pop_front();
                        haveWork = true;
                        break;
                    }
                    if (!_stopping && !self.pendingCoros.empty() &&
                        self.activeCoroutines < self.maxCoroutines) {
                        coroToStart = std::move(self.pendingCoros.front());
                        self.pendingCoros.pop_front();
                        ++self.activeCoroutines;
                        haveWork = true;
                        break;
                    }
                    if (!_stopping && !_barrierActive && !self.directedTasks.empty()) {
                        task = std::move(self.directedTasks.front());
                        self.directedTasks.pop_front();
                        ++_activeNormal;
                        haveWork = true;
                        break;
                    }
                    if (!_stopping && !_barrierActive && !_tasksQ.empty()) {
                        task = std::move(_tasksQ.front());
                        _tasksQ.pop_front();
                        if (task.isBarrier) {
                            _barrierActive = true;
                            barrier = true;
                        } else {
                            ++_activeNormal;
                        }
                        haveWork = true;
                        break;
                    }
                    observed = _taskEpoch.load(std::memory_order_relaxed);
                }
                _taskEpoch.wait(observed, std::memory_order_relaxed);
            }
            if (!haveWork) continue;

            if (coroToStart) {
                InternalCoro created = coroToStart();
                coroToResume = created.release();
            }

            if (coroToResume) {
                coroToResume.resume();
                if (coroToResume.done()) {
                    coroToResume.destroy();
                    SmartLock::Guard guard(_lock);
                    if (self.activeCoroutines > 0) --self.activeCoroutines;
                    if (!self.pendingCoros.empty()) {
                        _taskEpoch.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                continue;
            }

            if (barrier) {
                // 等待屏障之前已经出队的普通任务全部完成。
                bool stoppingEarly = false;
                for (;;) {
                    std::uint64_t observed = 0;
                    bool ready = false;
                    {
                        SmartLock::Guard guard(_lock);
                        if (_stopping) {
                            stoppingEarly = true;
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
                if (stoppingEarly) {
                    {
                        SmartLock::Guard guard(_lock);
                        _barrierActive = false;
                        _taskEpoch.fetch_add(1, std::memory_order_relaxed);
                    }
                    _taskEpoch.notify_all();
                    return;
                }
                runTaskSafely(task.func);
                {
                    SmartLock::Guard guard(_lock);
                    _barrierActive = false;
                    _taskEpoch.fetch_add(1, std::memory_order_relaxed);
                }
                _taskEpoch.notify_all();
                continue;
            }

            runTaskSafely(task.func);
            std::function<void()> callback;
            if (task.groupID >= 0) {
                callback = finishGroupTask(task.groupID);
            }
            if (callback) {
                runTaskSafely(callback);
            }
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
