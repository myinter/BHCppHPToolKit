// SPDX-License-Identifier: MIT
#pragma once
#include "test_common.h"
#if defined(BH_BENCH_MIMALLOC)
#include <mimalloc.h>
#elif defined(BH_BENCH_BMALLOC)
#include <BHCppHPToolKit/Memory/Bmalloc.hpp>
#else
#include <BHCppHPToolKit/Memory/BlockMemPool.hpp>
#endif

// Adapter for the allocator interface in mimalloc-bench/bench/alloc-test.
class BhBenchAllocator {
    ThreadTestRes* result_;
public:
    explicit BhBenchAllocator(ThreadTestRes* result) : result_(result) {}
    static constexpr bool isFake() { return false; }
    static constexpr const char* name() {
#if defined(BH_BENCH_MIMALLOC)
        return "mimalloc";
#elif defined(BH_BENCH_BMALLOC)
        return "bmalloc";
#else
        return "BlockMemPool raw";
#endif
    }
    void init() {}
    void* allocate(std::size_t bytes) {
#if defined(BH_BENCH_MIMALLOC)
        return mi_malloc(bytes);
#elif defined(BH_BENCH_BMALLOC)
        return bmalloc::malloc(bytes);
#else
        return BlockMemPool::global().allocateRaw(bytes);
#endif
    }
    void deallocate(void* pointer) {
#if defined(BH_BENCH_MIMALLOC)
        mi_free(pointer);
#elif defined(BH_BENCH_BMALLOC)
        bmalloc::free(pointer);
#else
        BlockMemPool::global().deallocateRaw(pointer);
#endif
    }
    void deinit() {}
    void doWhateverAfterSetupPhase() {}
    void doWhateverAfterMainLoopPhase() {}
    void doWhateverAfterCleanupPhase() {}
    ThreadTestRes* getTestRes() { return result_; }
};
