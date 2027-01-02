// SPDX-License-Identifier: MIT
#include <BHCppHPToolKit/Memory/BlockMemPool.hpp>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>
#if defined(__APPLE__)
#include <mach/mach.h>
#elif defined(__linux__)
#include <unistd.h>
#endif

static std::size_t resident() {
#if defined(__APPLE__)
    mach_task_basic_info info{};
    mach_msg_type_number_t n = MACH_TASK_BASIC_INFO_COUNT;
    return task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                     reinterpret_cast<task_info_t>(&info), &n) == KERN_SUCCESS ? info.resident_size : 0;
#elif defined(__linux__)
    auto* file = std::fopen("/proc/self/statm", "r");
    unsigned long total = 0, pages = 0;
    if (!file) return 0;
    const auto fields = std::fscanf(file, "%lu %lu", &total, &pages);
    std::fclose(file);
    return fields == 2 ? pages * static_cast<std::size_t>(::sysconf(_SC_PAGESIZE)) : 0;
#else
    return 0;
#endif
}

static std::size_t footprint() {
#if defined(__APPLE__)
    task_vm_info_data_t info{};
    mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    return task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &n)
        == KERN_SUCCESS ? info.phys_footprint : 0;
#else
    return resident();
#endif
}

int main(int argc, char** argv) {
    const auto mib = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 64;
    BlockMemPool pool(16, 4096, 1, true);
    PoolReclaimPolicy policy;
    policy.autoReclaimOnRelease = false;
    policy.keepIdleSegments = std::numeric_limits<std::uint32_t>::max();
    policy.idleCooldownMs = 0;
    policy.maxReclaimPerCall = 0;
    pool.setReclaimPolicy(policy);
    constexpr std::size_t blockSize = 16384;
    const auto page = multi_platforms::os_page_size();
    std::vector<BlockMemPool::ByteBlock> blocks(mib * 1024 * 1024 / blockSize);
    const auto initial = resident();
    for (auto& block : blocks) {
        block = pool.allocate(blockSize);
        auto* p = static_cast<volatile unsigned char*>(block.bytes());
        for (std::size_t i = 0; i < blockSize; i += page) p[i] = 42;
    }
    const auto live = resident();
    const auto liveFootprint = footprint();
    for (auto& block : blocks) block = {};
    const auto idle = resident();
    const auto start = std::chrono::steady_clock::now();
    const auto purged = pool.reclaim(poolNowMs(), policy);
    const auto purgeUs = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - start).count();
    const auto afterPurge = resident();
    const auto purgedFootprint = footprint();
    policy.keepIdleSegments = 0;
    const auto removed = pool.reclaim(poolNowMs(), policy);
    const auto afterUnmap = resident();
    std::printf("{\"initial_rss\":%zu,\"live_rss\":%zu,\"idle_rss\":%zu,"
                "\"purged_rss\":%zu,\"unmapped_rss\":%zu,\"live_footprint\":%zu,"
                "\"purged_footprint\":%zu,\"purge_us\":%lld,"
                "\"purge_unmapped_segments\":%u,\"unmapped_segments\":%u}\n",
                initial, live, idle, afterPurge, afterUnmap, liveFootprint, purgedFootprint,
                static_cast<long long>(purgeUs),
                purged.segments, removed.segments);
}
