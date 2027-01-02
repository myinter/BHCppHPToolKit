// SPDX-License-Identifier: MIT
// Paired producers and consumers transfer batches of raw allocations.
#include <BHCppHPToolKit/Memory/Bmalloc.hpp>
#if defined(BH_BENCH_MIMALLOC)
#include <mimalloc.h>
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

namespace {
constexpr unsigned batch = 64, ring = 8, stride = 16;
struct alignas(64) Cell {
    std::atomic<bool> full{false};
    std::array<void*, batch> pointers{};
};
struct Pair { std::array<Cell, ring> cells; };
using Clock = std::chrono::steady_clock;
std::uint64_t ns(Clock::time_point begin) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - begin).count();
}
void* allocate(std::size_t size) {
#if defined(BH_BENCH_MIMALLOC)
    return mi_malloc(size);
#else
    return bmalloc::malloc(size);
#endif
}
void release(void* p) {
#if defined(BH_BENCH_MIMALLOC)
    mi_free(p);
#else
    bmalloc::free(p);
#endif
}
std::uint64_t percentile(std::vector<std::vector<std::uint64_t>>& samples, unsigned parity) {
    std::vector<std::uint64_t> all;
    for (std::size_t i = parity; i < samples.size(); i += 2)
        all.insert(all.end(), samples[i].begin(), samples[i].end());
    std::sort(all.begin(), all.end());
    return all[(all.size() - 1) * 99 / 100];
}
}

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    const unsigned threads = std::strtoul(argv[1], nullptr, 10);
    const unsigned rounds = std::strtoul(argv[2], nullptr, 10);
    if (threads < 2 || threads % 2 || threads > 64 || !rounds) return 2;
    std::vector<Pair> pairs(threads / 2);
    std::vector<std::vector<std::uint64_t>> samples(threads,
        std::vector<std::uint64_t>(std::size_t(rounds) * batch / stride));
    std::vector<std::uint64_t> sums(threads);
    std::vector<std::thread> workers;
    std::atomic<unsigned> ready{0};
    std::atomic<bool> start{false};
    for (unsigned id = 0; id < threads; ++id) workers.emplace_back([&, id] {
        ready.fetch_add(1, std::memory_order_release);
        start.wait(false, std::memory_order_acquire);
        std::size_t sample = 0;
        std::uint64_t sum = 0;
        for (unsigned r = 0; r < rounds; ++r) {
            auto& cell = pairs[id / 2].cells[r % ring];
            if (!(id & 1)) {
                cell.full.wait(true, std::memory_order_acquire);
                for (unsigned j = 0; j < batch; ++j) {
                    const bool measure = j % stride == 0;
                    const auto begin = measure ? Clock::now() : Clock::time_point{};
                    auto* p = static_cast<unsigned char*>(allocate(100 + (r + j) % 128));
                    if (measure) samples[id][sample++] = ns(begin);
                    if (!p) std::abort();
                    p[0] = static_cast<unsigned char>(r + j);
                    cell.pointers[j] = p;
                }
                cell.full.store(true, std::memory_order_release);
            } else {
                cell.full.wait(false, std::memory_order_acquire);
                for (unsigned j = 0; j < batch; ++j) {
                    auto* p = static_cast<unsigned char*>(cell.pointers[j]);
                    sum += p[0];
                    const bool measure = j % stride == 0;
                    const auto begin = measure ? Clock::now() : Clock::time_point{};
                    release(p);
                    if (measure) samples[id][sample++] = ns(begin);
                }
                cell.full.store(false, std::memory_order_release);
            }
            cell.full.notify_one();
        }
        sums[id] = sum;
    });
    while (ready.load(std::memory_order_acquire) != threads) std::this_thread::yield();
    const auto begin = Clock::now();
    start.store(true, std::memory_order_release);
    start.notify_all();
    for (auto& worker : workers) worker.join();
    const auto elapsed = ns(begin);
    std::uint64_t sum = 0;
    for (auto v : sums) sum += v;
    std::printf("threads=%u pairs=%u ops_s=%.0f alloc_p99_ns=%llu free_p99_ns=%llu checksum=%llu\n",
        threads, threads / 2, double(rounds) * batch * (threads / 2) * 1e9 / elapsed,
        static_cast<unsigned long long>(percentile(samples, 0)),
        static_cast<unsigned long long>(percentile(samples, 1)), static_cast<unsigned long long>(sum));
}
