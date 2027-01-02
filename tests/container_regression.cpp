#define BH_DISABLE_GLOBAL_QUEUES
#include <BHCppHPToolKit.hpp>
#include <BHCppHPToolKit/Memory/ThreadScratch.hpp>
#include <BHCppHPToolKit/HPContainer/PooledBuffer.hpp>
#include <array>
#include <atomic>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {
BlockMemPool& poolGlobal() { return BlockMemPool::global(); }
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
    const int count = static_cast<int>(
        std::max<std::size_t>(160, SegmentedObjectPool<BigNode>::kSlotsPerSegment * 5 + 10));
    for (int i = 0; i < count; ++i) {
        objs.push_back(pool.allocate(static_cast<std::uint64_t>(i + 1)));
    }
    const auto peak = pool.stats();
    check(peak.totalSegments >= 5, "object pool expected multiple segments");
    check(peak.liveObjects == static_cast<std::uint32_t>(count), "object pool live count mismatch");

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

    // Batch allocation & deallocation (local + cross-segment + fragment reuse + CRTP + smart ptrs).
    {
        SegmentedObjectPool<BigNode> batchPool(1, 1.0);
        const std::size_t n = SegmentedObjectPool<BigNode>::kSlotsPerSegment * 2 + 17;
        std::vector<BigNode*> batch(n, nullptr);
        const std::size_t got = batchPool.allocObjectsBatch(
            batch.data(), n, true, static_cast<std::uint64_t>(77));
        check(got == n && batchPool.live() == n, "batch allocate count mismatch");
        for (std::size_t i = 0; i < n; ++i) {
            check(batch[i] && batch[i]->payload[0] == 77u && batch[i]->payload[63] == (77u ^ 0x55aa),
                  "batch constructed item mismatch");
        }
        // Null entries are safely ignored.
        BigNode* withNulls[4] = {nullptr, batch[0], nullptr, batch[1]};
        batchPool.deallocObjectsBatch(withNulls, 4);
        batch[0] = batch[1] = nullptr;
        batchPool.deallocObjectsBatch(batch.data(), n);
        check(batchPool.live() == 0, "batch deallocate leaked objects");
        batchPool.reclaimIdle();
        check(batchPool.stats().totalSegments == 0, "batch reclaimIdle left segments");

        // Fragment reuse check: maximizeFragmentReuse=true reuses freed holes before bumping.
        {
            SegmentedObjectPool<BigNode> fragPool(1, 1.0);
            std::array<BigNode*, 8> initial{};
            fragPool.allocObjectsBatch(initial, true, static_cast<std::uint64_t>(11));
            BigNode* holeA = initial[2];
            BigNode* holeB = initial[5];
            BigNode* holes[2] = {holeA, holeB};
            fragPool.deallocObjectsBatch(holes, 2);
            std::array<BigNode*, 2> reused{};
            fragPool.allocObjectsBatch(reused, true, static_cast<std::uint64_t>(12));
            check((reused[0] == holeB && reused[1] == holeA) ||
                  (reused[0] == holeA && reused[1] == holeB),
                  "maximizeFragmentReuse did not reuse freed slots");
            check(fragPool.stats().totalSegments == 1, "maximizeFragmentReuse allocated extra segment");
            initial[2] = reused[0];
            initial[5] = reused[1];
            fragPool.deallocObjectsBatch(initial);
            fragPool.reclaimIdle();
        }

        // Contiguous mode (maximizeFragmentReuse=false) carves contiguous bump slice when available.
        auto& gPool = SegmentedObjectPool<BigNode>::instance();
        gPool.atomic_clear();
        std::array<BigNode*, 16> warmup{};
        gPool.atomicAllocObjectsBatch(warmup, false, static_cast<std::uint64_t>(87));
        gPool.atomicFreeObjectsBatch(warmup);
        PooledVector<BigNode*> gBatch;
        const std::size_t gGot = gPool.atomicAllocObjectsBatch(
            gBatch, 16, false, static_cast<std::uint64_t>(88));
        check(gGot == 16 && gBatch.size() == 16, "global batch allocate count mismatch");
        const auto stride = reinterpret_cast<std::uintptr_t>(gBatch[1]) - reinterpret_cast<std::uintptr_t>(gBatch[0]);
        check(stride == ((sizeof(BigNode) + alignof(BigNode) - 1) & ~(alignof(BigNode) - 1)),
              "global contiguous batch allocation lost contiguity");
        std::thread consumer([&] {
            gPool.atomicFreeObjectsBatch(gBatch);
        });
        consumer.join();
        gPool.flushCurrentPoolCache();
        gPool.atomic_reclaimIdle();
        check(gPool.atomic_stats().liveObjects == 0, "global batch remote free leaked objects");

        // CRTP PooledObject batch APIs (std::array & PooledVector).
        std::array<BigNode*, 8> crtpArr{};
        BigNode::allocObjectsBatch(crtpArr, true, static_cast<std::uint64_t>(55));
        check(crtpArr[0]->payload[0] == 55u, "CRTP std::array batch mismatch");
        BigNode::deallocObjectsBatch(crtpArr);
        check(crtpArr[0] == nullptr, "CRTP std::array batch did not clear pointers");

        PooledVector<BigNode*> crtpVec;
        BigNode::atomicAllocObjectsBatch(crtpVec, 12, true, static_cast<std::uint64_t>(66));
        check(crtpVec.size() == 12 && crtpVec[11]->payload[0] == 66u, "CRTP PooledVector batch mismatch");
        BigNode::atomicFreeObjectsBatch(crtpVec);
        check(crtpVec.empty(), "CRTP PooledVector batch did not clear");

        // Smart-pointer batch APIs (unique & shared with combined control block).
        std::array<SegmentedUniquePtr<BigNode>, 6> uArr;
        makeUniqueBatch(uArr, true, static_cast<std::uint64_t>(33));
        check(uArr[0] && uArr[5]->payload[0] == 33u, "makeUniqueBatch array mismatch");
        PooledVector<SegmentedLocalUniquePtr<BigNode>> uVec;
        makeUniqueLocalBatch(uVec, 6, true, static_cast<std::uint64_t>(34));
        check(uVec.size() == 6 && uVec[3]->payload[0] == 34u, "makeUniqueLocalBatch vec mismatch");

        std::array<std::shared_ptr<BigNode>, 6> sArr;
        makeSharedBatch(sArr, true, static_cast<std::uint64_t>(44));
        check(sArr[0] && sArr[0].use_count() == 1 && sArr[5]->payload[0] == 44u,
              "makeSharedBatch array mismatch");
        PooledVector<std::shared_ptr<BigNode>> sVec;
        makeSharedLocalBatch(sVec, 6, true, static_cast<std::uint64_t>(45));
        check(sVec.size() == 6 && sVec[2]->payload[0] == 45u,
              "makeSharedLocalBatch vec mismatch");
    }
}

void taggedInlineStringAndVector() {
    // Verify slimmed Block handle and container sizes.
    static_assert(sizeof(BlockMemPool::ByteBlock) == 24, "BlockMemPool::ByteBlock should be 24B");
    static_assert(sizeof(PooledString) == 32, "PooledString should be 32B");
    static_assert(sizeof(PooledVector<int>) == 40, "PooledVector<int> should be 40B");
    static_assert(PooledString::kInlineCapacity == 22, "PooledString SSO should be 22B");
    static_assert(PooledVector<int>::kInlineCapacity == 7, "PooledVector<int> SBO should be 7 ints");

    // 1. PooledString inline storage (zero pool allocation).
    BlockMemPool pool;
    {
        PooledString s(pool);
        check(s.isInline() && s.empty() && s.capacity() == PooledString::kInlineCapacity,
              "empty string should start inline");
        check(s.data()[0] == '\0' && s.isInline(), "non-const data() must not allocate");
        check(pool.stats().liveObjects == 0, "inline empty string allocated");

        const std::string maxInline(PooledString::kInlineCapacity, 'a');
        s.assign(maxInline);
        check(s.isInline() && s.view() == maxInline && s.c_str()[s.size()] == '\0',
              "max inline string stays inline");
        check(pool.stats().liveObjects == 0, "max inline string allocated");

        // Self-aliasing assign/append while inline.
        s.assign(s.view().substr(2, 10));
        check(s.isInline() && s.size() == 10 && s.view() == std::string(10, 'a'),
              "inline self-alias assign failed");

        // Inline -> heap triggered by reserve().
        s.reserve(PooledString::kInlineCapacity + 1);
        check(!s.isInline() && s.view() == std::string(10, 'a'),
              "reserve past inline capacity must move to heap");
        check(pool.stats().liveObjects == 1, "heap string should allocate once");

        // Self-aliasing append crossing inline -> heap boundary.
        PooledString s2(pool);
        s2.assign(std::string(PooledString::kInlineCapacity, 'b'));
        check(s2.isInline(), "s2 should be inline");
        s2.append(s2.view());
        check(!s2.isInline() && s2.view() == std::string(PooledString::kInlineCapacity * 2, 'b'),
              "inline->heap self-alias append failed");

        // Move from heap leaves moved-from in empty inline state.
        PooledString moved(std::move(s2));
        check(!moved.isInline() && s2.isInline() && s2.empty(),
              "move from heap string should reset source inline");

        // Inline move & copy keep inline storage.
        PooledString small("hello", pool);
        PooledString smallCopy(small);
        PooledString smallMoved(std::move(small));
        check(smallCopy.isInline() && smallCopy.view() == "hello", "inline copy failed");
        check(smallMoved.isInline() && smallMoved.view() == "hello" && small.empty(),
              "inline move failed");
    }
    check(pool.stats().liveObjects == 0, "string pool leak");

    // 2. PooledVector<int> inline storage, growth, shrink_to_fit back to inline.
    {
        PooledVector<int> v(pool);
        check(v.isInline() && v.capacity() == PooledVector<int>::kInlineCapacity,
              "empty vector should start inline");
        for (int i = 0; i < static_cast<int>(PooledVector<int>::kInlineCapacity); ++i) {
            v.push_back(i);
        }
        check(v.isInline() && pool.stats().liveObjects == 0,
              "inline vector must not allocate");

        // Self-referential push_back crossing inline -> heap.
        v.push_back(v[0]);
        check(!v.isInline() && v.back() == 0 && v.size() == PooledVector<int>::kInlineCapacity + 1,
              "vector inline->heap transition failed");
        check(pool.stats().liveObjects == 1, "heap vector should allocate once");

        // Shrink back to inline.
        v.resize(4);
        v.shrink_to_fit();
        check(v.isInline() && v.size() == 4 && v[0] == 0 && v[3] == 3,
              "vector shrink_to_fit should return to inline");
        check(pool.stats().liveObjects == 0, "shrunk vector must release pool block");

        // reserve() past inline capacity allocates immediately.
        v.reserve(PooledVector<int>::kInlineCapacity + 5);
        check(!v.isInline() && v.size() == 4, "vector reserve past inline must allocate");

        // shrink_to_fit() on empty heap vector releases back to inline.
        v.clear();
        v.shrink_to_fit();
        check(v.isInline() && v.empty() && pool.stats().liveObjects == 0,
              "empty shrunk vector should return to inline");
    }
    check(pool.stats().liveObjects == 0, "int vector pool leak");

    // 3. Large element type (> inline budget) has kInlineCapacity == 0 and still works.
    struct LargeElem {
        unsigned char bytes[96]{};
    };
    static_assert(PooledVector<LargeElem>::kInlineCapacity == 0,
                  "large element should disable inline storage");
    {
        PooledVector<LargeElem> lv(pool);
        check(lv.isInline() && lv.empty(), "empty large vector starts inline");
        lv.emplace_back();
        check(!lv.isInline() && lv.size() == 1, "large vector allocates on first element");
    }
    check(pool.stats().liveObjects == 0, "large vector pool leak");
}

void stringNumericConversions() {
    BlockMemPool pool;
    {
        // Short integers stay inline (zero pool allocation).
        auto sInt = PooledString::fromNumber(-42, 10, pool);
        check(sInt.isInline() && sInt.view() == "-42" && pool.stats().liveObjects == 0,
              "fromNumber short int inline");
        check(sInt.parse<int>() == -42, "parse int");
        check(!sInt.parse<std::uint64_t>().has_value(), "negative into unsigned rejected");

        // Extreme 64-bit values round-trip cleanly (transition to heap).
        const auto sMin = PooledString::fromNumber(std::numeric_limits<std::int64_t>::min(), 10, pool);
        check(sMin.parse<std::int64_t>() == std::numeric_limits<std::int64_t>::min(),
              "int64 min roundtrip");
        const auto sMax = PooledString::fromNumber(std::numeric_limits<std::uint64_t>::max(), 10, pool);
        check(sMax.parse<std::uint64_t>() == std::numeric_limits<std::uint64_t>::max(),
              "uint64 max roundtrip");

        // Custom base (hex, binary).
        auto sHex = PooledString::fromNumber(0xdeadbeefu, 16, pool);
        check(sHex.isInline() && sHex.view() == "deadbeef", "hex format");
        check(sHex.parse<std::uint32_t>(16) == 0xdeadbeefu, "hex parse");
        auto sBin = PooledString::fromNumber(10, 2, pool);
        check(sBin.view() == "1010" && sBin.parse<int>(2) == 10, "binary roundtrip");

        // Floating-point round-trip and fixed precision.
        const double pi = -3.141592653589793;
        auto sPi = PooledString::fromNumber(pi, std::chars_format::general, pool);
        double parsedPi = 0.0;
        check(sPi.tryParse(parsedPi) && parsedPi == pi, "double roundtrip");

        auto sFixed = PooledString::fromNumber(12.3456, std::chars_format::fixed, 2, pool);
        check(sFixed.isInline() && sFixed.view() == "12.35", "fixed precision format");

        // appendNumber chaining (inline -> heap).
        PooledString chain("id=", pool);
        chain.appendNumber(123).append(",x=").appendNumber(4.5);
        check(chain.isInline() && chain.view() == "id=123,x=4.5", "appendNumber inline chain");
        chain.append(",y=").appendNumber(9876543210ULL);
        check(!chain.isInline() && chain.view() == "id=123,x=4.5,y=9876543210",
              "appendNumber crosses to heap");

        // Strict parse rejections & parseOr fallback.
        check(!PooledString("", pool).parse<int>().has_value(), "empty rejected");
        check(!PooledString("123abc", pool).parse<int>().has_value(), "trailing garbage rejected");
        check(!PooledString("999999999999999999999999", pool).parse<std::int64_t>().has_value(),
              "overflow rejected");
        check(PooledString("bad", pool).parseOr<int>(77) == 77, "parseOr fallback");
        check(PooledString("12.5", pool).parseOr<double>(0.0) == 12.5, "parseOr double");
    }
    check(pool.stats().liveObjects == 0, "numeric conversion pool leak");
}
}


void transparentStringLookup() {
    struct StringHash {
        using is_transparent = void;
        std::size_t operator()(std::string_view text) const noexcept {
            return std::hash<std::string_view>{}(text);
        }
    };

    BlockMemPool pool(64, 4096, 1, false);
    PooledHashMap<PooledString, int, StringHash, std::equal_to<>> map(pool);
    map.try_emplace(PooledString("alpha", pool), 1);
    map.try_emplace(PooledString("a-very-long-key-that-exceeds-sso", pool), 2);
    check(map.find(std::string_view("alpha")) != map.end(), "transparent PooledString find");
    check(map.find(std::string_view("a-very-long-key-that-exceeds-sso")) != map.end(),
          "transparent PooledString long find");
    check(map.find(std::string_view("missing")) == map.end(), "transparent PooledString miss");
    check(map.contains(std::string_view("alpha")), "transparent PooledString contains");
    check(map.erase(std::string_view("alpha")) == 1, "transparent PooledString erase");
    check(!map.contains(std::string_view("alpha")), "transparent PooledString erased");
    map.clear();
    check(map.size() == 0, "transparent PooledString clear");

    PooledHashMap<std::string, int, StringHash, std::equal_to<>> textMap{BlockMemPool::global()};
    textMap.emplace("https://example.com:443", 7);
    check(textMap.find(std::string_view("https://example.com:443")) != textMap.end(),
          "transparent std::string find");
    check(textMap.contains(std::string_view("https://example.com:443")),
          "transparent std::string contains");
    check(textMap.erase(std::string_view("https://example.com:443")) == 1,
          "transparent std::string erase");
}


struct TrackingKey {
    std::string value;
    static inline int copies = 0;
    explicit TrackingKey(std::string_view v) : value(v) {}
    TrackingKey(const TrackingKey& other) : value(other.value) { ++copies; }
    TrackingKey(TrackingKey&& other) noexcept : value(std::move(other.value)) {}
    TrackingKey& operator=(const TrackingKey&) = default;
    TrackingKey& operator=(TrackingKey&&) noexcept = default;
    operator std::string_view() const noexcept { return value; }
};
struct TrackingHash {
    using is_transparent = void;
    std::size_t operator()(std::string_view text) const noexcept {
        return PooledStringHash{}(text);
    }
};
struct TrackingEqual {
    using is_transparent = void;
    bool operator()(std::string_view left, std::string_view right) const noexcept {
        return left == right;
    }
};

void transparentLookupAdvanced() {
    // 1) std::string and PooledString keys answer string_view / std::string / literal lookups.
    PooledHashMap<PooledString, int, PooledStringHash, PooledStringEqual> pooled(poolGlobal());
    const std::string longKey = "https://service-very-long-host-name.example.com:443";
    pooled.try_emplace(PooledString("short", poolGlobal()), 1);
    pooled.try_emplace(PooledString(longKey, poolGlobal()), 2);
    check(pooled.find(std::string_view("short")) != pooled.end(), "pooled string_view find");
    check(pooled.find(std::string("short")) != pooled.end(), "pooled std::string find");
    check(pooled.find("short") != pooled.end(), "pooled literal find");
    check(pooled.find(std::string_view(longKey)) != pooled.end(), "pooled long string_view find");
    check(pooled.find(longKey) != pooled.end(), "pooled long std::string find");
    check(!pooled.contains(std::string_view("not-there")), "pooled transparent miss");
    check(pooled.erase(std::string_view("short")) == 1, "pooled transparent erase string_view");
    check(pooled.erase(longKey) == 1, "pooled transparent erase std::string");

    // 2) Transparent lookup must not construct/copy key_type at all.
    PooledHashMap<TrackingKey, int, TrackingHash, TrackingEqual> tracked(poolGlobal());
    TrackingKey::copies = 0;
    tracked.try_emplace(TrackingKey("payload"), 7);
    check(TrackingKey::copies == 0, "rvalue try_emplace copied key");
    TrackingKey::copies = 0;
    check(tracked.find(std::string_view("payload")) != tracked.end(), "tracking string_view find");
    check(tracked.find(std::string("payload")) != tracked.end(), "tracking std::string find");
    check(TrackingKey::copies == 0, "transparent lookup copied key");
    check(tracked.contains(std::string("payload")), "tracking contains");
    check(tracked.erase(std::string("payload")) == 1 && TrackingKey::copies == 0,
          "transparent erase copied key");

    // 3) Move-only mapped values survive rehash and transparent lookup (Router-like usage).
    PooledHashMap<std::string, std::unique_ptr<int>, PooledStringHash, PooledStringEqual> moveMap(poolGlobal());
    for (int i = 0; i < 48; ++i) {
        moveMap.try_emplace(std::string("segment-") + std::to_string(i), std::make_unique<int>(i));
    }
    check(moveMap.size() == 48, "move-only map size");
    auto hit = moveMap.find(std::string_view("segment-37"));
    check(hit != moveMap.end() && hit->second && *hit->second == 37, "move-only transparent find after rehash");
    check(moveMap.erase(std::string_view("segment-3")) == 1, "move-only transparent erase");
    check(!moveMap.contains(std::string_view("segment-3")), "move-only erased missing");

    // 4) O(1) swap keeps both maps usable (client close() swaps under mutex).
    PooledHashMap<std::string, int, PooledStringHash, PooledStringEqual> left(poolGlobal());
    PooledHashMap<std::string, int, PooledStringHash, PooledStringEqual> right(poolGlobal());
    left.try_emplace("left", 1);
    right.try_emplace("right", 2);
    left.swap(right);
    check(left.contains(std::string_view("right")) && right.contains(std::string_view("left")),
          "PooledHashMap swap contents");

    // 4b) Binary keys with embedded NULs (QUIC connection IDs are 16 raw bytes).
    const char rawCid[16] = {'0','1','2','3','4','5','6','7','8','9','\0','a','b','c','d','e'};
    const std::string cid(rawCid, 16);
    std::string otherCid = cid;
    otherCid[15] = 'f';
    PooledHashMap<PooledString, int, PooledStringHash, PooledStringEqual> cidMap(poolGlobal());
    cidMap.try_emplace(PooledString(cid, poolGlobal()), 9);
    check(cidMap.find(std::string_view(cid)) != cidMap.end(), "embedded NUL string_view find");
    check(cidMap.find(cid) != cidMap.end(), "embedded NUL std::string find");
    check(cidMap.find(std::string_view(otherCid)) == cidMap.end(),
          "embedded NUL mismatch not detected");

    // 5) Iterator erase keeps iteration valid for remaining elements.
    int sum = 0;
    for (auto it = moveMap.begin(); it != moveMap.end();) {
        if ((*it->second) % 2 == 0) {
            it = moveMap.erase(it);
        } else {
            sum += *it->second;
            ++it;
        }
    }
    check(sum > 0 && moveMap.size() == 23, "iterator erase parity");
}

struct VecThrow {
    int id;
    static inline int copies = 0, live = 0;
    explicit VecThrow(int n) : id(n) { ++live; }
    VecThrow(const VecThrow& other) : id(other.id) { if (copies && --copies == 0) throw InjectedFailure{}; ++live; }
    VecThrow(VecThrow&& other) noexcept(false) : id(other.id) { ++live; }
    ~VecThrow() { --live; }
};

struct alignas(4096) OverAligned { unsigned char data[4096]{}; };

void binaryBuffersAndPoolLimits() {
    BlockMemPool pool;
    for (std::size_t size : {std::size_t{4096}, std::size_t{16384}, std::size_t{65536}, std::size_t{1048576}, std::size_t{16777216}}) {
        PooledBuffer bytes(pool);
        bytes.resizeForOverwrite(size);
        check(bytes.size() == size && bytes.capacity() == size, "binary buffer bucket boundary");
        std::memset(bytes.data(), 0xa5, size);
        PooledBuffer copy(bytes);
        check(copy.size() == size && copy.data() != bytes.data() && copy.data()[size-1] == std::byte{0xa5}, "binary buffer deep copy");
        bytes.resizeForOverwrite(size + 1);
        check(bytes.capacity() == 2 * size && bytes.data()[0] == std::byte{0xa5}, "binary buffer growth");
        auto moved = std::move(copy);
        check(copy.empty() && moved.size() == size, "binary buffer move");
    }
    PooledBuffer alias(pool);
    const std::string original(64, 'q');
    alias.append(original);
    alias.append(alias.view().substr(7, 31));
    check(alias.size() == 95 && alias.view().substr(64) == std::string(31, 'q'), "binary buffer self append");
    alias.assign(alias.view().substr(5, 40));
    check(alias.size() == 40 && alias.view() == std::string(40, 'q'), "binary buffer self assign");
    PooledBuffer retained(pool);
    retained.resizeForOverwrite(4096);
    retained.data()[0] = std::byte{0x5a};
    bool bufferRejected = false;
    try { retained.reserve(BlockMemPool::maxBlockBytes + 1); }
    catch (const std::bad_alloc&) { bufferRejected = true; }
    check(bufferRejected && retained.size() == 4096 && retained.data()[0] == std::byte{0x5a},
          "failed binary buffer growth must preserve bytes");
    const auto before = pool.stats().liveObjects;
    for (std::size_t bytes : {BlockMemPool::maxBlockBytes + 1,
                              static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max())}) {
        bool rejected = false;
        try { auto block = pool.allocate(bytes); } catch (const std::bad_alloc&) { rejected = true; }
        check(rejected && pool.stats().liveObjects == before, "unrepresentable bucket must be rejected");
    }
    bool rejected = false;
    try { PooledString text(pool); text.reserve(BlockMemPool::maxBlockBytes); }
    catch (const std::length_error&) { rejected = true; }
    check(rejected, "string maximum must include trailing NUL");
    rejected = false;
    try { PooledVector<int> values(pool); values.reserve(BlockMemPool::maxBlockBytes / sizeof(int) + 1); }
    catch (const std::bad_alloc&) { rejected = true; }
    check(rejected, "vector maximum must match pool bucket limit");
    rejected = false;
    try { BlockMemPool largeMinimum(BlockMemPool::maxBlockBytes + 1); auto block = largeMinimum.allocate(1); }
    catch (const std::bad_alloc&) { rejected = true; }
    check(rejected, "unrepresentable minimum block size must be rejected");
    for (bool synchronized : {false, true}) {
        BlockMemPool alignedPool(64, 4096, 1, synchronized);
        for (std::size_t alignment : {std::size_t{64}, std::size_t{4096}, std::size_t{65536}}) {
            std::vector<BlockMemPool::ByteBlock> blocks;
            for (int i = 0; i < 9; ++i) {
                auto b = alignedPool.allocateAligned(5000, alignment, true);
                check(reinterpret_cast<std::uintptr_t>(b.data()) % alignment == 0 &&
                      b.byte_size() == 5000 && b.byte_capacity() >= 5000, "aligned block bounds");
                for (std::size_t j = 0; j < b.byte_size(); ++j) check(b.bytes()[j] == 0, "aligned zeroing");
                b.bytes()[b.byte_capacity()-1] = 0x5a;
                auto copy = b;
                check(copy.data() == b.data() && copy.byte_capacity() == b.byte_capacity(), "aligned copy ownership");
                blocks.push_back(std::move(b));
            }
        }
        if (synchronized) {
            auto b = alignedPool.allocateAligned(5000, 4096);
            b.bytes()[0] = 0x37;
            std::atomic<bool> valid{false};
            std::thread worker([copy = b, &valid] {
                valid.store(reinterpret_cast<std::uintptr_t>(copy.data()) % 4096 == 0 &&
                            copy.bytes()[0] == 0x37 && copy.byte_capacity() >= 5000,
                            std::memory_order_relaxed);
            });
            worker.join();
            check(valid.load(std::memory_order_relaxed), "aligned block cross-thread ownership");
        }
        auto typed = alignedPool.allocateAs<OverAligned>(3);
        check(reinterpret_cast<std::uintptr_t>(typed.data()) % alignof(OverAligned) == 0 && typed.capacity() >= 3,
              "over-aligned typed block");
        PooledVector<OverAligned> v(alignedPool);
        for (int i = 0; i < 5; ++i) v.emplace_back();
        check(reinterpret_cast<std::uintptr_t>(v.data()) % alignof(OverAligned) == 0, "over-aligned vector");
        v.shrink_to_fit();
        check(reinterpret_cast<std::uintptr_t>(v.data()) % alignof(OverAligned) == 0, "over-aligned vector shrink");
        PooledHashMap<int, OverAligned> m(alignedPool);
        m.try_emplace(1);
        check(reinterpret_cast<std::uintptr_t>(&m.at(1)) % alignof(OverAligned) == 0, "over-aligned map");
        SegmentVector<OverAligned> seg(alignedPool);
        seg.push_back(OverAligned{});
        check(reinterpret_cast<std::uintptr_t>(&seg[0]) % alignof(OverAligned) == 0, "over-aligned segment");
        RWRingQueue<OverAligned> q(2);
        check(q.try_push(OverAligned{}), "over-aligned queue push");
        OverAligned item{};
        check(q.try_pop(item), "over-aligned queue pop");
    }
    rejected = false;
    try { auto b = pool.allocateAligned(BlockMemPool::maxBlockBytes, 4096); }
    catch (const std::bad_alloc&) { rejected = true; }
    check(rejected, "aligned padding overflow must be rejected before allocation");
    rejected = false;
    try { auto b = pool.allocateAligned(1, 24); }
    catch (const std::bad_alloc&) { rejected = true; }
    check(rejected, "invalid alignment must be rejected");
    auto ordinary = pool.allocateAs<std::max_align_t>(4);
    check(reinterpret_cast<std::uintptr_t>(ordinary.data()) % alignof(std::max_align_t) == 0,
          "fundamental alignment is required");
    PooledVector<int> values(pool);
    for (int i=0; i<7; ++i) values.push_back(i+10);
    values.push_back(values[0]);
    check(values.back() == 10 && values[0] == 10, "trivial vector self reference during growth");
    {
        PooledVector<VecThrow> v(pool);
        v.emplace_back(17);
        while (v.size() < v.capacity()) v.emplace_back(23);
        const auto size = v.size();
        const auto live = VecThrow::live;
        VecThrow::copies = 2;
        bool threw = false;
        try { v.push_back(v[0]); } catch (const InjectedFailure&) { threw = true; }
        VecThrow::copies = 0;
        check(threw && v.size() == size && v[0].id == 17 && VecThrow::live == live,
              "vector alias growth copy failure must roll back");
    }
    check(VecThrow::live == 0, "vector failed growth must not leak");
}

struct ThrowScratch {
    static inline int made = 0, failures = 2;
    ThrowScratch() { ++made; }
    void clear() { if (failures > 0) { --failures; throw InjectedFailure{}; } }
};
int main() try {
    {
        using Pool = ThreadScratch<ThrowScratch>;
        for (int j = 0; j < 2; ++j) {
            try {
                Pool::acquire();
                check(false, "clear failure expected");
            } catch (const InjectedFailure&) {}
        }
        for (int j = 0; j < 5; ++j) { auto lease = Pool::acquire(); }
        check(ThrowScratch::made == 1, "clear leaked a slot or eager second slot");
        auto a = Pool::acquire(), b = Pool::acquire(), c = Pool::acquire();
        a = std::move(c);
        auto d = Pool::acquire();
        check(ThrowScratch::made == 3 && !c && &*d != &*b, "nested scratch move assignment");
        PooledBuffer buf(BlockMemPool::global());
        buf.assign(std::string(65536, 'x'));
        auto ptr = buf.data();
        auto cap = buf.capacity();
        buf.assign(buf.view().substr(1, 1024));
        check(buf.view() == std::string(1024, 'x'), "self assignment");
        for (int j = 0; j < 100; ++j) buf.assign(std::string(1024, 'y'));
        check(buf.data() == ptr && buf.capacity() == cap, "assign must retain capacity");
        buf.assign({});
        check(buf.empty() && buf.data() == ptr, "empty assign");
        std::string grown(cap + 1, 'z');
        buf.assign(grown);
        check(buf.view() == grown && buf.capacity() > cap, "assign growth");
    }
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
    binaryBuffersAndPoolLimits();
    blockPoolReclaim();
    objectPoolReclaim();
    taggedInlineStringAndVector();
    stringNumericConversions();
    transparentStringLookup();
    transparentLookupAdvanced();
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
