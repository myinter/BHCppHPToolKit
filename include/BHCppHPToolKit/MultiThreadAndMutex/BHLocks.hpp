// SPDX-License-Identifier: MIT
// Extracted from BHCppHPToolKit MultiThreadAndMutex/BHSync.hpp.
#ifndef BHCPPHPTOOLKIT_BHLOCKS_HPP
#define BHCPPHPTOOLKIT_BHLOCKS_HPP

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <utility>
#include <cerrno>
#include <climits>
#if defined(__linux__)
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#elif defined(__APPLE__) && __has_include(<os/os_sync_wait_on_address.h>)
#include <os/os_sync_wait_on_address.h>
#endif

namespace bh_lock_detail {
inline void cpuPause() noexcept {
#if (defined(__x86_64__) || defined(__i386__)) && (defined(__GNUC__) || defined(__clang__))
    __builtin_ia32_pause();
#elif defined(__aarch64__) && (defined(__GNUC__) || defined(__clang__))
    asm volatile("yield" ::: "memory");
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    _mm_pause();
#endif
}

// 原生地址等待/唤醒原语：Linux futex / Darwin os_sync_wait_on_address。
// 直接挂起线程，避免 std::atomic::wait 在 libc++ 上的轮询退避开销，
// 也避免自旋锁用 sleep_for 微睡眠轮询导致的唤醒延迟。
inline void waitAddress(std::atomic<std::uint32_t>* word, std::uint32_t expected) noexcept {
    if (word->load(std::memory_order_acquire) != expected) return;
#if defined(__linux__)
    ::syscall(SYS_futex, word, FUTEX_WAIT_PRIVATE, expected, nullptr, nullptr, 0);
#elif defined(__APPLE__) && __has_include(<os/os_sync_wait_on_address.h>)
    if (__builtin_available(macOS 14.4, iOS 17.4, tvOS 17.4, watchOS 10.4, *)) {
        if (os_sync_wait_on_address(word, expected, sizeof(std::uint32_t),
                                    OS_SYNC_WAIT_ON_ADDRESS_NONE) >= 0)
            return;
        if (errno == EINTR || errno == EFAULT) return; // 调用方会重检状态并重试
        return;
    }
    word->wait(expected, std::memory_order_acquire);
#else
    word->wait(expected, std::memory_order_acquire);
#endif
}

inline void wakeAddress(std::atomic<std::uint32_t>* word, bool all) noexcept {
#if defined(__linux__)
    ::syscall(SYS_futex, word, FUTEX_WAKE_PRIVATE, all ? INT_MAX : 1, nullptr, nullptr, 0);
#elif defined(__APPLE__) && __has_include(<os/os_sync_wait_on_address.h>)
    if (__builtin_available(macOS 14.4, iOS 17.4, tvOS 17.4, watchOS 10.4, *)) {
        if (all)
            os_sync_wake_by_address_all(word, sizeof(std::uint32_t), OS_SYNC_WAKE_BY_ADDRESS_NONE);
        else
            os_sync_wake_by_address_any(word, sizeof(std::uint32_t), OS_SYNC_WAKE_BY_ADDRESS_NONE);
        return;
    }
    if (all) word->notify_all(); else word->notify_one();
#else
    if (all) word->notify_all(); else word->notify_one();
#endif
}

inline void waitAddressTimed(std::atomic<std::uint32_t>* word, std::uint32_t expected,
                             std::chrono::nanoseconds timeout) noexcept {
    if (timeout.count() <= 0) return;
    if (word->load(std::memory_order_acquire) != expected) return;
    timeout = std::min(timeout,
                       std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::hours(1)));
#if defined(__linux__)
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(timeout);
    timespec ts{static_cast<time_t>(seconds.count()),
                static_cast<long>((timeout - seconds).count())};
    ::syscall(SYS_futex, word, FUTEX_WAIT_PRIVATE, expected, &ts, nullptr, 0);
#elif defined(__APPLE__) && __has_include(<os/os_sync_wait_on_address.h>)
    if (__builtin_available(macOS 14.4, iOS 17.4, tvOS 17.4, watchOS 10.4, *)) {
        os_sync_wait_on_address_with_timeout(word, expected, sizeof(std::uint32_t),
            OS_SYNC_WAIT_ON_ADDRESS_NONE, OS_CLOCK_MACH_ABSOLUTE_TIME,
            static_cast<std::uint64_t>(timeout.count()));
        return;
    }
    std::this_thread::sleep_for(std::min(timeout, std::chrono::nanoseconds(100000)));
#else
    std::this_thread::sleep_for(std::min(timeout, std::chrono::nanoseconds(100000)));
#endif
}
} // namespace bh_lock_detail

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
    static constexpr uint32_t kMaxSleepMicros = 500;

    static constexpr std::chrono::nanoseconds kDefaultSpinBudget{5000};
    static constexpr uint32_t kMaxSpinIters = 4096;

    // 锁状态字：0 未加锁，1 已加锁，2 已加锁且存在挂起等待者。
    // 单字节语义仍保持 4 字节对齐，可直接作为 futex / os_sync 等待地址。
    std::atomic<std::uint32_t> flag;  // 原子状态字 / Atomic state word

    uint32_t _maxSpinCount;  // 保留兼容（>0 表示启用自旋）/ Spin enable flag
    uint32_t _maxYieldCount;  // 兼容保留 / Kept for API compatibility
    uint32_t _sleepMicros;  // 兼容保留 / Kept for API compatibility
    bool _needSleep;

    void spinLockLoop() {
        // 按时间预算自旋（约 5 µs）→ 直接进入 futex / os_sync_wait_on_address，
        // 不再按次数自旋，也不再调用 sched_yield，避免跨 CPU 微架构差异和系统调用抖动。
        if (_maxSpinCount > 0) {
            const auto spinStart = std::chrono::steady_clock::now();
            for (uint32_t spins = 1; spins <= kMaxSpinIters; ++spins) {
                // TTAS: 先只读尝试，避免持续 RFO 缓存行争用
                if (!flag.load(std::memory_order_relaxed)) {
                    std::uint32_t expected = 0;
                    if (flag.compare_exchange_weak(expected, 1, std::memory_order_acquire, std::memory_order_relaxed)) {
                        return;
                    }
                }
                bh_lock_detail::cpuPause();
                if ((spins & 15u) == 0 &&
                    (std::chrono::steady_clock::now() - spinStart) >= kDefaultSpinBudget) {
                    break;
                }
            }
        }

        if (!_needSleep) {
            // 兼容 needSleep=false 的短临界区用法：继续自旋而不挂起。
            for (;;) {
                if (!flag.load(std::memory_order_relaxed)) {
                    std::uint32_t expected = 0;
                    if (flag.compare_exchange_weak(expected, 1, std::memory_order_acquire, std::memory_order_relaxed))
                        return;
                }
                bh_lock_detail::cpuPause();
            }
        }

        // 争用较重时直接在状态字上挂起（futex / os_sync_wait_on_address），
        // 由 unlock 唤醒，替代原来的 sleep_for 微睡眠轮询。
        // 先用 exchange(2) 标记有等待者：返回 0 表示锁已空闲并成功获取。
        for (;;) {
            if (flag.exchange(2, std::memory_order_acquire) == 0)
                return;
            bh_lock_detail::waitAddress(&flag, 2);
        }
    }

public:
    SpinLockBase(bool needSleep = true, int spin = 5, int yield = 8, int sleep_us = 3)
        : flag(0),
          _maxSpinCount(spin > 0 ? static_cast<uint32_t>(spin) : 0u),
          _maxYieldCount(yield > 0 ? static_cast<uint32_t>(yield) : 0u),
          _sleepMicros(sleep_us > 0 ? static_cast<uint32_t>(sleep_us) : 1u),
          _needSleep(needSleep) {}

    void unlock() {  // 解锁 / Unlock
        if (flag.fetch_sub(1, std::memory_order_release) != 1) {
            // 原状态为 2：存在等待者，清空状态并唤醒一个挂起线程。
            flag.store(0, std::memory_order_release);
            bh_lock_detail::wakeAddress(&flag, false);
        }
    }
};

// CompactSmartLock uses a 32-bit state word (same struct size inside 4-byte-aligned
// pool shards as the previous 1-byte bool + 3B padding) so it can block directly on
// futex / os_sync_wait_on_address instead of sched_yield + sleep_for polling.
class CompactSmartLock;
template<>
class SpinLockBase<CompactSmartLock> {
protected:
    static constexpr std::chrono::nanoseconds kSpinBudget{5000};
    static constexpr uint32_t kMaxSpinIters = 4096;
    std::atomic<std::uint32_t> flag{0};
    void spinLockLoop() noexcept {
        const auto spinStart = std::chrono::steady_clock::now();
        for (uint32_t spins = 1; spins <= kMaxSpinIters; ++spins) {
            if (!flag.load(std::memory_order_relaxed)) {
                std::uint32_t expected = 0;
                if (flag.compare_exchange_weak(expected, 1, std::memory_order_acquire,
                                               std::memory_order_relaxed)) return;
            }
            bh_lock_detail::cpuPause();
            if ((spins & 15u) == 0 &&
                (std::chrono::steady_clock::now() - spinStart) >= kSpinBudget) {
                break;
            }
        }
        for (;;) {
            if (flag.exchange(2, std::memory_order_acquire) == 0)
                return;
            bh_lock_detail::waitAddress(&flag, 2);
        }
    }
public:
    void unlock() noexcept {
        if (flag.fetch_sub(1, std::memory_order_release) != 1) {
            flag.store(0, std::memory_order_release);
            bh_lock_detail::wakeAddress(&flag, false);
        }
    }
};

class CompactSmartLock : public SpinLockBase<CompactSmartLock> {
public:
    void lock() noexcept { spinLockLoop(); }
    bool try_lock() noexcept {
        if (flag.load(std::memory_order_relaxed) != 0) return false;
        std::uint32_t expected = 0;
        return flag.compare_exchange_strong(expected, 1, std::memory_order_acquire,
                                            std::memory_order_relaxed);
    }
};

// ================= SmartLock 普通智能自旋锁 =================
class SmartLock : public SpinLockBase<SmartLock> {
public:
    using SpinLockBase::SpinLockBase;  // 继承构造函数 / Inherit constructor
    struct AdoptLock {};
    inline static constexpr AdoptLock adopt{};

    void lock() { spinLockLoop(); }  // 上锁 / Lock

    bool try_lock() noexcept {
        if (flag.load(std::memory_order_relaxed) != 0) return false;
        std::uint32_t expected = 0;
        return flag.compare_exchange_strong(expected, 1, std::memory_order_acquire,
                                           std::memory_order_relaxed);
    }

    class Guard {
    public:
        explicit Guard(SmartLock& lock) : lock_(&lock) { lock_->lock(); }
        Guard(SmartLock& lock, AdoptLock) noexcept : lock_(&lock) {}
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

    // Movable ownership for operations that temporarily release the lock.
    class UniqueLock {
    public:
        explicit UniqueLock(SmartLock& lock, bool acquire = true) : lock_(&lock) {
            if (acquire) this->lock();
        }
        ~UniqueLock() { if (held_) unlock(); }
        UniqueLock(const UniqueLock&) = delete;
        UniqueLock& operator=(const UniqueLock&) = delete;
        UniqueLock(UniqueLock&& other) noexcept
            : lock_(std::exchange(other.lock_, nullptr)), held_(std::exchange(other.held_, false)) {}
        UniqueLock& operator=(UniqueLock&& other) noexcept {
            if (this != &other) {
                if (held_) unlock();
                lock_ = std::exchange(other.lock_, nullptr);
                held_ = std::exchange(other.held_, false);
            }
            return *this;
        }
        void lock() { lock_->lock(); held_ = true; }
        bool try_lock() { held_ = lock_->try_lock(); return held_; }
        void unlock() noexcept { lock_->unlock(); held_ = false; }
        bool owns_lock() const noexcept { return held_; }
    private:
        SmartLock* lock_;
        bool held_ = false;
    };
};

// Predicate changes are protected by the same SmartLock as the waiter.
// The epoch prevents a notification between unlock and wait from being lost.
// 等待直接使用原生地址等待（futex / os_sync_wait_on_address），不经 libc++
// std::atomic::wait 的轮询退避；notify 仅在存在等待者时才发起系统调用。
class SmartCondition {
    // A 32-bit word can be waited on directly by futex and Darwin's address API.
    static_assert(sizeof(std::atomic<std::uint32_t>) == sizeof(std::uint32_t));
    std::atomic<std::uint32_t> epoch_{0};
    std::atomic<std::uint32_t> waiters_{0};

    void wake(bool all) noexcept {
        epoch_.fetch_add(1, std::memory_order_seq_cst);
        // Dekker 配对：等待者先登记 waiters_ 再检查 epoch_。
        if (waiters_.load(std::memory_order_seq_cst) == 0)
            return;
        bh_lock_detail::wakeAddress(&epoch_, all);
    }

    void waitForChange(std::uint32_t observed) noexcept {
        waiters_.fetch_add(1, std::memory_order_seq_cst);
        struct Registration {
            std::atomic<std::uint32_t>& count;
            ~Registration() { count.fetch_sub(1, std::memory_order_seq_cst); }
        } registration{waiters_};
        if (epoch_.load(std::memory_order_seq_cst) != observed) return;
        bh_lock_detail::waitAddress(&epoch_, observed);
    }

    void waitForChange(std::uint32_t observed, std::chrono::nanoseconds timeout) noexcept {
        if (timeout.count() <= 0) return;
        waiters_.fetch_add(1, std::memory_order_seq_cst);
        struct Registration {
            std::atomic<std::uint32_t>& count;
            ~Registration() { count.fetch_sub(1, std::memory_order_seq_cst); }
        } registration{waiters_};
        if (epoch_.load(std::memory_order_seq_cst) != observed) return;
        bh_lock_detail::waitAddressTimed(&epoch_, observed, timeout);
    }
public:
    void notify_one() noexcept { wake(false); }
    void notify_all() noexcept { wake(true); }

    // 需要外部互斥锁保护谓词的经典用法。
    template<class Predicate>
    void wait(SmartLock::UniqueLock& lock, Predicate ready) {
        for (;;) {
            const auto observed = epoch_.load(std::memory_order_acquire);
            if (ready()) return;
            lock.unlock();
            waitForChange(observed);
            lock.lock();
        }
    }
    // 无外部锁用法：谓词本身为原子变量/无共享可变状态时可直接等待，
    // 避免等待/唤醒路径上的锁争用。
    template<class Predicate>
    void wait(Predicate ready) {
        for (;;) {
            const auto observed = epoch_.load(std::memory_order_acquire);
            if (ready()) return;
            waitForChange(observed);
        }
    }
    template<class Clock, class Duration, class Predicate>
    bool wait_until(const std::chrono::time_point<Clock, Duration>& deadline, Predicate ready) {
        for (;;) {
            const auto observed = epoch_.load(std::memory_order_acquire);
            if (ready()) return true;
            const auto now = Clock::now();
            if (now >= deadline) return false;
            waitForChange(observed, std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now));
        }
    }
    template<class Predicate>
    bool wait_until(SmartLock::UniqueLock& lock,
                    const std::chrono::steady_clock::time_point& deadline, Predicate ready) {
        for (;;) {
            const auto observed = epoch_.load(std::memory_order_acquire);
            if (ready()) return true;
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) return false;
            lock.unlock();
            waitForChange(observed, std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now));
            lock.lock();
        }
    }
    template<class Clock, class Duration, class Predicate>
    bool wait_until(SmartLock::UniqueLock& lock,
                    const std::chrono::time_point<Clock, Duration>& deadline, Predicate ready) {
        for (;;) {
            const auto observed = epoch_.load(std::memory_order_acquire);
            if (ready()) return true;
            const auto now = Clock::now();
            if (now >= deadline) return false;
            lock.unlock();
            waitForChange(observed, std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now));
            lock.lock();
        }
    }
    template<class Rep, class Period>
    void wait_for(SmartLock::UniqueLock& lock, const std::chrono::duration<Rep, Period>& duration) {
        const auto observed = epoch_.load(std::memory_order_acquire);
        lock.unlock();
        const auto deadline = std::chrono::steady_clock::now() + duration;
        waitForChange(observed, std::chrono::duration_cast<std::chrono::nanoseconds>(
            deadline - std::chrono::steady_clock::now()));
        lock.lock();
    }
};

// Reusable rendezvous and one-shot countdown for worker coordination.
class SmartBarrier {
    SmartLock lock_;
    std::size_t parties_;
    std::size_t remaining_;
    std::atomic<std::uint64_t> generation_{0};
public:
    explicit SmartBarrier(std::size_t parties) : parties_(parties), remaining_(parties) {}
    void arrive_and_drop() {
        SmartLock::Guard guard(lock_);
        --parties_;
        if (--remaining_ == 0) {
            remaining_ = parties_;
            generation_.fetch_add(1, std::memory_order_release);
            generation_.notify_all();
        }
    }
    void arrive_and_wait() {
        std::uint64_t observed;
        {
            SmartLock::Guard guard(lock_);
            observed = generation_.load(std::memory_order_relaxed);
            if (--remaining_ == 0) {
                remaining_ = parties_;
                generation_.fetch_add(1, std::memory_order_release);
                generation_.notify_all();
                return;
            }
        }
        generation_.wait(observed, std::memory_order_acquire);
        // The final arrival has completed notification before we return.
        SmartLock::Guard guard(lock_);
    }
};

class SmartLatch {
    SmartLock lock_;
    std::size_t remaining_;
    std::atomic<bool> done_;
public:
    explicit SmartLatch(std::size_t count) : remaining_(count), done_(count == 0) {}
    void count_down() {
        SmartLock::Guard guard(lock_);
        if (remaining_ && --remaining_ == 0) {
            done_.store(true, std::memory_order_release);
            done_.notify_all();
        }
    }
    void wait() {
        done_.wait(false, std::memory_order_acquire);
        SmartLock::Guard guard(lock_);
    }
};

// ================= RWSmartLock 智能自旋读写锁 / Intelligent Spin-Based Read-Write Lock =================
// Local fix: combine writer admission and reader count into one atomic word,
// and avoid inheriting SpinLockBase::unlock() which would corrupt lock state.
class RWSmartLock {
    static constexpr uint32_t WRITER = uint32_t{1} << 31;
    std::atomic<uint32_t> state{0};
    uint32_t _maxSpinCount;
    uint32_t _maxYieldCount;
    uint32_t _sleepMicros;
    bool _needSleep;

    void backoff(uint32_t& attempts) const {
        if (attempts < _maxSpinCount) {
            ++attempts;
            bh_lock_detail::cpuPause();
            return;
        }
        if (attempts < _maxSpinCount + _maxYieldCount) {
            ++attempts;
            std::this_thread::yield();
            return;
        }
        if (_needSleep) std::this_thread::sleep_for(std::chrono::microseconds(_sleepMicros));
        else std::this_thread::yield();
    }
public:
    explicit RWSmartLock(bool needSleep = true, int spin = 5, int yield = 8, int sleep_us = 3)
        : _maxSpinCount(spin > 0 ? static_cast<uint32_t>(spin) : 0u),
          _maxYieldCount(yield > 0 ? static_cast<uint32_t>(yield) : 0u),
          _sleepMicros(sleep_us > 0 ? static_cast<uint32_t>(sleep_us) : 1u),
          _needSleep(needSleep) {}

    bool tryReadLock() noexcept {
        auto current = state.load(std::memory_order_relaxed);
        return !(current & WRITER) && current < WRITER - 1 &&
            state.compare_exchange_strong(current, current + 1,
                std::memory_order_acquire, std::memory_order_relaxed);
    }
    bool tryWriteLock() noexcept {
        uint32_t current = 0;
        return state.compare_exchange_strong(current, WRITER,
            std::memory_order_acquire, std::memory_order_relaxed);
    }

    void readLock() {
        uint32_t attempts = 0;
        for (;;) {
            uint32_t current = state.load(std::memory_order_relaxed);
            if (!(current & WRITER) && current < WRITER - 1) {
                if (state.compare_exchange_weak(current, current + 1,
                    std::memory_order_acquire, std::memory_order_relaxed)) return;
                bh_lock_detail::cpuPause();
                continue;
            }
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
    void writeUnlock() { state.store(0, std::memory_order_release); }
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
