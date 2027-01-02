#include <BHCppHPToolKit/HPContainer/PooledVector.hpp>
#include <BHCppHPToolKit/Memory/SegmentedObjectPool.hpp>
#include <BHCppHPToolKit/Memory/SegmentedShared.hpp>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>
#if defined(BH_BENCH_MIMALLOC)
#include <mimalloc.h>
#endif

struct alignas(16) Obj32 {
    std::uint64_t a, b, c, d;
    explicit Obj32(std::uint64_t v = 0) noexcept : a(v), b(v + 1), c(v + 2), d(v + 3) {}
    void mark_in_use() noexcept {}
};

static double nowNs() {
    using Clock = std::chrono::steady_clock;
    return std::chrono::duration<double, std::nano>(Clock::now().time_since_epoch()).count();
}

int main() {
    constexpr std::size_t kBatch = 256;
    constexpr std::size_t kRounds = 20000;
    constexpr std::size_t kTotalOps = kBatch * kRounds;

    std::printf("=== SegmentedObjectPool Batch Comparison (Obj32, %zu ops, batch=%zu) ===\n",
                kTotalOps, kBatch);

    auto& pool = SegmentedObjectPool<Obj32>::instance();
    // Pre-create ~50% fragmentation holes in the active segment before testing reuse.
    constexpr std::size_t kFragCount = 1024;
    std::array<Obj32*, kFragCount> fragBase{};
    pool.atomicAllocObjectsBatch(fragBase, false, std::uint64_t{1});
    std::array<Obj32*, kFragCount / 2> fragHoles{};
    for (std::size_t i = 0; i < kFragCount / 2; ++i) {
        fragHoles[i] = fragBase[i * 2];
        fragBase[i * 2] = nullptr;
    }
    pool.atomicFreeObjectsBatch(fragHoles);
    const auto segsBefore = pool.atomic_stats().totalSegments;

    // 1. Raw pointer batch: std::array vs PooledVector, reuse=true vs reuse=false (on fragmented segment).
    {
        std::array<Obj32*, kBatch> arr{};
        double t0 = nowNs();
        for (std::size_t r = 0; r < kRounds; ++r) {
            pool.atomicAllocObjectsBatch(arr, true, static_cast<std::uint64_t>(r));
            asm volatile("" : "+r"(arr[0]));
            pool.atomicFreeObjectsBatch(arr);
        }
        double t1 = nowNs();
        const auto segsReuseTrue = pool.atomic_stats().totalSegments;
        std::printf("  raw std::array   (reuse=1, frag): %6.2f ns/op  (segs: %u -> %u)\n",
                    (t1 - t0) / kTotalOps, segsBefore, segsReuseTrue);

        t0 = nowNs();
        for (std::size_t r = 0; r < kRounds; ++r) {
            pool.atomicAllocObjectsBatch(arr, false, static_cast<std::uint64_t>(r));
            asm volatile("" : "+r"(arr[0]));
            pool.atomicFreeObjectsBatch(arr);
        }
        t1 = nowNs();
        const auto segsReuseFalse = pool.atomic_stats().totalSegments;
        std::printf("  raw std::array   (reuse=0, frag): %6.2f ns/op  (segs: %u -> %u)\n",
                    (t1 - t0) / kTotalOps, segsReuseTrue, segsReuseFalse);

        PooledVector<Obj32*> vec;
        t0 = nowNs();
        for (std::size_t r = 0; r < kRounds; ++r) {
            pool.atomicAllocObjectsBatch(vec, kBatch, true, static_cast<std::uint64_t>(r));
            asm volatile("" : "+r"(vec[0]));
            pool.atomicFreeObjectsBatch(vec);
        }
        t1 = nowNs();
        std::printf("  raw PooledVector (reuse=1, frag): %6.2f ns/op\n", (t1 - t0) / kTotalOps);
    }

    // 2. Smart pointer batch: unique vs shared (object + control block combined), std::array vs PooledVector.
    {
        std::array<SegmentedUniquePtr<Obj32>, kBatch> uArr;
        double t0 = nowNs();
        for (std::size_t r = 0; r < kRounds; ++r) {
            makeUniqueBatch(uArr, true, static_cast<std::uint64_t>(r));
            asm volatile("" : "+r"(uArr[0]));
            for (auto& p : uArr) p.reset();
        }
        double t1 = nowNs();
        std::printf("  unique std::array   (reuse=1)   : %6.2f ns/op\n", (t1 - t0) / kTotalOps);

        PooledVector<SegmentedUniquePtr<Obj32>> uVec;
        t0 = nowNs();
        for (std::size_t r = 0; r < kRounds; ++r) {
            makeUniqueBatch(uVec, kBatch, true, static_cast<std::uint64_t>(r));
            asm volatile("" : "+r"(uVec[0]));
            uVec.clear();
        }
        t1 = nowNs();
        std::printf("  unique PooledVector (reuse=1)   : %6.2f ns/op\n", (t1 - t0) / kTotalOps);

        std::array<std::shared_ptr<Obj32>, kBatch> sArr;
        t0 = nowNs();
        for (std::size_t r = 0; r < kRounds; ++r) {
            makeSharedBatch(sArr, true, static_cast<std::uint64_t>(r));
            auto* s0 = sArr[0].get();
            asm volatile("" : "+r"(s0));
            for (auto& p : sArr) p.reset();
        }
        t1 = nowNs();
        std::printf("  shared std::array   (reuse=1)   : %6.2f ns/op\n", (t1 - t0) / kTotalOps);

        PooledVector<std::shared_ptr<Obj32>> sVec;
        t0 = nowNs();
        for (std::size_t r = 0; r < kRounds; ++r) {
            makeSharedBatch(sVec, kBatch, true, static_cast<std::uint64_t>(r));
            auto* s0 = sVec[0].get();
            asm volatile("" : "+r"(s0));
            sVec.clear();
        }
        t1 = nowNs();
        std::printf("  shared PooledVector (reuse=1)   : %6.2f ns/op\n", (t1 - t0) / kTotalOps);
    }

    // 3. libmalloc baseline (raw + std::make_shared).
    {
        std::array<Obj32*, kBatch> mArr{};
        double t0 = nowNs();
        for (std::size_t r = 0; r < kRounds; ++r) {
            for (std::size_t i = 0; i < kBatch; ++i) {
                mArr[i] = new Obj32(static_cast<std::uint64_t>(r));
            }
            asm volatile("" : "+r"(mArr[0]));
            for (std::size_t i = 0; i < kBatch; ++i) {
                delete mArr[i];
            }
        }
        double t1 = nowNs();
        std::printf("  new/delete std::array           : %6.2f ns/op\n", (t1 - t0) / kTotalOps);

        std::array<std::shared_ptr<Obj32>, kBatch> msArr;
        t0 = nowNs();
        for (std::size_t r = 0; r < kRounds; ++r) {
            for (std::size_t i = 0; i < kBatch; ++i) {
                msArr[i] = std::make_shared<Obj32>(static_cast<std::uint64_t>(r));
            }
            auto* m0 = msArr[0].get();
            asm volatile("" : "+r"(m0));
            for (auto& p : msArr) p.reset();
        }
        t1 = nowNs();
        std::printf("  std::make_shared std::array     : %6.2f ns/op\n", (t1 - t0) / kTotalOps);
    }

#if defined(BH_BENCH_MIMALLOC)
    // 4. mimalloc baseline (raw mi_malloc/mi_free + mi_stl_allocator make_shared).
    {
        std::array<Obj32*, kBatch> miArr{};
        double t0 = nowNs();
        for (std::size_t r = 0; r < kRounds; ++r) {
            for (std::size_t i = 0; i < kBatch; ++i) {
                auto* raw = mi_malloc_aligned(sizeof(Obj32), alignof(Obj32));
                miArr[i] = new (raw) Obj32(static_cast<std::uint64_t>(r));
            }
            asm volatile("" : "+r"(miArr[0]));
            for (std::size_t i = 0; i < kBatch; ++i) {
                miArr[i]->~Obj32();
                mi_free(miArr[i]);
            }
        }
        double t1 = nowNs();
        std::printf("  mimalloc raw std::array         : %6.2f ns/op\n", (t1 - t0) / kTotalOps);

        std::array<std::shared_ptr<Obj32>, kBatch> misArr;
        mi_stl_allocator<Obj32> miAlloc;
        t0 = nowNs();
        for (std::size_t r = 0; r < kRounds; ++r) {
            for (std::size_t i = 0; i < kBatch; ++i) {
                misArr[i] = std::allocate_shared<Obj32>(miAlloc, static_cast<std::uint64_t>(r));
            }
            auto* m0 = misArr[0].get();
            asm volatile("" : "+r"(m0));
            for (auto& p : misArr) p.reset();
        }
        t1 = nowNs();
        std::printf("  mimalloc shared std::array      : %6.2f ns/op\n", (t1 - t0) / kTotalOps);
    }
#endif

    // Cleanup remaining live objects.
    pool.atomicFreeObjectsBatch(fragBase);
    return 0;
}
