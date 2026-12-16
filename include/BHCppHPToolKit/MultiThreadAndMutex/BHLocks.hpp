// SPDX-License-Identifier: MIT
// Extracted from BHCppHPToolKit MultiThreadAndMutex/BHSync.hpp.
#ifndef BHCPPHPTOOLKIT_BHLOCKS_HPP
#define BHCPPHPTOOLKIT_BHLOCKS_HPP

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

template <typename T>
inline T wrap20(T value) {
    return value & 0xFFFFFu; // 0xFFFF = 65535
}

template <typename T>
inline T wrap16(T value) {
    return value & 0xFFFFu; // 0xFFFF = 65535
}

template <typename T>
inline T wrap12(T value) {
    return value & 0xFFFu; // 0xFFF = 4095
}

template <typename T>
inline T wrap8(T value) {
    return value & 0xFFu; // 0xFF = 255
}

// ================= SpinLockBase 自旋锁基类 =================
template<typename Derived>
class SpinLockBase {

protected:
    std::atomic<bool> flag;  // 原子标志位 / Atomic flag

    uint32_t _maxSpinCount;  // 自旋次数 / Spin count
    uint32_t _maxYieldCount;  // 让出CPU次数 / Yield count
    uint32_t _sleepMicros;  // 休眠微秒数 / Sleep microseconds
    bool _needSleep;

    void spinLockLoop() {
        uint32_t spins = 0, yields = 0;  // 当前自旋和让出计数 / Current spin and yield counters
        uint32_t actualSleepMicros = 0;

        while (true) {
            // 尝试获得锁 / Try to acquire lock
            bool expected = false;
            if (flag.compare_exchange_weak(expected, true, std::memory_order_acquire, std::memory_order_relaxed)) {
                return;
            }

            // 自旋 / Spin
            if (++spins < _maxSpinCount)
                continue;

            // 自旋次数过多 让出CPU / If spinned to many circles,then Yield CPU
            if (++yields < _maxYieldCount) {
                std::this_thread::yield();
                continue;
            }

            if (_needSleep) {
                actualSleepMicros += _sleepMicros;
                actualSleepMicros = wrap16(actualSleepMicros);

                // 循环等待次数实在太多，微休眠 / If loop ran to many time,sleep briefly.
                std::this_thread::sleep_for(std::chrono::microseconds(actualSleepMicros));
            }
        }
    }

public:
    SpinLockBase(bool needSleep = true, int spin = 5, int yield = 8, int sleep_us = 3)
        : flag(false), _maxSpinCount(spin), _maxYieldCount(yield), _sleepMicros(sleep_us), _needSleep(needSleep) {}

    void unlock() { flag.store(false, std::memory_order_release); }  // 解锁 / Unlock
};

// ================= SmartLock 普通智能自旋锁 =================
class SmartLock : public SpinLockBase<SmartLock> {
public:
    using SpinLockBase::SpinLockBase;  // 继承构造函数 / Inherit constructor

    void lock() { spinLockLoop(); }  // 上锁 / Lock

    class Guard {
    public:
        explicit Guard(SmartLock& lock) : lock_(&lock) { lock_->lock(); }
        ~Guard() { unlock(); }

        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;

        void unlock() noexcept {
            if (lock_) {
                lock_->unlock();
                lock_ = nullptr;
            }
        }

    private:
        SmartLock* lock_;
    };
};

// ================= RWSmartLock 智能自旋读写锁 / Intelligent Spin-Based Read-Write Lock =================
// Local fix: combine writer admission and reader count into one atomic word.
// The upstream check-then-increment allowed a reader to enter after a writer.
class RWSmartLock : public SpinLockBase<RWSmartLock> {
    static constexpr uint32_t WRITER = uint32_t{1} << 31;
    std::atomic<uint32_t> state{0};
    void backoff(uint32_t& attempts) const {
        if (++attempts < _maxSpinCount) return;
        if (attempts < _maxSpinCount + _maxYieldCount) { std::this_thread::yield(); return; }
        if (_needSleep) std::this_thread::sleep_for(std::chrono::microseconds(_sleepMicros));
        else std::this_thread::yield();
    }
public:
    using SpinLockBase::SpinLockBase;
    void readLock() {
        uint32_t attempts = 0;
        for (;;) {
            uint32_t current = state.load(std::memory_order_relaxed);
            if (!(current & WRITER) && current < WRITER - 1 &&
                state.compare_exchange_weak(current, current + 1,
                    std::memory_order_acquire, std::memory_order_relaxed)) return;
            backoff(attempts);
        }
    }
    void readUnlock() { state.fetch_sub(1, std::memory_order_release); }
    void writeLock() {
        uint32_t attempts = 0;
        for (;;) {
            uint32_t current = state.load(std::memory_order_relaxed);
            if (!(current & WRITER) && state.compare_exchange_weak(current, current | WRITER,
                std::memory_order_acq_rel, std::memory_order_relaxed)) break;
            backoff(attempts);
        }
        attempts = 0;
        while ((state.load(std::memory_order_acquire) & ~WRITER) != 0) backoff(attempts);
    }
    void writeUnlock() { state.fetch_and(~WRITER, std::memory_order_release); }
};

// ================= RecursiveSmartLock 递归自旋锁 =================
// 不会阻塞住进入触发上锁的线程 It will not block the thread that enters the critical section and triggers the locking mechanism.
class RecursiveSmartLock : public SpinLockBase<RecursiveSmartLock> {
    // 锁拥有者线程ID，使用原子访问避免线程间的数据竞争
    // Owner thread ID; atomic access avoids data races between threads.
    std::atomic<std::thread::id> owner{std::thread::id{}};
    // 仅由当前持锁线程访问，锁通过 SpinLockBase 的 release/acquire 交接。
    // Accessed only by the owning thread; ownership is handed over through SpinLockBase.
    uint32_t recursionDepth = 0;
public:
    // 继承构造函数 / Inherit constructor
    using SpinLockBase::SpinLockBase;

    void lock() {
        const auto this_id = std::this_thread::get_id();
        // 如果当前线程已持有锁，则增加递归计数，避免当前线程被阻塞
        // Return immediately when the same thread already holds the lock.
        if (owner.load(std::memory_order_acquire) == this_id) {
            ++recursionDepth;
            return;
        }
        // 自旋获取锁 / Spin to acquire lock
        spinLockLoop();
        recursionDepth = 1;
        // 设置锁拥有者 / Set owner
        owner.store(this_id, std::memory_order_release);
    }

    void unlock() {
        const auto this_id = std::this_thread::get_id();
        // 只有拥有者才能解锁 / Only owner can unlock
        if (owner.load(std::memory_order_acquire) != this_id) {
            return;
        }
        if (--recursionDepth > 0) {
            return;
        }
        owner.store(std::thread::id{}, std::memory_order_release);
        SpinLockBase::unlock();  // 释放锁 / Unlock base
    }
};

#endif  // BHCPPHPTOOLKIT_BHLOCKS_HPP
