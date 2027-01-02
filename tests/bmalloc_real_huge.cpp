// SPDX-License-Identifier: MIT
// Run explicitly on a host with pre-reserved HugeTLB pages.
#include <BHCppHPToolKit/Memory/Bmalloc.hpp>
#include <cstdio>
#include <cstdlib>
#include <cstring>

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const auto shift = static_cast<unsigned>(std::strtoul(argv[1], nullptr, 10));
    if ((shift != 21 && shift != 30) || !bmalloc::configureHugePages(shift)) return 2;
    auto* a = static_cast<unsigned char*>(bmalloc::malloc(112));
    auto* b = static_cast<unsigned char*>(bmalloc::malloc(300000));
    if (!a || !b) {
        bmalloc::free(a); bmalloc::free(b);
        std::puts("HugeTLB allocation unavailable");
        return 77;
    }
    std::memset(a, 1, 112);
    std::memset(b, 2, 300000);
    if (a[111] != 1 || b[299999] != 2) return 1;
    bmalloc::free(a); bmalloc::free(b);
    bmalloc::collect(0, 0, 0);
    std::puts("HugeTLB allocation passed");
}
