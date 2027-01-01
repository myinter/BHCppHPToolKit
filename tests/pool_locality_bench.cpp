// SPDX-License-Identifier: MIT
// Synthetic ownership benchmark; it does not bind threads or measure LLC traffic.
#include <BHCppHPToolKit/MultiThreadAndMutex/BHLocks.hpp>
#include <BHCppHPToolKit/Memory/BlockMemPool.hpp>
#include <BHCppHPToolKit/Memory/SegmentedShared.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <ctime>
#include <iostream>
#include <thread>
#include <vector>
#ifndef _WIN32
#include <sys/resource.h>
#endif

struct Node { std::uint64_t value; explicit Node(std::uint64_t v) : value(v) {} };
struct Pair { BlockMemPool::ByteBlock block; std::shared_ptr<Node> node; };

int main(int argc, char** argv) try {
    if (argc < 5 || argc > 6) throw std::invalid_argument("usage: pool-locality-bench legacy|topology|cache threads domains iterations [ring|local|same|stream|profile|barrier]");
    const std::string mode = argv[1];
    const std::string workload = argc == 6 ? argv[5] : "ring";
    const bool stream = workload == "stream";
    const bool local = workload == "local";
    const bool barrierOnly = workload == "barrier";
    const bool profile = workload == "profile" || barrierOnly;
    if (!profile && !local && !stream && workload != "ring" && workload != "same")
        throw std::invalid_argument("invalid workload");
#ifdef BH_POOL_PRE_LOCALITY
    if (mode != "original") throw std::invalid_argument("expected original");
#else
    if (mode == "legacy") bh_pool::configurePoolLocality(bh_pool::PoolLocalityMode::Legacy);
    else if (mode == "topology") bh_pool::configurePoolLocality(bh_pool::PoolLocalityMode::Topology);
    else if (mode == "cache") bh_pool::configurePoolLocality(bh_pool::PoolLocalityMode::LocalCache);
    else throw std::invalid_argument("invalid mode");
#endif
    const unsigned threads = std::stoul(argv[2]), domains = std::stoul(argv[3]);
    const std::size_t iterations = std::stoull(argv[4]);
    if (!threads || !domains || domains > threads || !iterations || iterations % 64)
        throw std::invalid_argument("invalid counts; iterations must be divisible by 64");
    if (workload == "same" && threads % domains)
        throw std::invalid_argument("same requires equally sized domains");
    const unsigned stride = workload == "same" ? domains : 1;
    using Clock = std::chrono::steady_clock;
    struct alignas(128) Timing { double waiting = 0, freeing = 0, working = 0; };
    std::vector<Timing> timings(threads);
    // One SPSC mailbox per sender. A stalled pair does not require all
    // threads to enter a shared barrier. The receiver owns the batch until ack.
    struct alignas(128) Signal {
        std::atomic<bool> full{false};
        void publish(bool state) {
            full.store(state, std::memory_order_release);
            full.notify_one();
        }
    };
    std::vector<Signal> signals(threads);
#ifndef BH_POOL_PRE_LOCALITY
    std::vector<multi_platforms::CPUCoreInfo> cpus;
    for (unsigned id = 0; id < threads; ++id)
        cpus.push_back({id, multi_platforms::CPUCoreType::Unknown, id, id % domains, 0});
    bh_pool::PoolTopology topology(cpus);
#endif
    SmartBarrier start(threads + 1), exchange(threads);
    std::vector<std::array<Pair, 8>> handoff(threads);
    std::vector<std::vector<double>> samples(threads);
    std::vector<std::uint64_t> sums(threads);
    std::vector<std::thread> workers;
    for (unsigned id = 0; id < threads; ++id) workers.emplace_back([&, id] {
        // This explicitly bypasses OS registration for the synthetic test only.
#ifndef BH_POOL_PRE_LOCALITY
        bh_pool::poolThreadContextValue = *topology.find(id);
#endif
        auto& timing = timings[id];
        const auto sender = (id + threads - stride) % threads;
        auto& times = samples[id];
        start.arrive_and_wait();
        std::uint64_t sum = 0;
        for (std::size_t base = 0; base < iterations; base += 64) {
            if (stream) signals[id].full.wait(true, std::memory_order_acquire);
            const auto begin = profile ? Clock::now() : Clock::time_point{};
            if (!barrierOnly) for (unsigned j = 0; j < 64; ++j) {
                const auto tick = (base % 256 == 0 && j == 8) ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                Pair pair{BlockMemPool::global().allocate(100), make_segmented_shared<Node>(base + j)};
                pair.block.bytes()[0] = static_cast<unsigned char>(j);
                if (!local && j < 8) handoff[id][j] = std::move(pair);
                else sum += pair.node->value + pair.block.bytes()[0];
                if (tick != std::chrono::steady_clock::time_point{}) {
                    pair = {};
                    times.push_back(std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - tick).count());
                }
            }
            if (local) continue;
            const auto allocated = profile ? Clock::now() : Clock::time_point{};
            if (stream) {
                signals[id].publish(true);
                signals[sender].full.wait(false, std::memory_order_acquire);
            } else exchange.arrive_and_wait();
            const auto first = profile ? Clock::now() : Clock::time_point{};
            if (!barrierOnly) for (auto& pair : handoff[sender]) {
                sum += pair.node->value + pair.block.bytes()[0];
                pair = {};
            }
            const auto freed = profile ? Clock::now() : Clock::time_point{};
            if (stream) signals[sender].publish(false);
            else exchange.arrive_and_wait();
            if (profile) {
                timing.waiting += std::chrono::duration<double>((first - allocated) + (Clock::now() - freed)).count();
                timing.working += std::chrono::duration<double>(allocated - begin).count();
                timing.freeing += std::chrono::duration<double>(freed - first).count();
            }
        }
        sums[id] = sum;
#ifndef BH_POOL_PRE_LOCALITY
        BlockMemPool::flushCurrentPoolCache();
#endif
        // The allocate_shared control-block pool drains at thread exit.
    });
    const auto cpu = std::clock();
    const auto tick = std::chrono::steady_clock::now();
    start.arrive_and_wait();
    for (auto& worker : workers) worker.join();
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - tick).count();
    const auto cpuSeconds = double(std::clock() - cpu) / CLOCKS_PER_SEC;
    Timing totals;
    for (auto& t : timings) {
        totals.waiting += t.waiting;
        totals.freeing += t.freeing;
        totals.working += t.working;
    }
    std::vector<double> all;
    std::uint64_t checksum = 0;
    for (unsigned i = 0; i < threads; ++i) {
        all.insert(all.end(), samples[i].begin(), samples[i].end());
        checksum += sums[i];
    }
    std::sort(all.begin(), all.end());
    auto p = [&](double q) { return all.empty() ? 0.0 : all[static_cast<std::size_t>((all.size() - 1) * q)]; };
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
    std::cout << "{\"synthetic\":true,\"mode\":\"" << mode << "\",\"threads\":" << threads
              << ",\"domains\":" << domains << ",\"operations\":" << iterations * threads
              << ",\"seconds\":" << seconds << ",\"ops_per_second\":" << iterations * threads / seconds
              << ",\"cpu_seconds\":" << cpuSeconds
              << ",\"workload\":\"" << workload << "\""
              << ",\"barrier_thread_s\":" << totals.waiting
              << ",\"work_thread_s\":" << totals.working
              << ",\"free_thread_s\":" << totals.freeing
              << ",\"local_p50_ns\":" << p(.5) << ",\"local_p99_ns\":" << p(.99)
              << ",\"local_p999_ns\":" << p(.999) << ",\"max_rss_bytes\":" << rss
              << ",\"checksum\":" << checksum << "}\n";
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
