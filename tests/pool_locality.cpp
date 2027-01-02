// SPDX-License-Identifier: MIT
#define BH_POOL_TEST_ACCESS 1
#include <BHCppHPToolKit/MultiThreadAndMutex/BHLocks.hpp>
#include <BHCppHPToolKit/Memory/BlockMemPool.hpp>
#include <BHCppHPToolKit/Memory/SegmentedShared.hpp>
#include <atomic>
#include <array>
#include <cstdlib>
#include <future>
#include <iostream>
#include <stdexcept>
#include <source_location>
#include <thread>
#include <vector>

static void check(bool ok, std::source_location where = std::source_location::current()) {
    if (!ok) { std::cerr << "pool locality check failed at " << where.line() << '\n'; std::abort(); }
}

static void checkRawAllocations() {
    for (bool synchronized : {false, true}) {
        BlockMemPool pool(16, 4096, 1, synchronized);
        check(pool.allocateRaw(0) == nullptr);
        pool.deallocateRaw(nullptr);
        bool rejected = false;
        try { (void)pool.allocateRaw(std::numeric_limits<std::size_t>::max()); }
        catch (const std::bad_alloc&) { rejected = true; }
        check(rejected);
        std::vector<void*> pointers;
        for (unsigned i = 1; i <= 400; ++i) {
            const auto bytes = 1 + (i * 137) % 8192;
            auto* p = static_cast<unsigned char*>(pool.allocateRaw(bytes));
            check(reinterpret_cast<std::uintptr_t>(p) % alignof(std::max_align_t) == 0);
            std::memset(p, static_cast<int>(i & 255), bytes);
            pointers.push_back(p);
            auto shared = pool.allocate(bytes, true);
            auto copy = shared;
            check(copy.use_count() == 2 && copy.bytes()[0] == 0);
        }
        auto release = [&] {
            for (unsigned i = 0; i < pointers.size(); ++i) {
                auto* p = static_cast<unsigned char*>(pointers[i]);
                check(p[0] == ((i + 1) & 255));
                pool.deallocateRaw(p);
            }
        };
        if (synchronized) { std::thread remote(release); remote.join(); }
        else release();
        PoolReclaimPolicy policy;
        policy.keepIdleSegments = 0;
        policy.idleCooldownMs = 0;
        policy.maxReclaimPerCall = 0;
        (void)pool.reclaim(poolNowMs(), policy);
    }
    auto& global = BlockMemPool::global();
    std::vector<void*> pointers;
    for (unsigned i = 0; i < 2048; ++i) pointers.push_back(global.allocateRaw(1 + i % 1024));
    std::thread remote([&] { for (auto* p : pointers) global.deallocateRaw(p); });
    remote.join();
    BlockMemPool::flushCurrentPoolCache();
}

struct alignas(128) Item {
    inline static std::atomic<int> live{0};
    int value;
    explicit Item(int v) : value(v) {
        if (v < 0) throw std::runtime_error("constructor failure");
        ++live;
    }
    ~Item() { --live; }
};
struct LargeTopologyItem { int value; explicit LargeTopologyItem(int v) : value(v) {} };
struct BorrowItem { int value; };
struct HarvestItem { std::uint64_t value; };

// Lock a preferred shard in the test to exercise borrowing deterministically.
struct PoolLocalityTestAccess {
    static void checkBoundedObjectHarvest() {
        using Pool = SegmentedObjectPool<HarvestItem>;
        auto& pool = Pool::instance();
        for (bool batch : {false, true}) {
            std::array<HarvestItem*, 160> slots{};
            check(pool.atomicAllocSlotsBatch(slots.data(), slots.size()) == slots.size());
            auto* segment = Pool::segmentFromPtr(slots[0]);
            for (auto* slot : slots) check(Pool::segmentFromPtr(slot) == segment);
            std::thread remote([&] {
                if (batch) pool.atomicFreeSlotsBatch(slots.data(), slots.size());
                else for (auto* slot : slots) pool.atomic_deallocate_storage(slot);
            });
            remote.join();
            check(Pool::harvestRemote(segment) == Pool::kRemoteHarvestBatch);
            check(segment->remotePending != nullptr);
            auto* reused = pool.atomic_allocate_storage();
            pool.atomic_deallocate_storage(reused);
            pool.flushCurrentPoolCache();
            check(pool.atomic_stats().liveObjects == 0);
        }
    }

    static void checkSegmentLayoutAndPurge(bool synchronized) {
        BlockMemPool pool(16, 4096, 1, synchronized);
        auto block = pool.allocate(48, true);
        auto* segment = block._segment;
        auto* data = block.bytes();
        check(reinterpret_cast<std::uintptr_t>(segment) % 65536 == 0);
        check(reinterpret_cast<std::uintptr_t>(data) % multi_platforms::os_page_size() == 0);
        data[0] = 42;
        block = {};
        PoolReclaimPolicy keep;
        keep.keepIdleSegments = 1;
        keep.idleCooldownMs = 0;
        keep.maxReclaimPerCall = 0;
        auto result = pool.reclaim(poolNowMs(), keep);
        check(result.segments == 0 && segment->purged.load());
        auto reused = pool.allocate(48, true);
        check(reused.bytes() == data && reused.bytes()[0] == 0 && !segment->purged.load());
        reused = {};
        keep.keepIdleSegments = 0;
        check(pool.reclaim(poolNowMs(), keep).segments == 1);
    }
    static void checkClasses() {
        using Classes = block_pool_detail::BlockSizeClasses;
        for (unsigned i = 0; i < Classes::count; ++i) {
            const auto size = Classes::bytes(i);
            check(BlockMemPool::sizeClass(size) == i);
            if (i) check(BlockMemPool::sizeClass(Classes::bytes(i - 1) + 1) == i);
        }
        check(Classes::bytes(Classes::count - 1) == BlockMemPool::maxBlockBytes);
    }
    static bool hasBlockOwner() { return BlockMemPool::LocalCache::current() != nullptr; }
    static void checkRoutingChange() {
        auto& pool = BlockMemPool::global();
        bh_pool::configurePoolLocality(bh_pool::PoolLocalityMode::LocalCache);
        auto cached = pool.allocate(48);
        check(cached._segment->cacheOwner.load() != nullptr);
        std::thread change([] { bh_pool::configurePoolLocality(bh_pool::PoolLocalityMode::Legacy); });
        change.join();
        BlockMemPool::CacheToken token;
        check(!BlockMemPool::LocalCache::fastPop(&pool, pool.sizeClass(48), token));
        auto direct = pool.allocate(48);
        check(direct._segment->cacheOwner.load() == nullptr);
        bh_pool::configurePoolLocality(bh_pool::PoolLocalityMode::LocalCache);
        cached = {};
        direct = {};
        BlockMemPool::flushCurrentPoolCache();
        auto again = pool.allocate(48);
        const auto shards = pool.shardCount();
        pool.setShardCount(shards == 1 ? 2 : 1);
        check(!BlockMemPool::LocalCache::fastPop(&pool, pool.sizeClass(48), token));
        auto rerouted = pool.allocate(48);
        pool.setShardCount(shards);
    }
    static void lockBlock(std::size_t cpu, unsigned sizeClass) {
        auto& pool = BlockMemPool::global();
        pool._bucketPtrs[pool.bucketSlot(pool.sizeClass(std::size_t{1} << sizeClass), pool.kMaxShards + cpu)].load()->lock.writeLock();
    }
    static void unlockBlock(std::size_t cpu, unsigned sizeClass) {
        auto& pool = BlockMemPool::global();
        pool._bucketPtrs[pool.bucketSlot(pool.sizeClass(std::size_t{1} << sizeClass), pool.kMaxShards + cpu)].load()->lock.writeUnlock();
    }
    static std::size_t blockShard(const BlockMemPool::ByteBlock& block) {
        return block._segment->ownerShard - BlockMemPool::kMaxShards;
    }
    static std::size_t blockDomain(const BlockMemPool::ByteBlock& block) {
        return block._segment->ownerCluster;
    }
    template<class T> static std::size_t objectDomain(T* slot) {
        using Pool = SegmentedObjectPool<T>;
        auto* seg = Pool::segmentFromPtr(slot);
        check(seg != nullptr);
        return seg->domainIndex;
    }
    template<class T> static void lockObject(std::size_t) {}
    template<class T> static void unlockObject(std::size_t) {}
    template<class T> static std::size_t objectShard(T* slot) {
        using Pool = SegmentedObjectPool<T>;
        auto* seg = Pool::segmentFromPtr(slot);
        check(seg != nullptr);
        return seg->ownerShard;
    }
};

// Exercise the ownership protocol independently of the host's affinity support.
// Production registration verifies the OS mask; only this test injects a context.
static void simulate(const bh_pool::PoolThreadContext& c) {
    if (bh_pool::poolThreadContextValue.bound != c.bound ||
        bh_pool::poolThreadContextValue.localShardId != c.localShardId)
        bh_pool::flushPoolThreadCaches();
    bh_pool::poolThreadContextValue = c;
}

struct Held {
    std::vector<BlockMemPool::ByteBlock> blocks;
    std::vector<std::shared_ptr<Item>> objects;
};

int main() {
    checkRawAllocations();
    PoolLocalityTestAccess::checkBoundedObjectHarvest();
    PoolLocalityTestAccess::checkClasses();
    PoolLocalityTestAccess::checkRoutingChange();
    PoolLocalityTestAccess::checkSegmentLayoutAndPurge(false);
    PoolLocalityTestAccess::checkSegmentLayoutAndPurge(true);
    // Unbound threads use the same cache and may release after the owner exits.
    {
        bh_pool::configurePoolLocality(bh_pool::PoolLocalityMode::LocalCache);
        std::vector<BlockMemPool::ByteBlock> blocks(256);
        std::thread producer([&] {
            for (auto& block : blocks) block = BlockMemPool::global().allocate(48, true);
            check(PoolLocalityTestAccess::hasBlockOwner());
        });
        producer.join();
        for (auto& block : blocks) {
            check(block.use_count() == 1 && block.byte_capacity() == 48);
            block = {};
        }
    }
    std::vector<multi_platforms::CPUCoreInfo> cpus{
        {7, multi_platforms::CPUCoreType::Unknown, 4, 44, 3},
        {2, multi_platforms::CPUCoreType::Unknown, 1, 17, 0},
        {9, multi_platforms::CPUCoreType::HyperThread, 1, 17, 0},
        {11, multi_platforms::CPUCoreType::Unknown, 8, 17, 0}};
    bh_pool::PoolTopology topology(cpus);
    check(topology.size() == 4 && !topology.find(3));
    const auto a = *topology.find(2), b = *topology.find(7);
    check(a.localShardId == 0 && b.localShardId == bh_pool::poolShardsPerCpu && a.clusterIndex != b.clusterIndex);
    check(topology.find(9)->clusterIndex == a.clusterIndex && a.clusterCount == 2);
    const auto sibling = *topology.find(11);
    check(a.siblingCount > 0 && a.siblingShards[0] == sibling.localShardId);
    for (std::size_t i = 0; i < a.siblingCount; ++i) check(a.siblingShards[i] != b.localShardId);
    std::vector<multi_platforms::CPUCoreInfo> many;
    for (unsigned i = 0; i < 90; ++i)
        many.push_back({i * 3, multi_platforms::CPUCoreType::Unknown, i, i + 100, i / 20});
    bh_pool::PoolTopology large(many);
    check(large.find(267)->clusterIndex == 89 && large.find(267)->clusterCount == 90);

    // Multiple roles pinned to one CPU receive distinct stable lanes until
    // occupied, then share the least used lane. Released lanes are reused.
    bh_pool::PoolShardRegistry registry(cpus);
    std::array<std::size_t, 5> bases{}, lanes{};
    for (std::size_t i = 0; i < lanes.size(); ++i) {
        bh_pool::PoolThreadContext ctx;
        check(registry.acquire(2, ctx, bases[i], lanes[i]));
        check(ctx.localShardId == a.localShardId + lanes[i]);
        for (std::size_t j = 0; j < ctx.siblingCount; ++j)
            check(ctx.siblingShards[j] != ctx.localShardId);
    }
    check(lanes[0] == 0 && lanes[1] == 1 && lanes[2] == 2 && lanes[3] == 3 && lanes[4] == 0);
    registry.release(bases[1], lanes[1]);
    bh_pool::PoolThreadContext reused;
    check(registry.acquire(2, reused, bases[1], lanes[1]) && lanes[1] == 1);
    for (std::size_t i = 0; i < lanes.size(); ++i) registry.release(bases[i], lanes[i]);

    // Warm both shards, then hold the preferred lock while allocating.
    // Both modes must borrow from the same L3 and release to the real shard.
    bh_pool::configurePoolLocality(bh_pool::PoolLocalityMode::Topology);
    simulate(a);
    auto warmA = BlockMemPool::global().allocate(1024);
    auto& borrowPool = SegmentedObjectPool<BorrowItem>::instance();
    auto* objectA = borrowPool.atomic_allocate_storage();
    simulate(sibling);
    auto warmB = BlockMemPool::global().allocate(1024);
    auto* objectB = borrowPool.atomic_allocate_storage();
    simulate(b);
    auto otherBlock = BlockMemPool::global().allocate(1024);
    auto* otherObject = borrowPool.atomic_allocate_storage();
    // Force a populated foreign CCX to the front of the probe list. Even
    // malformed input must be rejected by the actual bucket/shard check.
    auto forced = a;
    forced.siblingCount = 2;
    forced.siblingShards[0] = b.localShardId;
    forced.siblingShards[1] = sibling.localShardId;
    for (auto mode : {bh_pool::PoolLocalityMode::Topology, bh_pool::PoolLocalityMode::LocalCache}) {
        bh_pool::configurePoolLocality(mode);
        simulate(forced);
        bh_pool::flushPoolThreadCaches();
        PoolLocalityTestAccess::lockBlock(a.localShardId, 10);
        auto borrowed = BlockMemPool::global().allocate(1024, true);
        check(PoolLocalityTestAccess::blockShard(borrowed) == sibling.localShardId);
        check(borrowed.bytes()[0] == 0);
        borrowed = {};
        PoolLocalityTestAccess::unlockBlock(a.localShardId, 10);
        PoolLocalityTestAccess::lockObject<BorrowItem>(a.localShardId);
        auto* borrowedObject = borrowPool.atomic_allocate_storage();
        check(PoolLocalityTestAccess::objectDomain(borrowedObject) == a.clusterIndex);
        borrowPool.atomic_deallocate_storage(borrowedObject);
        PoolLocalityTestAccess::unlockObject<BorrowItem>(a.localShardId);
    }
    borrowPool.atomic_deallocate_storage(otherObject);
    otherBlock = {};
    borrowPool.atomic_deallocate_storage(objectA);
    borrowPool.atomic_deallocate_storage(objectB);
    warmA = {}; warmB = {};
    bh_pool::unregisterPoolThread();

    // Exercise real lane selection. Eight roles per CPU force sharing of
    // all four lanes. Verify every allocation, including contested refills.
    for (auto mode : {bh_pool::PoolLocalityMode::Topology, bh_pool::PoolLocalityMode::LocalCache}) {
        bh_pool::configurePoolLocality(mode);
        SmartBarrier ready(16);
        std::array<std::thread, 16> roles;
        for (unsigned id = 0; id < roles.size(); ++id) roles[id] = std::thread([&, id] {
            bh_pool::PoolThreadContext ctx;
            std::size_t base, lane;
            check(registry.acquire(id % 2 ? 2 : 7, ctx, base, lane));
            simulate(ctx);
            ready.arrive_and_wait();
            std::array<BlockMemPool::ByteBlock, 24> blocks;
            std::array<BorrowItem*, 24> objects;
            for (int pass = 0; pass < 40; ++pass) {
                for (unsigned i = 0; i < blocks.size(); ++i) {
                    blocks[i] = BlockMemPool::global().allocate(1024);
                    objects[i] = borrowPool.atomic_allocate_storage();
                    check(PoolLocalityTestAccess::blockDomain(blocks[i]) == ctx.clusterIndex);
                    check(PoolLocalityTestAccess::objectDomain(objects[i]) == ctx.clusterIndex);
                }
                blocks = {};
                for (auto* item : objects) borrowPool.atomic_deallocate_storage(item);
                if (pass % 4 == 0) bh_pool::flushPoolThreadCaches();
            }
            bh_pool::unregisterPoolThread();
            registry.release(base, lane);
        });
        for (auto& role : roles) role.join();
        check(borrowPool.atomic_stats().liveObjects == 0);
    }

    // Remote producers can publish more than a bounded queue's capacity.
    // Closing with a pending batch must return each reservation exactly once.
    struct TestCacheTag {};
    using TestCache = bh_pool::detail::PoolLocalCache<TestCacheTag, void*, 1, 32>;
    struct alignas(16) Node { void* words[2]; };
    std::array<Node, 160> nodes{};
    std::atomic<int> returned{0};
    auto giveBack = +[](void* p, void*) noexcept { ++*static_cast<std::atomic<int>*>(p); };
    simulate(a);
    auto* cacheOwner = TestCache::owner(&returned, giveBack, a.localShardId);
    for (auto& node : nodes) {
        TestCache::reserve(cacheOwner, 0, &node);
        void* token = nullptr;
        check(TestCache::pop(cacheOwner, 0, token) && token == &node);
    }
    std::array<std::thread, 2> producers;
    for (unsigned i = 0; i < producers.size(); ++i) producers[i] = std::thread([&, i] {
        bh_pool::RemoteFreeBatch batch;
        for (unsigned j = i; j < 144; j += 2) TestCache::recycle(cacheOwner, 0, &nodes[j]);
    });
    for (auto& producer : producers) producer.join();
    void* token = nullptr;
    Node localNode{};
    TestCache::reserve(cacheOwner, 0, &localNode);
    check(TestCache::pop(cacheOwner, 0, token));
    for (unsigned i = 0; i < 1024; ++i) {
        TestCache::recycle(cacheOwner, 0, token);
        check(TestCache::pop(cacheOwner, 0, token));
    }
    check(cacheOwner->remoteHead.load() == nullptr);
    check(cacheOwner->pending != nullptr);
    check(returned.load() == 0);
    TestCache::recycle(cacheOwner, 0, token);
    check(TestCache::pop(cacheOwner, 0, token));
    TestCache::recycle(cacheOwner, 0, token);
    std::promise<void> pending, resume;
    auto proceed = resume.get_future();
    std::thread delayed([&] {
        bh_pool::RemoteFreeBatch batch;
        for (unsigned i = 144; i < nodes.size(); ++i) TestCache::recycle(cacheOwner, 0, &nodes[i]);
        pending.set_value();
        proceed.wait();
    });
    pending.get_future().wait();
    TestCache::flushCurrent();
    resume.set_value();
    delayed.join();
    check(returned.load() == static_cast<int>(nodes.size() + 1));
    bh_pool::unregisterPoolThread();

    // The launcher's CPU set can exceed the list visible to the first
    // allocating thread. High IDs must not silently use legacy buckets.
    auto high = a;
    high.localShardId = multi_platforms::getCPUCoreInfos().size() * bh_pool::poolShardsPerCpu + 1;
    high.shardCount = high.localShardId + 1;
    simulate(high);
    bh_pool::configurePoolLocality(bh_pool::PoolLocalityMode::Topology);
    {
        BlockMemPool limited(64, 4096, 1, true, 0, true);
        auto block = limited.allocate(128);
        check(block.capacity() >= 128);
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
        check(limited.localityStats().size() == 1);
#endif
        // Stale IDs outside this pool must not route through a legacy shard.
        high.localShardId = high.shardCount++;
        simulate(high);
        try { (void)limited.allocate(128); std::abort(); }
        catch (const std::invalid_argument&) {}
    }
    bh_pool::unregisterPoolThread();

    // Same domain, sparse CPU IDs. Switching CPU must invalidate both TLS
    // lookup hints, even when the domain index stays the same.
    auto& pool = SegmentedObjectPool<Item>::instance();
    bh_pool::configurePoolLocality(bh_pool::PoolLocalityMode::Topology);
    simulate(a);
    auto* first = pool.atomic_allocate_storage();
    auto firstBlock = BlockMemPool::global().allocate(256);
    simulate(*topology.find(9));
    auto* second = pool.atomic_allocate_storage();
    auto secondBlock = BlockMemPool::global().allocate(256);
    // Same L3 domain: the abandoned segment from CPU 2 is adopted in O(1) by CPU 9.
    check(pool.atomic_stats().totalSegments == 1);
    check(SegmentedObjectPool<Item>::kObjectOverheadBytes == 0);
    check(PoolLocalityTestAccess::objectDomain(second) == topology.find(9)->clusterIndex);
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
    check(pool.localityStats().size() == 1);
    std::size_t blockShards = 0;
    for (const auto& sample : BlockMemPool::global().localityStats())
        if (sample.sizeClass == 8) ++blockShards;
    check(blockShards == 2);
#endif
    bh_pool::unregisterPoolThread();
    bh_pool::configurePoolLocality(bh_pool::PoolLocalityMode::Legacy);
    std::thread unbound([&] {
        auto* legacy = pool.atomic_allocate_storage();
        pool.atomic_deallocate_storage(second);
        pool.atomic_deallocate_storage(legacy);
        pool.atomic_deallocate_storage(first);
        firstBlock = {};
        secondBlock = {};
    });
    unbound.join();
    check(pool.atomic_stats().liveObjects == 0);

    for (auto mode : {bh_pool::PoolLocalityMode::Legacy, bh_pool::PoolLocalityMode::Topology,
                      bh_pool::PoolLocalityMode::LocalCache}) {
        bh_pool::configurePoolLocality(mode);
        std::promise<Held> produced;
        auto result = produced.get_future();
        std::promise<void> resume;
        auto proceed = resume.get_future();
        std::thread owner([&] {
            simulate(a);
            Held held;
            for (int i = 0; i < 160; ++i) {
                auto block = BlockMemPool::global().allocate(100, true);
                check(block.bytes()[0] == 0);
                block.bytes()[0] = static_cast<unsigned char>(i);
                held.blocks.push_back(block);
                held.objects.push_back(make_segmented_shared<Item>(i));
            }
            try { (void)make_segmented_shared<Item>(-1); std::abort(); }
            catch (const std::runtime_error&) {}
            produced.set_value(std::move(held));
            proceed.wait();
            // Drain remote returns and exercise the same shard again.
            for (int i = 0; i < 40; ++i) {
                auto p = make_segmented_shared<Item>(i);
                auto q = BlockMemPool::global().allocate(100);
                check(p->value == i && q.capacity() >= 100);
            }
        });
        Held held = result.get();
        simulate(b);
        // More than the bounded queue capacity forces synchronous fallback.
        for (int i = 0; i < 120; ++i) {
            check(held.blocks[i].bytes()[0] == static_cast<unsigned char>(i));
            check(held.objects[i]->value == i);
            held.blocks[i] = {};
            held.objects[i].reset();
        }
        resume.set_value();
        owner.join(); // remaining references outlive their allocating thread
        for (int i = 120; i < 160; ++i) {
            check(held.blocks[i].bytes()[0] == static_cast<unsigned char>(i));
            check(held.objects[i]->value == i);
        }
        held = {};
        BlockMemPool::flushCurrentPoolCache();
        SegmentedObjectPool<Item>::instance().flushCurrentPoolCache();
        check(Item::live.load() == 0);
    }

    // Exhaust both local stacks. A mixed remote burst must replenish each
    // class exactly once, including the prefix matching the first key.
    simulate(a);
    std::array<BlockMemPool::ByteBlock, 16> mixed;
    for (unsigned i = 0; i < 16; ++i)
        mixed[i] = BlockMemPool::global().allocate(i % 2 ? 512 : 256);
    auto* small = mixed[0].bytes();
    auto* big = mixed[1].bytes();
    std::thread remote([&] { mixed[0] = {}; mixed[1] = {}; });
    remote.join();
    bool foundSmall = false, foundBig = false;
    std::vector<BlockMemPool::ByteBlock> refill;
    for (unsigned i = 0; i < 128 && !(foundSmall && foundBig); ++i) {
        auto block = BlockMemPool::global().allocate(i % 2 ? 512 : 256);
        foundSmall |= block.bytes() == small;
        foundBig |= block.bytes() == big;
        refill.push_back(std::move(block));
    }
    check(foundSmall && foundBig);
    refill.clear();
    mixed = {};
    bh_pool::unregisterPoolThread();

    // Race the last two releases of a full segment against reclamation.
    // Both slots belong to the same bucket and together fill one page.
    {
        BlockMemPool shared(64, 4096, 1, true, 1, true);
        bh_pool::configurePoolLocality(bh_pool::PoolLocalityMode::Topology);
        simulate(a);
        std::array<BlockMemPool::ByteBlock, 2> slots;
        // Make the ownership transfer explicit. The rendezvous aligns the
        // two frees, but never protects the pool or serializes reclamation.
        std::array<std::atomic<bool>, 2> ready{};
        SmartBarrier releaseTogether(2);
        constexpr int rounds = 1024;
        auto dropSlot = [&](unsigned i) {
            for (int n = 0; n < rounds; ++n) {
                ready[i].wait(false, std::memory_order_acquire);
                auto mine = std::move(slots[i]);
                releaseTogether.arrive_and_wait();
                mine = {};
                if (i) shared.clear();
                else shared.reclaim(poolNowMs(), {0, 0, 0, 0, false});
                ready[i].store(false, std::memory_order_release);
                ready[i].notify_one();
            }
        };
        std::thread left(dropSlot, 0), right(dropSlot, 1);
        for (int n = 0; n < rounds; ++n) {
            for (auto& flag : ready) flag.wait(true, std::memory_order_acquire);
            for (auto& slot : slots) slot = shared.allocate(shared.pageSize() / 2);
            check(slots[0].bytes() != slots[1].bytes());
            for (auto& flag : ready) {
                flag.store(true, std::memory_order_release);
                flag.notify_one();
            }
        }
        left.join();
        right.join();
        shared.clear();
        check(shared.stats().totalSegments == 0);
        bh_pool::unregisterPoolThread();
    }

    // Change the mode with outstanding slots; their original owner still wins.
    bh_pool::configurePoolLocality(bh_pool::PoolLocalityMode::LocalCache);
    simulate(a);
    auto block = BlockMemPool::global().allocate(64);
    auto object = make_segmented_shared<Item>(42);
    bh_pool::configurePoolLocality(bh_pool::PoolLocalityMode::Legacy);
    BlockMemPool::flushCurrentPoolCache();
    SegmentedObjectPool<Item>::instance().flushCurrentPoolCache();
    block = {};
    object.reset();
    bh_pool::unregisterPoolThread();
    SegmentedObjectPool<Item>::instance().atomic_reclaimIdle();
    PoolReclaimPolicy idle;
    idle.keepIdleSegments = 0;
    idle.idleCooldownMs = 0;
    idle.maxReclaimPerCall = 0;
    (void)BlockMemPool::global().reclaim(poolNowMs(), idle);
    check(Item::live.load() == 0);

    bh_pool::configurePoolLocality(bh_pool::PoolLocalityMode::LocalCache);
    for (unsigned i = 0; i < 90; ++i) {
        simulate(*large.find(i * 3));
        auto p = make_segmented_shared<LargeTopologyItem>(static_cast<int>(i));
        check(p->value == static_cast<int>(i));
    }
    bh_pool::unregisterPoolThread();
    // Each allocate_shared control block type owns its own topology shards.
    check(Item::live.load() == 0);
    SmartBarrier barrier(8);
    struct Mailbox { SmartLock mailboxLock; Held held; };
    std::array<Mailbox, 8> exchange;
    std::vector<std::thread> threads;
    for (unsigned i = 0; i < 8; ++i) threads.emplace_back([&, i] {
        simulate(i % 2 ? a : b);
        for (int round = 0; round < 100; ++round) {
            {
                SmartLock::Guard lock(exchange[i].mailboxLock);
                auto& held = exchange[i].held;
                for (int j = 0; j < 16; ++j) {
                    held.blocks.push_back(BlockMemPool::global().allocate(128));
                    held.objects.push_back(make_segmented_shared<Item>(round));
                }
            }
            barrier.arrive_and_wait();
            {
                auto& other = exchange[(i + 7) % 8];
                SmartLock::Guard lock(other.mailboxLock);
                if (round % 2) {
                    bh_pool::RemoteFreeBatch batch;
                    other.held = {};
                } else {
                    other.held = {};
                }
            }
            barrier.arrive_and_wait();
        }
        bh_pool::unregisterPoolThread();
    });
    for (auto& thread : threads) thread.join();
    check(Item::live.load() == 0);
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
    bool blockCounted = false, objectCounted = false, remoteCounted = false;
    for (const auto& sample : bh_pool::poolLocalityStats()) {
        blockCounted |= sample.pool == "BlockMemPool" && sample.allocations > 0;
        objectCounted |= sample.pool != "BlockMemPool" && sample.allocations > 0;
        remoteCounted |= sample.remoteFrees > 0;
    }
    check(blockCounted && objectCounted && remoteCounted);
#endif
}
