// SPDX-License-Identifier: MIT
#pragma once

namespace bh_pool::detail {

// Token storage must provide at least one pointer-sized word while reserved.
// memcpy avoids imposing a C++ object lifetime or alignment on that storage.
struct PointerCacheLink {
    static void* address(void* p) noexcept { return p; }
    static void* token(void* p) noexcept { return p; }
};

template<class Tag, class Token, std::size_t Keys, std::size_t ObjectBytes, class Link>
class IntrusivePoolLocalCache {
    static_assert(std::is_trivially_copyable_v<Token>);
public:
    using Return = void (*)(void*, Token) noexcept;
    static constexpr std::size_t drainBatch = 32;
    static constexpr std::size_t returnBatch = 8;
    static constexpr std::size_t limit(std::size_t key) noexcept {
        const auto bytes = Link::bytes(key, ObjectBytes);
        return std::max<std::size_t>(1, 65536 / std::max<std::size_t>(16, bytes));
    }
    static constexpr std::size_t refill(std::size_t key) noexcept {
        const auto bytes = Link::bytes(key, ObjectBytes);
        return std::min<std::size_t>(bytes <= 256 ? 32 : bytes <= 2048 ? 16 : 8, limit(key));
    }
    struct Table {
        void* pool = nullptr;
        std::uint64_t epoch = 0;
        std::array<void*, Keys + 1> freeHeads{};
        std::array<std::uint32_t, Keys> counts{};
    };
    struct alignas(128) Owner : Table {
        Owner(void* p, Return r, std::size_t s) : giveBack(r), shard(s) { this->pool = p; }
        const Return giveBack;
        const std::size_t shard;
        std::atomic<std::size_t> refs{1}; // thread plus every reserved slot
        std::uint32_t heartbeat = 0; // owner thread only
        void* pending = nullptr; // detached remote list, owned by this thread
        PoolRouteRegistration route;
        std::array<void*, Keys> segmentHints{};
        void (*dropHints)(Owner*) noexcept = nullptr;
        alignas(128) std::atomic<void*> remoteHead{nullptr};
    };
    struct Entry { Token token{}; std::size_t key = 0; };

    static Owner* current() noexcept { return active_; }
    static Owner* owner(void* pool, Return giveBack, std::size_t shard,
                        std::uint64_t epoch = UINT64_MAX) {
        if (destroyed_ || (active_ && active_->pool != pool)) return nullptr;
        if (active_ && active_->shard != shard) close();
        if (active_ && fast_.load(std::memory_order_acquire) == static_cast<Table*>(active_))
            return active_;
        if (epoch == UINT64_MAX) epoch = poolRoutingEpoch();
        if (active_ && active_->epoch != epoch) close();
        if (!active_) {
            holder_.touch();
            active_ = OSPageAllocator::create<Owner>(pool, giveBack, shard);
        }
        if (!activatePoolRoute(active_->route, fast_, &kEmptyTable,
                               static_cast<Table*>(active_), epoch)) {
            close();
            return nullptr;
        }
        active_->epoch = epoch;
        return active_;
    }
    // The extra empty head handles requests outside the cache without indexing
    // past the table. Pool identity also protects explicitly constructed pools.
    static bool fastPop(void* pool, std::size_t key, Token& token) noexcept {
        auto* table = static_cast<const Table*>(fast_.load(std::memory_order_acquire));
        const auto index = key < Keys ? key : Keys;
        void* node = table->freeHeads[index];
        if (node && table->pool == pool) [[likely]] {
            // Only an Owner can have a nonempty head; the empty table is const.
            auto* writable = const_cast<Table*>(table);
            writable->freeHeads[index] = next(node);
            --writable->counts[index];
            token = Link::token(node);
            return true;
        }
        return false;
    }
    static bool pop(Owner* o, std::size_t key, Token& token) noexcept {
        if (!o->freeHeads[key]) drain(o);
        auto* node = o->freeHeads[key];
        if (!node) return false;
        o->freeHeads[key] = next(node);
        --o->counts[key];
        token = Link::token(node);
        return true;
    }
    static void reserve(Owner* o, std::size_t key, Token token) noexcept {
        push(o, key, token);
        o->refs.fetch_add(1, std::memory_order_relaxed);
    }
    struct Reservation {
        Owner* owner;
        std::size_t key;
        std::size_t added = 0;
        void push(Token token) noexcept {
            IntrusivePoolLocalCache::push(owner, key, token);
            ++added;
        }
        ~Reservation() {
            if (added) owner->refs.fetch_add(added, std::memory_order_relaxed);
        }
    };
    static void recycle(Owner* o, std::size_t key, Token token) noexcept {
        if (active_ == o) {
            // A hot local allocate/free loop may never need a refill. Poll
            // periodically so remote frees do not accumulate indefinitely.
            if ((++o->heartbeat & 1023u) == 0 &&
                (o->pending || o->remoteHead.load(std::memory_order_relaxed))) {
                drain(o);
                if (o->pending) o->heartbeat |= 1008u;
            }
            if (o->counts[key] >= limit(key)) [[unlikely]] {
                const auto n = std::min<std::size_t>(returnBatch, o->counts[key]);
                for (std::size_t i = 0; i < n; ++i) {
                    auto* node = o->freeHeads[key];
                    o->freeHeads[key] = next(node);
                    --o->counts[key];
                    release(o, Link::token(node));
                }
            }
            push(o, key, token);
            return;
        }
        if constexpr (sizeof(Entry) <= 32) {
            if (auto* pending = RemoteFreeBatch::current()) {
                pending->append(o, &submitRemote, Entry{token, key});
                return;
            }
        }
        auto* node = Link::address(token);
        publish(o, node, node);
    }
    static void flushCurrent(void* pool = nullptr) noexcept {
        if (active_ && (!pool || active_->pool == pool)) close();
    }
private:
    static void* next(void* node) noexcept {
        void* p;
        std::memcpy(&p, node, sizeof(p));
        return p;
    }
    static void link(void* node, void* p) noexcept { std::memcpy(node, &p, sizeof(p)); }
    static void push(Owner* o, std::size_t key, Token token) noexcept {
        auto* node = Link::address(token);
        link(node, o->freeHeads[key]);
        o->freeHeads[key] = node;
        ++o->counts[key];
    }
    // A closed sentinel is never a slot address. Producers only write their
    // own node before CAS; they never dereference a previously observed head.
    static void* closed() noexcept { return reinterpret_cast<void*>(std::uintptr_t{1}); }
    static void release(Owner* o, Token token) noexcept {
        o->giveBack(o->pool, token);
        if (o->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) OSPageAllocator::destroy(o);
    }
    static void publish(Owner* o, void* first, void* last) noexcept {
        void* head = o->remoteHead.load(std::memory_order_relaxed);
        do {
            if (head == closed()) {
                link(last, nullptr);
                consumeClosed(o, first);
                return;
            }
            link(last, head);
        } while (!o->remoteHead.compare_exchange_weak(head, first,
                     std::memory_order_release, std::memory_order_relaxed));
    }
    static void consumeClosed(Owner* o, void* node) noexcept {
        // Each node owns a reference, so the final release may delete o.
        while (node) {
            auto* following = next(node);
            auto token = Link::token(node);
            release(o, token);
            node = following;
        }
    }
    static void submitRemote(void* ptr, const std::byte* entries, std::size_t n) noexcept {
        auto* o = static_cast<Owner*>(ptr);
        void* first = nullptr;
        void* last = nullptr;
        for (std::size_t i = 0; i < n; ++i) {
            Entry e;
            std::memcpy(&e, entries + i * sizeof(Entry), sizeof(e));
            auto* node = Link::address(e.token);
            link(node, first);
            if (!last) last = node;
            first = node;
        }
        if (first) publish(o, first, last);
    }
    [[gnu::noinline]] static void drain(Owner* o) noexcept {
        auto* node = o->pending;
        if (!node) node = o->remoteHead.exchange(nullptr, std::memory_order_acq_rel);
        std::size_t n = 0;
        while (node && node != closed() && n++ < drainBatch) {
            auto* following = next(node);
            // The key is derived from the token, so remote nodes need no
            // separate allocation or per-entry size field.
            const auto key = Link::keyFromNode(node);
            link(node, o->freeHeads[key]);
            o->freeHeads[key] = node;
            ++o->counts[key];
            node = following;
        }
        o->pending = node;
    }
    static void close() noexcept {
        auto* o = active_;
        retirePoolRoute(o->route);
        active_ = nullptr;
        if (o->dropHints) o->dropHints(o);
        auto* remote = o->remoteHead.exchange(closed(), std::memory_order_acq_rel);
        consumeClosed(o, o->pending);
        consumeClosed(o, remote);
        for (std::size_t key = 0; key < Keys; ++key) {
            auto* node = o->freeHeads[key];
            while (node) {
                auto* following = next(node);
                release(o, Link::token(node));
                node = following;
            }
        }
        if (o->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) OSPageAllocator::destroy(o);
    }
    struct Holder {
        PoolThreadExitHook cleanup{[]() noexcept { flushCurrent(); }};
        void touch() const noexcept {}
        ~Holder() {
            destroyed_ = true;
            if (active_) close();
        }
    };
    inline static constexpr Table kEmptyTable{};
#if defined(BH_POOL_TLS_INITIAL_EXEC) && defined(__ELF__) && (defined(__GNUC__) || defined(__clang__))
    inline static thread_local std::atomic<const void*> fast_ __attribute__((tls_model("initial-exec"))) {&kEmptyTable};
    inline static thread_local Owner* active_ __attribute__((tls_model("initial-exec"))) = nullptr;
#else
    inline static thread_local std::atomic<const void*> fast_{&kEmptyTable};
    inline static thread_local Owner* active_ = nullptr;
#endif
    inline static thread_local bool destroyed_ = false;
    inline static thread_local Holder holder_;
};

// The object pool has one size class; the block pool supplies its own link
// codec, which also recovers the segment and size class from a reserved slot.
template<class Base = PointerCacheLink>
struct SingleClassCacheLink : Base {
    static constexpr std::size_t bytes(std::size_t, std::size_t objectBytes) noexcept { return objectBytes; }
    static std::size_t key(void*) noexcept { return 0; }
    static std::size_t keyFromNode(void*) noexcept { return 0; }
};

template<class Tag, class Token, std::size_t Keys, std::size_t ObjectBytes = 0, class Link = void>
using PoolLocalCache = IntrusivePoolLocalCache<Tag, Token, Keys, ObjectBytes,
    std::conditional_t<std::is_void_v<Link>, SingleClassCacheLink<>, Link>>;

} // namespace bh_pool::detail
