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
#include <thread>
#include <vector>

static void check(bool ok) {
    if (!ok) { std::cerr << "pool locality check failed\n"; std::abort(); }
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

// Lock a preferred shard in the test to exercise borrowing deterministically.
struct PoolLocalityTestAccess {
    static void lockBlock(std::size_t cpu, unsigned sizeClass) {
        auto& pool = BlockMemPool::global();
        pool._bucketPtrs[pool.bucketSlot(sizeClass, pool.kMaxShards + cpu)].load()->lock.writeLock();
    }
    static void unlockBlock(std::size_t cpu, unsigned sizeClass) {
        auto& pool = BlockMemPool::global();
        pool._bucketPtrs[pool.bucketSlot(sizeClass, pool.kMaxShards + cpu)].load()->lock.writeUnlock();
    }
    static std::size_t blockShard(const BlockMemPool::ByteBlock& block) {
        return block._segment->ownerShard - BlockMemPool::kMaxShards;
    }
    static std::size_t blockDomain(const BlockMemPool::ByteBlock& block) {
        return block._segment->ownerCluster;
    }
    template<class T> static std::size_t objectDomain(T* slot) {
        using Pool = SegmentedObjectPool<T>;
        const auto tag = Pool::slotOwner(slot);
        check(tag != 0);
        const auto index = (tag & 1) ? tag >> 1 :
            reinterpret_cast<typename Pool::LocalCache::Owner*>(tag)->shard;
        return Pool::instance().shardCtrl_->localShards.load()->slots[index].load()->ownerCluster;
    }
    template<class T> static void lockObject(std::size_t cpu) {
        auto& pool = SegmentedObjectPool<T>::instance();
        pool.shardCtrl_->localShards.load()->slots[cpu].load()->lock.lock();
    }
    template<class T> static void unlockObject(std::size_t cpu) {
        auto& pool = SegmentedObjectPool<T>::instance();
        pool.shardCtrl_->localShards.load()->slots[cpu].load()->lock.unlock();
    }
    template<class T> static std::size_t objectShard(T* slot) {
        const auto tag = SegmentedObjectPool<T>::slotOwner(slot);
        check((tag & 1) != 0);
        return tag >> 1;
    }
};

// Exercise the ownership protocol independently of the host's affinity support.
// Production registration verifies the OS mask; only this test injects a context.
static void simulate(const bh_pool::PoolThreadContext& c) {
    bh_pool::poolThreadContextValue = c;
}

struct Held {
    std::vector<BlockMemPool::ByteBlock> blocks;
    std::vector<std::shared_ptr<Item>> objects;
};

int main() {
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
        check(PoolLocalityTestAccess::objectShard(borrowedObject) == sibling.localShardId);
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

    // A different thread on the same shard returns directly, even while
    // the original cache remains open.
    struct TestCacheTag {};
    using TestCache = bh_pool::detail::PoolLocalCache<TestCacheTag, int, 1>;
    std::atomic<int> returned{0};
    auto giveBack = +[](void* p, int) noexcept { ++*static_cast<std::atomic<int>*>(p); };
    simulate(a);
    auto* cacheOwner = TestCache::owner(&returned, giveBack, a.localShardId);
    TestCache::reserve(cacheOwner, 0, 1);
    int token = 0;
    check(TestCache::pop(cacheOwner, 0, token));
    std::thread sameShard([&] { simulate(a); TestCache::recycle(cacheOwner, 0, token); });
    sameShard.join();
    check(returned.load() == 1);
    TestCache::flushCurrent();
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
    check(pool.atomic_stats().totalSegments == 2);
#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
    check(pool.localityStats().size() == 2);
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
    mixed[0] = BlockMemPool::global().allocate(256);
    mixed[1] = BlockMemPool::global().allocate(512);
    check(mixed[0].bytes() == small && mixed[1].bytes() == big);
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
                other.held = {};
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
