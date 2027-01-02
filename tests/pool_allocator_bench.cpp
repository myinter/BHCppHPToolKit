// SPDX-License-Identifier: MIT
// Unbound block allocations. Run each workload in a fresh process.
#include <BHCppHPToolKit/Memory/BlockMemPool.hpp>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <thread>
#include <vector>
#ifndef _WIN32
#include <sys/resource.h>
#endif

int main(int argc, char** argv) {
    if (argc != 4) return 2;
    const unsigned threads = static_cast<unsigned>(std::strtoul(argv[1], nullptr, 10));
    const std::size_t iterations = std::strtoull(argv[2], nullptr, 10);
    const int mode = std::atoi(argv[3]); // 0: 100B, 1: mixed, 2: remote handoff
    if (!threads || !iterations || mode < 0 || mode > 2 || (mode == 2 && threads % 2)) return 2;
    struct alignas(128) Cell {
        std::atomic<bool> full{false};
        BlockMemPool::ByteBlock block;
    };
    struct Pair { std::array<Cell, 256> cells; };
    std::vector<Pair> pairs(mode == 2 ? threads / 2 : 0);
    std::vector<std::uint64_t> sums(threads);
    std::atomic<unsigned> ready{0};
    std::atomic<bool> start{false};
    std::vector<std::thread> workers;
    for (unsigned id = 0; id < threads; ++id) workers.emplace_back([&, id] {
        auto& pool = BlockMemPool::global();
        ready.fetch_add(1, std::memory_order_release);
        start.wait(false, std::memory_order_acquire);
        std::uint64_t sum = 0;
        constexpr std::array<std::size_t, 12> sizes{16, 32, 48, 64, 80, 100, 160, 300, 700, 1500, 4096, 8192};
        if (mode != 2) {
            for (std::size_t i = 0; i < iterations; ++i) {
                auto b = pool.allocate(mode ? sizes[i % sizes.size()] : 100);
                b.bytes()[0] = static_cast<unsigned char>(i);
                sum += b.bytes()[0];
            }
        } else {
            auto& cells = pairs[id / 2].cells;
            for (std::size_t i = 0; i < iterations; ++i) {
                auto& cell = cells[i % cells.size()];
                if (!(id % 2)) {
                    cell.full.wait(true, std::memory_order_acquire);
                    auto b = pool.allocate(100);
                    b.bytes()[0] = static_cast<unsigned char>(i);
                    cell.block = std::move(b);
                    cell.full.store(true, std::memory_order_release);
                } else {
                    cell.full.wait(false, std::memory_order_acquire);
                    sum += cell.block.bytes()[0];
                    cell.block = {};
                    cell.full.store(false, std::memory_order_release);
                }
                cell.full.notify_one();
            }
        }
        sums[id] = sum;
        BlockMemPool::flushCurrentPoolCache();
    });
    while (ready.load(std::memory_order_acquire) != threads) std::this_thread::yield();
    const auto cpu = std::clock();
    const auto begin = std::chrono::steady_clock::now();
    start.store(true, std::memory_order_release);
    start.notify_all();
    for (auto& w : workers) w.join();
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
    long rss = 0;
#ifndef _WIN32
    rusage usage{};
    if (!getrusage(RUSAGE_SELF, &usage)) {
#ifdef __APPLE__
        rss = usage.ru_maxrss;
#else
        rss = usage.ru_maxrss * 1024;
#endif
    }
#endif
    std::uint64_t sum = 0;
    for (auto x : sums) sum += x;
    const double operations = double(iterations) * (mode == 2 ? threads / 2 : threads);
    std::printf("{\"threads\":%u,\"mode\":%d,\"ops_s\":%.0f,\"cpu_s\":%.4f,\"rss\":%ld,\"sum\":%llu}\n",
                threads, mode, operations / seconds, double(std::clock() - cpu) / CLOCKS_PER_SEC,
                rss, static_cast<unsigned long long>(sum));
}
