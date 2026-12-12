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
 *   - BHGCDController   : 基于 SmartLock + atomic 的队列任务式线程池管理器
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
#include <atomic>
#include <thread>
#include <vector>
#include <queue>
#include <functional>
#include <chrono>
#include <iostream>
#include "BHLocks.hpp"
#include "../HPContainer/PooledHashMap.hpp"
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
                             uint32_t maxYield = 3) :count(init),_maxRepeatCount(maxRepeat),_maxYieldCount(maxYield),_sleepMicroseconds(3) {}  // 构造函数 / Constructor

    // 释放n个资源 / Release n resources
    void release(int n = 1) {
        count.fetch_add(n, std::memory_order_release);
    }

    // 获取资源 / Acquire resource
    void acquire(int n = 1) {

        uint32_t repeatCount = 0,yieldCount = 0,actualSleepMicroseconds = 0;

        while (true) {
            // 读取当前计数 / Load current count

            int expected = count.load(std::memory_order_acquire);
            if (expected > 0 && count.compare_exchange_weak(expected, expected - n,
                                                          std::memory_order_acq_rel)) {
                // 尝试减n成功则返回 / Try decrement and return if successful
                // 清空等待计数计数 / Clear count for waiting
                return;
            }

            if (repeatCount < _maxRepeatCount) {
                repeatCount++;
                continue;
            }

            if (yieldCount < _maxRepeatCount) {
                yieldCount++;
                std::this_thread::yield();  // 失败则让出CPU / Yield CPU
                continue;
            }

            actualSleepMicroseconds += _sleepMicroseconds;
            actualSleepMicroseconds = wrap16(actualSleepMicroseconds);
            std::this_thread::sleep_for(std::chrono::microseconds(actualSleepMicroseconds));

        }
    }

};

// ================= ThreadPriority 线程优先级枚举 =================
// 线程优先级 / Thread priorities
typedef multi_platforms::ThreadPriority ThreadPriority;

inline void setThreadPriority(std::thread &t, ThreadPriority p) {
    multi_platforms::setThreadPriority(t, p);
}

// ================= BHGCDController 线程池 with non-blocking Barrier =================

namespace BHGCD {

typedef multi_platforms::ThreadPriority ThreadPriority;

inline void setThreadPriority(std::thread &t, ThreadPriority p) {
    multi_platforms::setThreadPriority(t, p);
}

class BHGCDController {
public:
    explicit BHGCDController(size_t threadCount = std::thread::hardware_concurrency(),
                             ThreadPriority priority = ThreadPriority::Normal)
        : stopFlag(false),
          barrierActive(false),
          poolPriority(priority) {
        startThreads(threadCount);
    }

    ~BHGCDController() { stop(); }

    // 普通任务
    void enqueue(const std::function<void()>& func) {
        TaskItem task{-1,std::move(func), false};
        _tasksLock.lock();
        _tasksQ.emplace(task);
        _tasksLock.unlock();
        _tasksSem.release();
    }

    // barrier 任务
    void enqueueBarrier(const std::function<void()>& func) {
        TaskItem task{-1,std::move(func), true};
        _tasksLock.lock();
        _tasksQ.emplace(task);
        _tasksLock.unlock();
        _tasksSem.release();
    }

    // 派发组任务
    int getGroupId() {
        // 随机生成一个groupId
        _groupOptLock.lock();

        int groupId = randomInt();

        size_t repeatCount = 0;
        while (_existGroups.count(groupId)) {
            groupId = randomInt();
            repeatCount++;
            if (repeatCount > 100) {
                // 获取groupId 失败
                _groupOptLock.unlock();
                return -1;
            }
        }

        // 添加一个存在的group
        _existGroups.insert(groupId);

        _groupOptLock.unlock();
        return groupId;
    }

    // 将一个任务添加到一个组
    void enqueueGroup(int groupId,const std::function<void()>& func) {

        _groupOptLock.lock();

        if (_existGroups.count(groupId) == 0) {
            // 不存在的groupId，作为普通任务入队。
            enqueue(func);
            _groupOptLock.unlock();
            return;
        }

        if (_activeGroups.find(groupId) != _activeGroups.end()) {
            // 这个组处于活跃状态，已经在进行执行，不能入队，只能作为普通任务入队
            enqueue(func);
            _groupOptLock.unlock();
            return;
        }

        // 增加一个组的活跃任务数量
        _groupActiveTaskCount[groupId]++;

        _groupOptLock.unlock();

        // 添加组任务
        TaskItem task{groupId, std::move(func), false};
        _tasksLock.lock();
        _tasksQ.emplace(task);
        _tasksLock.unlock();
        _tasksSem.release();
    }

    // 设置某一个组任务，完成后的回调
    void setCallbackForGroup(int groupId,
                             const std::function<void()>& func ,
                             bool fireInstantly = true) {
        _groupOptLock.lock();
        if (_existGroups.find(groupId) != _existGroups.end()) {
            // 已经添加了group对应的任务，申请过groupId。
            _groupIdCallback[groupId] = std::move(func);
            if (fireInstantly && _groupActiveTaskCount[groupId] > 0) {
                // 让这个任务跑起来。
                fireGroup(groupId);
            }
        }
        _groupOptLock.unlock();

    }

    // 触发一个组任务开始工作
    bool fireGroup(int groupId) {
        _groupOptLock.lock();
        if (_groupActiveTaskCount[groupId] > 0) {
            // 已经添加了group对应的任务。将当前groupId 设置为活跃，可以执行。
            _activeGroups.insert(groupId);
            _groupOptLock.unlock();
            return true;
        }
        _groupOptLock.unlock();
        return false;
    }

private:
    struct TaskItem {
        TaskItem() : groupID(-1), isBarrier(false) {}
        TaskItem(int gid, const std::function<void()>& fn, bool barrier)
            : groupID(gid), func(fn), isBarrier(barrier) {}

        int groupID;
        std::function<void()> func;
        bool isBarrier;
    };

    SmartLock _groupOptLock;
    BlockMemPool _groupPool;
    PooledHashMap<int, std::function<void()>> _groupIdCallback{_groupPool};
    PooledHashMap<int, uint32_t> _groupActiveTaskCount{_groupPool};
    std::unordered_set<int> _existGroups;
    std::unordered_set<int> _activeGroups;

    std::vector<std::thread> threads;
    SmartLock _tasksLock;
    std::atomic<bool> stopFlag;

    std::queue<TaskItem> _tasksQ;
    std::atomic<bool> barrierActive;  // barrier 正在执行
    std::atomic<int> normalTaskCount;  // normal task 正在执行

    // 用于workers 获取任务的信号量 / Semaphore used by workers to obtain tasks
    AtomicSemaphore _tasksSem;

    const ThreadPriority poolPriority;

    void startThreads(size_t count) {
        for (size_t i = 0; i < count; ++i) {
            threads.emplace_back([this]() { workLoop(); });
            BHGCD::setThreadPriority(threads.back(), poolPriority);
        }
    }

    void stop() {
        stopFlag.store(true);
        _tasksSem.release((int)threads.size());
        for (auto &t : threads)
            if (t.joinable()) t.join();
        threads.clear();
    }

    inline void excueteGroupTask(TaskItem &task) {

        int groupId = task.groupID;
        uint32_t yieldCount = 0;
        int sleepMicroseconds = 3;

        // 只有当前groupId 处于活跃状态才执行，否则一直阻塞。
        while (_activeGroups.find(groupId) == _activeGroups.end()) {
            if (yieldCount > 15) {
                sleepMicroseconds = std::max(3,sleepMicroseconds);
                sleepMicroseconds += sleepMicroseconds;
                sleepMicroseconds = wrap20(sleepMicroseconds);
                std::this_thread::sleep_for(std::chrono::microseconds(sleepMicroseconds));
                yieldCount = 0;
                continue;
            }
            std::this_thread::yield();
            yieldCount++;
        }

        // 执行任务
        task.func();

        // 修改当前group的相关信息

        _groupOptLock.lock();

        _groupActiveTaskCount[groupId]--;

        if (_groupActiveTaskCount[groupId] == 0) {
            // 当前组的任务执行完毕的情况下。
            // 执行当前组的回调
            if (_groupIdCallback.find(groupId) != _groupIdCallback.end()) {
                _groupIdCallback[groupId]();
            }
            // 清空当前任务的相关计数
            eraseRecordForGroupId(groupId);
        }

        _groupOptLock.unlock();
    }

    inline void eraseRecordForGroupId(int groupId) {
        _groupActiveTaskCount.erase(groupId);
        _groupIdCallback.erase(groupId);
        _existGroups.erase(groupId);
        _activeGroups.erase(groupId);
    }

#define WORKER_MAX_YIELD_COUNT 100
    
    void workLoop() {

        uint32_t yieldCount = 0, sleepMicrosecons = 0;

        while (!stopFlag.load()) {

            // 确保没有正在运行的格栅任务 Ensure there is no running barrier tasks

            if (barrierActive.load(std::memory_order_acquire) == false) {

                _tasksSem.acquire(); // 等待任务 Waiting for a task
                if (stopFlag.load(std::memory_order_acquire)) {
                    break;
                }

                _tasksLock.lock();
                if (_tasksQ.empty()) {
                    _tasksLock.unlock();
                    if (stopFlag.load(std::memory_order_acquire)) {
                        break;
                    }
                    continue;
                }

                TaskItem &task = _tasksQ.front();
                std::function<void()> taskFunc = std::move(task.func);
                _tasksQ.pop();
                _tasksLock.unlock();

                // Reset yield count
                yieldCount = 0;

                // barrier / normal
                if (task.isBarrier) {
                    barrierActive.store(true); // 阻止其他线程取任务
                    while (normalTaskCount.load(std::memory_order_acquire) != 0) {
                        std::this_thread::yield();
                    }
                    taskFunc(); // 立即执行 barrier
                    barrierActive.store(false); // barrier 完成，允许其他任务继续
                    continue;
                } else {
                    normalTaskCount.fetch_add(1, std::memory_order_release);
                    if (task.groupID >= 0) {
                        // 是一个组任务。
                        excueteGroupTask(task);
                    } else {
                        taskFunc(); // 立即执行普通任务
                    }
                    normalTaskCount.fetch_sub(1, std::memory_order_release);
                    continue;
                }

            } else {
                if (yieldCount > WORKER_MAX_YIELD_COUNT) {
                    // 没有执行任务的情况下，让出cpu次数太多，则进入休眠，避免浪费CPU资源
                    // If the count of yield is too high without performing any tasks, the worker will enter sleep mode to avoid wasting CPU resources.
                    sleepMicrosecons += 10;
                    sleepMicrosecons = wrap8(sleepMicrosecons);
                    std::this_thread::sleep_for(std::chrono::microseconds(sleepMicrosecons));
                    continue;
                }
                yieldCount++;
                std::this_thread::yield(); // 队列为空或 barrier 阻塞时让出 CPU / Yield the CPU when the queue is empty or the barrier is blocked.
            }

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
