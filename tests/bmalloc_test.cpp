// SPDX-License-Identifier: MIT
#include <BHCppHPToolKit/Memory/Bmalloc.hpp>
#include <array>
#include <atomic>
#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <thread>
#include <vector>

static void check(bool value, int line) {
    if (!value) { std::fprintf(stderr, "bmalloc check failed at %d\n", line); std::abort(); }
}
#define CHECK(x) check(bool(x), __LINE__)

int main(int argc, char** argv) {
    if (argc == 2) {
        const unsigned shift = static_cast<unsigned>(std::strtoul(argv[1], nullptr, 10));
        CHECK(bmalloc::configureHugePages(shift));
    }
    CHECK(bmalloc::initialize());
    std::printf("bmalloc rseq CPU hint: %s\n", bmalloc::hasRseqCpu() ? "available" : "unavailable");
    CHECK(bmalloc::configureCpuDomain(4095, 0, 1));
    CHECK(!bmalloc::configureCpuDomain(4096, 0, 1));
    CHECK(!bmalloc::malloc(0));
    CHECK(!bmalloc::calloc(std::numeric_limits<std::size_t>::max(), 2));
    CHECK(!bmalloc::malloc(std::numeric_limits<std::size_t>::max()));
    bmalloc::free(nullptr);
    {
        auto* small = bmalloc::malloc(64);
        auto* medium = bmalloc::malloc(16384);
        CHECK(small && medium);
        bmalloc::detail::Segment* segment;
        auto* sp = bmalloc::detail::pageFor(small, segment);
        CHECK(sp->index >= bmalloc::detail::headerPages);
        auto* mp = bmalloc::detail::pageFor(medium, segment);
        CHECK(mp->index % 8 == 0 && mp->index >= 8 && mp->span == 8);
        bmalloc::free(small);
        bmalloc::free(medium);
    }
    for (unsigned cls = 0; cls < bmalloc::detail::classCount; ++cls) {
        const auto size = bmalloc::detail::classBytes(cls);
        for (const auto n : {size - 1, size, size + 1}) {
            auto* p = static_cast<unsigned char*>(bmalloc::malloc(n));
            CHECK(p && reinterpret_cast<std::uintptr_t>(p) % alignof(std::max_align_t) == 0);
            CHECK(bmalloc::usable_size(p) >= n);
            std::memset(p, 0x5a, n);
            CHECK(p[n - 1] == 0x5a);
            bmalloc::free(p);
        }
    }
    CHECK(!bmalloc::configureHugePages(0));
    for (const auto n : {std::size_t(524289), std::size_t(4 * 1024 * 1024 + 19)}) {
        auto* p = static_cast<unsigned char*>(bmalloc::calloc(n, 1));
        CHECK(p && p[0] == 0 && p[n - 1] == 0);
        p[0] = 42;
        auto* q = static_cast<unsigned char*>(bmalloc::realloc(p, n + 1234));
        CHECK(q && q[0] == 42);
        bmalloc::free(q);
    }
    bmalloc::collect(0, 0, 0);

    // Fill several small pages, then return slots locally and remotely while
    // the owning heap remains alive.
    {
        std::array<void*, 8192> blocks{};
        for (auto& p : blocks) { p = bmalloc::malloc(16); CHECK(p); }
        for (std::size_t i = 0; i < blocks.size(); i += 2) {
            bmalloc::free(blocks[i]);
            blocks[i] = nullptr;
        }
        std::thread remote([&] {
            for (std::size_t i = 1; i < blocks.size(); i += 2) bmalloc::free(blocks[i]);
        });
        remote.join();
        for (auto& p : blocks) { p = bmalloc::malloc(16); CHECK(p); }
        for (auto* p : blocks) bmalloc::free(p);
    }
    bmalloc::collect(0, 0, 0);

    // Larger classes separate full pages. Exercise local relinking and
    // remote harvesting while the owning heap is still alive.
    {
        std::array<void*, 96> blocks{};
        for (auto& p : blocks) { p = bmalloc::malloc(2048); CHECK(p); }
        for (std::size_t i = 0; i < blocks.size(); i += 2) bmalloc::free(blocks[i]);
        std::thread remote([&] {
            for (std::size_t i = 1; i < blocks.size(); i += 2) bmalloc::free(blocks[i]);
        });
        remote.join();
        for (auto& p : blocks) { p = bmalloc::malloc(2048); CHECK(p); }
        for (auto* p : blocks) bmalloc::free(p);
    }
    bmalloc::collect(0, 0, 0);

    // Pages survive their owning thread and may be adopted or remotely freed.
    constexpr unsigned count = 2048;
    std::array<void*, count> slots{};
    std::array<std::size_t, count> sizes{};
    std::thread producer([&] {
        for (unsigned i = 0; i < count; ++i) {
            sizes[i] = 1 + (i * 137u) % 32768;
            auto* p = static_cast<unsigned char*>(bmalloc::malloc(sizes[i]));
            CHECK(p);
            std::memset(p, i & 255, sizes[i]);
            slots[i] = p;
        }
    });
    producer.join();
    std::atomic<bool> done{false};
    std::thread collector([&] {
        while (!done.load(std::memory_order_acquire)) {
            bmalloc::collect(0, 0, 0);
            std::this_thread::yield();
        }
    });
    std::array<std::thread, 4> consumers;
    for (unsigned t = 0; t < consumers.size(); ++t) consumers[t] = std::thread([&, t] {
        // Exercise adoption while the original allocations remain live.
        for (unsigned i = 0; i < count; ++i) {
            auto* p = bmalloc::malloc(16 + i % 512);
            CHECK(p);
            bmalloc::free(p);
        }
        for (unsigned i = t; i < count; i += consumers.size()) {
            auto* p = static_cast<unsigned char*>(slots[i]);
            CHECK(p[0] == (i & 255) && p[sizes[i] - 1] == (i & 255));
            bmalloc::free(p);
        }
    });
    for (auto& t : consumers) t.join();
    done.store(true, std::memory_order_release);
    collector.join();

    constexpr unsigned workers = 8, batch = 64, rounds = 200;
    std::barrier sync(workers);
    std::array<std::array<void*, batch>, workers> exchange{};
    std::array<std::thread, workers> threads;
    for (unsigned t = 0; t < workers; ++t) threads[t] = std::thread([&, t] {
        for (unsigned r = 0; r < rounds; ++r) {
            for (unsigned i = 0; i < batch; ++i) {
                auto* p = static_cast<unsigned char*>(bmalloc::malloc(100 + i));
                CHECK(p);
                p[0] = static_cast<unsigned char>(t);
                exchange[t][i] = p;
            }
            sync.arrive_and_wait();
            const unsigned from = (t + 1) % workers;
            for (auto* p : exchange[from]) {
                CHECK(*static_cast<unsigned char*>(p) == from);
                bmalloc::free(p);
            }
            sync.arrive_and_wait();
        }
    });
    for (auto& t : threads) t.join();
    bmalloc::collect(0, 0, 0);
    return 0;
}
