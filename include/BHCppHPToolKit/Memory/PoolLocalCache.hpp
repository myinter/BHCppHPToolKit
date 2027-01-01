// SPDX-License-Identifier: MIT
#pragma once

#include <BHCppHPToolKit/MultiThreadAndMutex/BHLocks.hpp>
#include "PoolThreadContext.hpp"
#include "../MultiThreadAndMutex/BHLocks.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <type_traits>

namespace bh_pool::detail {

// Each reserved slot owns one reference to Owner, including slots in flight.
// Closing a thread detaches its queues; later releases return to the shared
// pool. No remote producer ever writes the owner's local stacks.
template<class Tag, class Token, std::size_t Keys>
class PoolLocalCache {
    static_assert(std::is_trivially_copyable_v<Token>);
public:
    static constexpr std::size_t capacity = 32;
    static constexpr std::size_t batch = 8;
    static constexpr std::size_t remoteCapacity = 64;
    using Return = void (*)(void*, Token) noexcept;
    struct Entry { Token token{}; std::size_t key = 0; };
    struct alignas(128) Owner {
        Owner(void* p, Return r, std::size_t locality) : pool(p), giveBack(r), shard(locality) {}
        void* const pool;
        const Return giveBack;
        const std::size_t shard;
        std::atomic<std::size_t> refs{1}; // thread reference plus reserved slots
        std::array<std::array<Token, capacity>, Keys> local{};
        std::array<std::size_t, Keys> counts{};
        // Keep producer metadata together, away from the owner's hot counts.
        // No pool operation or destructor runs inside this short critical section.
        alignas(128) SmartLock remoteLock;
        std::size_t remoteCount = 0;
        bool closed = false;
        std::array<Entry, remoteCapacity> remote{};
    };

    static Owner* current() noexcept { return active_; }

    static Owner* owner(void* pool, Return giveBack, std::size_t shard) {
        if (destroyed_) return nullptr;
        if (active_ && active_->pool != pool) return nullptr;
        if (active_ && active_->shard != shard) close();
        if (active_) return active_;
        // The holder is created only on allocation, never on a remote release.
        holder_.touch();
        active_ = new Owner(pool, giveBack, shard);
        return active_;
    }

    static bool pop(Owner* o, std::size_t key, Token& token) noexcept {
        if (!o->counts[key]) drain(o);
        if (!o->counts[key]) return false;
        token = o->local[key][--o->counts[key]];
        return true;
    }

    // Called after obtaining a slot from the shared shard and attaching its
    // owner metadata. Only the owner thread accesses the local stack.
    static void reserve(Owner* o, std::size_t key, Token token) noexcept {
        o->refs.fetch_add(1, std::memory_order_relaxed);
        o->local[key][o->counts[key]++] = token;
    }

    static void recycle(Owner* o, std::size_t key, Token token) noexcept {
        if (active_ == o) {
            if (o->counts[key] == capacity) {
                for (std::size_t i = 0; i < batch; ++i)
                    release(o, o->local[key][--o->counts[key]]);
            }
            o->local[key][o->counts[key]++] = token;
            return;
        }
        // Another thread can run on the same CPU shard, or a former owner
        // can have closed its cache. Return directly under the shard's lock
        // instead of sending the slot through a remote queue.
        const auto& context = poolThreadContext();
        if (context.bound && context.localShardId == o->shard) {
            release(o, token);
            return;
        }
        {
            SmartLock::Guard lock(o->remoteLock);
            if (!o->closed && o->remoteCount < remoteCapacity) {
                o->remote[o->remoteCount++] = {token, key};
                return;
            }
        }
        // Closed owner or full queue: synchronously return to the shard.
        release(o, token);
    }

    static void flushCurrent(void* pool = nullptr) noexcept {
        if (active_ && (!pool || active_->pool == pool)) close();
    }

private:
    static void drop(Owner* o) noexcept {
        if (o->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete o;
    }
    static void release(Owner* o, Token token) noexcept {
        o->giveBack(o->pool, token);
        drop(o);
    }
    static void drain(Owner* o) noexcept {
        SmartLock::UniqueLock lock(o->remoteLock);
        const auto n = o->remoteCount;
        if (!n) return;
        // A short burst for one size class fits directly on the local stack.
        // Bound work under the producer lock and never call giveBack under it.
        if (n <= batch) {
            const auto key = o->remote[0].key;
            auto& count = o->counts[key];
            if (count + n <= capacity) {
                std::size_t i = 0;
                while (i < n && o->remote[i].key == key) {
                    o->local[key][count + i] = o->remote[i].token;
                    ++i;
                }
                if (i == n) {
                    count += n;
                    o->remoteCount = 0;
                    return;
                }
            }
        }
        drainSlow(o, n, std::move(lock));
    }
    static void drainSlow(Owner* o, std::size_t n, SmartLock::UniqueLock lock) noexcept {
        std::array<Entry, remoteCapacity> entries;
        std::copy_n(o->remote.begin(), n, entries.begin());
        o->remoteCount = 0;
        lock.unlock();
        for (std::size_t i = 0; i < n; ++i) {
            auto& count = o->counts[entries[i].key];
            if (count < capacity) o->local[entries[i].key][count++] = entries[i].token;
            else release(o, entries[i].token);
        }
    }
    static void close() noexcept {
        Owner* o = active_;
        active_ = nullptr;
        {
            SmartLock::Guard lock(o->remoteLock);
            o->closed = true;
        }
        drain(o);
        for (std::size_t key = 0; key < Keys; ++key)
            while (o->counts[key]) release(o, o->local[key][--o->counts[key]]);
        drop(o);
    }
    struct Holder {
        PoolThreadCleanup cleanup{[]() noexcept { flushCurrent(); }, nullptr};
        Holder() noexcept { addPoolThreadCleanup(&cleanup); }
        void touch() const noexcept {}
        ~Holder() {
            removePoolThreadCleanup(&cleanup);
            destroyed_ = true;
            if (active_) close();
        }
    };
    inline static thread_local Owner* active_ = nullptr;
    inline static thread_local bool destroyed_ = false;
    inline static thread_local Holder holder_;
};

} // namespace bh_pool::detail
