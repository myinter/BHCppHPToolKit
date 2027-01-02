// SPDX-License-Identifier: MIT
// Build as a shared library on ELF, then link the driver at startup.
#ifdef BH_POOL_TLS_BENCH_DRIVER
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
extern "C" std::uint64_t pool_tls_run(std::size_t);
int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const auto n = std::strtoull(argv[1], nullptr, 10);
    (void)pool_tls_run(100000);
    const auto start = std::chrono::steady_clock::now();
    const auto sum = pool_tls_run(n);
    const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::printf("{\"ops_s\":%.0f,\"checksum\":%llu}\n", n / seconds, static_cast<unsigned long long>(sum));
}
#else
#include <BHCppHPToolKit/Memory/BlockMemPool.hpp>
extern "C" std::uint64_t pool_tls_run(std::size_t n) {
    auto& pool = BlockMemPool::global();
    std::uint64_t sum = 0;
    for (std::size_t i = 0; i < n; ++i) {
        auto block = pool.allocate(100);
        block.bytes()[0] = static_cast<unsigned char>(i);
        sum += block.bytes()[0];
    }
    return sum;
}
#endif
