#define BH_DISABLE_GLOBAL_QUEUES
#include <BHCppHPToolKit.hpp>
#include <array>
#include <atomic>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

struct InjectedFailure {};
struct Key {
    int id;
    static inline int copiesUntilFailure = 0;
    static inline int live = 0;

    explicit Key(int i) : id(i) { ++live; }
    Key(Key&& other) noexcept : id(other.id) { ++live; }
    Key(const Key& other) : id(other.id) {
        if (copiesUntilFailure && --copiesUntilFailure == 0) throw InjectedFailure{};
        ++live;
    }
    ~Key() { --live; }
    bool operator==(const Key& other) const noexcept { return id == other.id; }
};

// 所有键从最后一个桶开始探测，覆盖冲突、绕回和删除留下的空位。
struct Collision {
    size_t operator()(const Key&) const noexcept { return size_t(-1); }
};

template<class Value>
void rehashRollback() {
    using Map = PooledHashMap<Key, Value, Collision>;
    Map table;
    table.reserve(12);
    std::array<int*, 11> addresses{};
    for (int i = 0; i < 11; ++i) {
        if constexpr (std::is_copy_constructible_v<Value>) {
            table.try_emplace(Key(i), std::to_string(i));
        } else {
            table.try_emplace(Key(i), std::make_unique<int>(i));
            addresses[i] = table.at(Key(i)).get();
        }
    }
    table.erase(Key(4));
    auto verify = [&] {
        check(table.size() == 10 && !table.contains(Key(4)), "rehash changed membership");
        for (int i = 0; i < 11; ++i) {
            if (i == 4) continue;
            const auto& value = table.at(Key(i));
            if constexpr (std::is_copy_constructible_v<Value>) {
                check(value.view() == std::to_string(i), "rehash changed string");
            } else {
                check(value && value.get() == addresses[i] && *value == i, "rehash lost ownership");
            }
        }
        check(Key::live == 10, "temporary keys leaked");
    };

    const auto buckets = table.bucket_count();
    for (int position = 1; position <= 10; ++position) {
        Key::copiesUntilFailure = position;
        try {
            table.rehash(128);
            throw std::runtime_error("key copy failure not reached");
        } catch (const InjectedFailure&) {}
        check(table.bucket_count() == buckets, "failed rehash committed");
        verify();
    }
    table.rehash(128);
    verify();
    table.rehash(1);
    verify();
}

struct Item {
    static inline int movesUntilFailure = 0;
    static inline int live = 0;
    int id;
    explicit Item(int n) : id(n) { ++live; }
    Item(Item&& other) : id(other.id) {
        if (movesUntilFailure && --movesUntilFailure == 0) throw InjectedFailure{};
        ++live;
    }
    Item& operator=(Item&& other) noexcept(false) {
        id = other.id;
        return *this;
    }
    ~Item() { --live; }
};

// 仅移动且移动可能抛异常时只要求基本保证，不要求已移动的值恢复。
void throwingMoveFallback() {
    PooledHashMap<int, Item> table;
    table.reserve(8);
    for (int i = 0; i < 6; ++i) table.try_emplace(i, i);
    Item::movesUntilFailure = 3;
    try {
        table.rehash(128);
        throw std::runtime_error("throwing move fallback not reached");
    } catch (const InjectedFailure&) {}
    check(table.size() == 6 && Item::live == 6, "fallback leaked items");
    for (int i = 0; i < 6; ++i) check(table.contains(i), "fallback lost key");
    table.clear();
    check(Item::live == 0, "fallback clear failed");
    table.try_emplace(7, 42);
    check(table.at(7).id == 42, "fallback reuse failed");
}

void overwriteRollback(bool push) {
    RWRingQueue<Item> queue(1, true, false);
    const int capacity = static_cast<int>(queue.capacity());
    for (int i = 0; i < capacity + 3; ++i) queue.emplace(i);
    // try_push 先移动到临时对象，随后才移动到原槽位。
    Item::movesUntilFailure = push ? 2 : 1;
    try {
        if (push) queue.try_push(Item(-1));
        else queue.emplace(-1);
        throw std::runtime_error("slot failure not reached");
    } catch (const InjectedFailure&) {}
    check(queue.size() == size_t(capacity - 1) && Item::live == capacity - 1,
          "queue count differs from live objects");
    queue.emplace(-2);
    Item out(0);
    for (int i = 4; i < capacity + 3; ++i) {
        check(queue.try_pop(out) && out.id == i, "queue order changed");
    }
    check(queue.try_pop(out) && out.id == -2 && queue.empty(), "queue reuse failed");
}

void resizeAlias() {
    for (size_t source : {0, 5, 9}) {
        PooledVector<PooledString> values;
        for (int i = 0; i < 10; ++i) values.emplace_back(std::to_string(i));
        const auto count = values.capacity() * 3 + 1;
        values.resize(count, values[source]);
        check(values.size() == count, "resize count");
        for (size_t i = 0; i < count; ++i) {
            check(values[i].view() == std::to_string(i < 10 ? i : source), "resize alias");
        }
    }
}

struct BigNode : public PooledObject<BigNode> {
    std::uint64_t payload[64]{};
    explicit BigNode(std::uint64_t v = 0) { payload[0] = v; payload[63] = v ^ 0x55aa; }
    void reset() override { payload[0] = payload[63] = 0; }
};

void blockPoolReclaim() {
    for (bool sync : {false, true}) {
        BlockMemPool pool(64, 4096, 1, sync);
        PoolReclaimPolicy policy;
        policy.keepIdleSegments = 1;
        policy.maxIdleSegments = 3;
        policy.idleCooldownMs = 1000;
        policy.maxReclaimPerCall = 0;
        policy.autoReclaimOnRelease = true;
        pool.setReclaimPolicy(policy);

        // Burst across multiple segments of 1024-byte blocks.
        std::vector<BlockMemPool::ByteBlock> blocks;
        for (int i = 0; i < 128; ++i) {
            auto b = pool.allocate(1024);
            std::memset(b.bytes(), i & 0x7f, 1024);
            blocks.push_back(std::move(b));
        }
        const auto peakStats = pool.stats();
        check(peakStats.totalSegments >= 5, "block pool expected multiple segments");

        // Keep one block alive across the peak; release the rest.
        auto keep = std::move(blocks.front());
        blocks.clear();
        const auto afterDrop = pool.stats();
        check(afterDrop.emptySegments <= policy.maxIdleSegments, "block auto-reclaim exceeded maxIdleSegments");
        check(keep.bytes()[0] == 0, "block kept value corrupted");

        // Release last block -> now all segments empty.
        keep = {};
        const auto now = poolNowMs();
        const auto beforeCooldown = pool.reclaim(now, policy);
        check(beforeCooldown.segments == 0, "block reclaimed before cooldown");

        const auto afterCooldown = pool.reclaim(now + 2000, policy);
        check(afterCooldown.segments > 0 || pool.stats().emptySegments <= policy.keepIdleSegments,
              "block reclaim failed after cooldown");
        check(pool.stats().totalSegments <= policy.keepIdleSegments,
              "block pool did not shrink to keepIdleSegments");

        // Clear remaining idle segments.
        pool.clear();
        check(pool.stats().totalSegments == 0, "block clear left idle segments");
    }
}

void objectPoolReclaim() {
    SegmentedObjectPool<BigNode> pool(1, 1.0);
    PoolReclaimPolicy policy;
    policy.keepIdleSegments = 1;
    policy.maxIdleSegments = 3;
    policy.idleCooldownMs = 1000;
    policy.maxReclaimPerCall = 0;
    policy.autoReclaimOnRelease = true;
    pool.setReclaimPolicy(policy);

    std::vector<BigNode*> objs;
    for (int i = 0; i < 160; ++i) {
        objs.push_back(pool.allocate(static_cast<std::uint64_t>(i + 1)));
    }
    const auto peak = pool.stats();
    check(peak.totalSegments >= 5, "object pool expected multiple segments");
    check(peak.liveObjects == 160, "object pool live count mismatch");

    // Release all but first object -> auto-reclaim should bound empty segments.
    for (std::size_t i = 1; i < objs.size(); ++i) pool.deallocate(objs[i]);
    const auto afterDrop = pool.stats();
    check(afterDrop.liveObjects == 1, "object pool live count after drop");
    check(afterDrop.emptySegments <= policy.maxIdleSegments, "object auto-reclaim exceeded maxIdleSegments");
    check(objs[0]->payload[0] == 1 && objs[0]->payload[63] == (1u ^ 0x55aa),
          "object pool kept item corrupted");

    // Cooldown gating check.
    pool.deallocate(objs[0]);
    const auto now = poolNowMs();
    check(pool.reclaim(now, policy).segments == 0, "object reclaimed before cooldown");
    pool.reclaim(now + 2000, policy);
    check(pool.stats().totalSegments <= policy.keepIdleSegments,
          "object pool did not shrink to keepIdleSegments");

    // Hysteresis: alloc/free within 1 segment triggers 0 reclaims.
    const auto beforeHyst = pool.stats().reclaimedSegments;
    for (int i = 0; i < 10; ++i) {
        auto* p = pool.allocate(static_cast<std::uint64_t>(i));
        pool.deallocate(p);
    }
    check(pool.stats().reclaimedSegments == beforeHyst, "object hysteresis violated");

    // Concurrent alloc/dealloc + reclaim stress test.
    std::atomic<bool> stop{false};
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&] {
            std::vector<BigNode*> local;
            for (int round = 0; round < 200; ++round) {
                for (int i = 0; i < 24; ++i) {
                    local.push_back(pool.atomic_allocate(static_cast<std::uint64_t>(i + round)));
                }
                for (auto* p : local) pool.atomic_deallocate(p);
                local.clear();
            }
        });
    }
    std::thread reclaimer([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            pool.atomic_reclaim(poolNowMs() + 5000, policy);
        }
    });
    for (auto& w : workers) w.join();
    stop.store(true, std::memory_order_relaxed);
    reclaimer.join();
    check(pool.atomic_stats().liveObjects == 0, "object concurrent leak");
    pool.atomic_reclaimIdle();
    check(pool.atomic_stats().totalSegments == 0, "object reclaimIdle left empty segments");

    // Verify atomic_clear() invalidates the singleton TLS cache safely (no UAF on re-allocate).
    auto& globalObjPool = SegmentedObjectPool<BigNode>::instance();
    BigNode* first = globalObjPool.atomic_allocate(42u);
    globalObjPool.atomic_deallocate(first);
    globalObjPool.atomic_clear();
    BigNode* second = globalObjPool.atomic_allocate(99u);
    check(second->payload[0] == 99u && second->payload[63] == (99u ^ 0x55aa),
          "object pool clearEpoch invalidated cache corrupted");
    globalObjPool.atomic_deallocate(second);
    globalObjPool.atomic_clear();
}
}

int main() try {
    rehashRollback<PooledString>();
    check(Key::live == 0, "string map key leak");
    rehashRollback<std::unique_ptr<int>>();
    check(Key::live == 0, "move-only map key leak");
    throwingMoveFallback();
    check(Item::live == 0, "fallback destruction failed");
    for (bool push : {false, true}) {
        overwriteRollback(push);
        check(Item::live == 0, "queue item leak");
    }
    resizeAlias();
    blockPoolReclaim();
    objectPoolReclaim();
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
