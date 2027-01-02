// SPDX-License-Identifier: MIT
// Build the library twice on ELF, with and without BH_BMALLOC_DYNAMIC_TLS.
// Link the driver at startup to compare the TLS models.
#ifdef BH_BMALLOC_TLS_BENCH_DRIVER
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
extern "C" std::uint64_t bmalloc_tls_run(std::size_t);
int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const auto n = std::strtoull(argv[1], nullptr, 10);
    (void)bmalloc_tls_run(100000);
    const auto start = std::chrono::steady_clock::now();
    const auto sum = bmalloc_tls_run(n);
    const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::printf("ops_s=%.0f checksum=%llu\n", n / seconds, static_cast<unsigned long long>(sum));
}
#else
#include <BHCppHPToolKit/Memory/Bmalloc.hpp>
extern "C" std::uint64_t bmalloc_tls_run(std::size_t n) {
    std::uint64_t sum = 0;
    for (std::size_t i = 0; i < n; ++i) {
        auto* p = static_cast<unsigned char*>(bmalloc::malloc(112));
        if (!p) return 0;
        p[0] = static_cast<unsigned char>(i);
        sum += p[0];
        bmalloc::free(p);
    }
    return sum;
}
#endif
