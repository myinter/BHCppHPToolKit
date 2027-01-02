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
#include <cstring>

namespace bh_pool {
// Stack-only, thread-confined scope for bounded destruction loops. Each token
// already pins its owner. Never merge different owners, shards or pool types.
class RemoteFreeBatch {
    using Submit = void (*)(void*, const std::byte*, std::size_t) noexcept;
    inline static thread_local RemoteFreeBatch* active_ = nullptr;
    RemoteFreeBatch* previous_ = active_;
    void* owner_ = nullptr;
    Submit submit_ = nullptr;
    std::size_t count_ = 0;
    std::byte entries_[8 * 32];
public:
    RemoteFreeBatch() noexcept { active_ = this; }
    RemoteFreeBatch(const RemoteFreeBatch&) = delete;
    RemoteFreeBatch& operator=(const RemoteFreeBatch&) = delete;
    ~RemoteFreeBatch() { active_ = previous_; flush(); }
    static RemoteFreeBatch* current() noexcept { return active_; }
    void flush() noexcept {
        if (count_) submit_(owner_, entries_, std::exchange(count_, 0));
    }
    template<class Entry>
    void append(void* owner, Submit submit, const Entry& entry) noexcept {
        static_assert(sizeof(Entry) <= 32 && std::is_trivially_copyable_v<Entry>);
        if (count_ && (owner_ != owner || submit_ != submit)) flush();
        owner_ = owner;
        submit_ = submit;
        std::memcpy(entries_ + count_ * sizeof(Entry), &entry, sizeof(Entry));
        if (++count_ == 8) flush();
    }
};
} // namespace bh_pool

namespace bh_pool::detail {

// Each reserved slot owns one reference to Owner, including slots in flight.
// Closing a thread detaches its queues; later releases return to the shared
// pool. No remote producer ever writes the owner's local stacks.
template<class Tag, class Token, std::size_t Keys, std::size_t ObjectBytes = 0>
class PoolLocalCache {
    static_assert(std::is_trivially_copyable_v<Token>);
public:
    static constexpr std::size_t capacity = 64;
    static constexpr std::size_t batch = 8;
    static constexpr std::size_t remoteCapacity = 64;
    // Bound resident payload per large class, while retaining two bursts of
    // small objects. A multi-key block cache uses log2(bytes) as its key.
    static constexpr std::size_t limit(std::size_t key) noexcept {
        const auto bytes = ObjectBytes ? ObjectBytes : (std::size_t{1} << key);
        return bytes <= 256 ? 64 : bytes <= 2048 ? 32 :
               std::max<std::size_t>(1, 65536 / bytes);
    }
    static constexpr std::size_t refill(std::size_t key) noexcept {
        return std::min(batch, std::max<std::size_t>(1, limit(key) / 4));
    }
    using Return = void (*)(void*, Token) noexcept;
    struct Entry { Token token{}; std::size_t key = 0; };
    struct alignas(128) Owner {
        Owner(void* p, Return r, std::size_t locality) : pool(p), giveBack(r), shard(locality) {}
        void* const pool;
        const Return giveBack;
        const std::size_t shard;
        std::atomic<std::size_t> refs{1}; // thread reference plus reserved slots
        // Immutable offsets and limits avoid runtime size arithmetic on release.
        struct Layout {
            std::size_t offset[Keys]{};
            std::size_t maxCount[Keys]{};
            std::size_t slots = 0;
            constexpr Layout() {
                for (std::size_t k = 0; k < Keys; ++k) {
                    offset[k] = slots;
                    maxCount[k] = limit(k);
                    slots += maxCount[k];
                }
            }
        };
        inline static constexpr Layout layout{};
        std::array<std::size_t, Keys> counts{};
        std::array<Token, layout.slots> storage{};
        Token* stack(std::size_t key) noexcept { return storage.data() + layout.offset[key]; }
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
        if (!o->counts[key]) drain(o, key);
        if (!o->counts[key]) return false;
        token = o->stack(key)[--o->counts[key]];
        return true;
    }

    // Called after obtaining a slot from the shared shard and attaching its
    // owner metadata. Only the owner thread accesses the local stack.
    static void reserve(Owner* o, std::size_t key, Token token) noexcept {
        o->refs.fetch_add(1, std::memory_order_relaxed);
        o->stack(key)[o->counts[key]++] = token;
    }

    // No slot escapes during refill. Commit even a partial batch on exception.
    struct Reservation {
        Owner* owner;
        std::size_t key;
        std::size_t added = 0;
        void push(Token token) noexcept {
            owner->stack(key)[owner->counts[key]++] = token;
            ++added;
        }
        ~Reservation() {
            if (added) owner->refs.fetch_add(added, std::memory_order_relaxed);
        }
    };

    static void recycle(Owner* o, std::size_t key, Token token) noexcept {
        if (active_ == o) {
            if (o->counts[key] == Owner::layout.maxCount[key]) [[unlikely]] {
                for (std::size_t i = 0; i < refill(key); ++i)
                    release(o, o->stack(key)[--o->counts[key]]);
            }
            o->stack(key)[o->counts[key]++] = token;
            return;
        }
        recycleRemote(o, key, token);
    }

    // Keep scope lookup, shard routing and contention handling out of local push.
    [[gnu::noinline]] static void recycleRemote(Owner* o, std::size_t key, Token token) noexcept {
        // Another thread can run on the same CPU shard, or a former owner
        // can have closed its cache. Return directly under the shard's lock
        // instead of sending the slot through a remote queue.
        const auto& context = poolThreadContext();
        if (context.bound && context.localShardId == o->shard) {
            release(o, token);
            return;
        }
        if constexpr (sizeof(Entry) <= 32) {
            if (auto* pending = RemoteFreeBatch::current()) {
                pending->append(o, &submitRemote, Entry{token, key});
                return;
            }
        }
        {
            // The multi-size block queue can have many competing producers.
            // Keep its timed backoff. Only single-type queues use try-first.
            if constexpr (Keys == 1) {
                if (!o->remoteLock.try_lock()) o->remoteLock.lock();
            } else {
                o->remoteLock.lock();
            }
            SmartLock::Guard lock(o->remoteLock, SmartLock::adopt);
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
    static void submitRemote(void* ptr, const std::byte* entries, std::size_t n) noexcept {
        auto* o = static_cast<Owner*>(ptr);
        std::size_t accepted = 0;
        {
            SmartLock::Guard lock(o->remoteLock);
            if (!o->closed) {
                accepted = std::min(n, remoteCapacity - o->remoteCount);
                std::memcpy(o->remote.data() + o->remoteCount, entries, accepted * sizeof(Entry));
                o->remoteCount += accepted;
            }
        }
        // Last release can destroy the owner. Do not touch it afterwards.
        for (auto i = accepted; i < n; ++i) {
            Entry entry;
            std::memcpy(&entry, entries + i * sizeof(Entry), sizeof(Entry));
            release(o, entry.token);
        }
    }
    static void drop(Owner* o) noexcept {
        if (o->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete o;
    }
    static void release(Owner* o, Token token) noexcept {
        o->giveBack(o->pool, token);
        drop(o);
    }
    [[gnu::noinline]] static void drain(Owner* o, std::size_t requested = Keys) noexcept {
        SmartLock::UniqueLock lock(o->remoteLock, false);
        if (!lock.try_lock()) lock.lock();
        const auto n = o->remoteCount;
        if (!n) return;
        // A short burst for one size class fits directly on the local stack.
        // Bound work under the producer lock and never call giveBack under it.
        if (n <= batch) {
            const auto key = o->remote[0].key;
            auto& count = o->counts[key];
            if (count + n <= limit(key)) {
                std::size_t i = 0;
                while (i < n && o->remote[i].key == key) {
                    o->stack(key)[count + i] = o->remote[i].token;
                    ++i;
                }
                if (i == n) {
                    count += n;
                    o->remoteCount = 0;
                    return;
                }
            }
        }
        // Leave surplus in the remote queue only for homogeneous bursts.
        // Mixed queues and close must process every key to avoid starvation.
        if (requested < Keys && n > limit(requested) &&
            std::all_of(o->remote.begin(), o->remote.begin() + n,
                        [requested](const Entry& e) { return e.key == requested; })) {
            const auto take = limit(requested);
            for (std::size_t i = 0; i < take; ++i)
                o->stack(requested)[i] = o->remote[n - take + i].token;
            o->counts[requested] = take;
            o->remoteCount -= take;
            return;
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
            if (count < limit(entries[i].key)) o->stack(entries[i].key)[count++] = entries[i].token;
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
            while (o->counts[key]) release(o, o->stack(key)[--o->counts[key]]);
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
