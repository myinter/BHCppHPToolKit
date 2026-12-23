// SPDX-License-Identifier: MIT
// Copyright (c) 2025 Bighiung

#pragma once

#include <cstddef>
#include <cstdint>

#if defined(_WIN32)
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <windows.h>
#elif defined(__linux__)
  #include <fstream>
  #include <string>
  #include <sys/mman.h>
  #include <sys/syscall.h>
  #include <unistd.h>
#elif defined(__unix__) || defined(__APPLE__)
  #include <unistd.h>
#endif

namespace multi_platforms {

enum class NumaPolicy : std::uint8_t {
    Off = 0,
    Preferred = 1,  // Prefer local NUMA node; fall back to remote nodes on local exhaustion.
    Bind = 2        // Strictly bind physical pages to the local NUMA node.
};

inline std::size_t os_page_size() noexcept {
    static const std::size_t cached = []() noexcept -> std::size_t {
#if defined(_WIN32)
        SYSTEM_INFO si{};
        GetSystemInfo(&si);
        return static_cast<std::size_t>(si.dwPageSize ? si.dwPageSize : 4096);
#elif defined(_SC_PAGESIZE)
        long pz = ::sysconf(_SC_PAGESIZE);
        return static_cast<std::size_t>(pz > 0 ? pz : 4096);
#else
        return 4096;
#endif
    }();
    return cached;
}

inline constexpr bool supports_numa() noexcept {
#if defined(__linux__) && defined(SYS_getcpu) && defined(SYS_mbind)
    return true;
#elif defined(_WIN32)
    return true;
#else
    return false;
#endif
}

inline std::uint32_t numa_node_count() noexcept {
    static const std::uint32_t cached = []() noexcept -> std::uint32_t {
#if defined(__linux__)
        try {
            std::ifstream in("/sys/devices/system/node/online");
            std::string line;
            if (!std::getline(in, line) || line.empty()) return 1u;
            std::uint32_t maxNode = 0;
            bool found = false;
            std::size_t pos = 0;
            while (pos < line.size()) {
                while (pos < line.size() && (line[pos] == ',' || line[pos] == ' ' || line[pos] == '\t')) {
                    ++pos;
                }
                if (pos >= line.size()) break;
                std::size_t end = line.find(',', pos);
                if (end == std::string::npos) end = line.size();
                std::string token = line.substr(pos, end - pos);
                std::size_t dash = token.find('-');
                if (dash != std::string::npos) {
                    const auto hi = static_cast<std::uint32_t>(std::stoul(token.substr(dash + 1)));
                    if (!found || hi > maxNode) maxNode = hi;
                    found = true;
                } else {
                    const auto val = static_cast<std::uint32_t>(std::stoul(token));
                    if (!found || val > maxNode) maxNode = val;
                    found = true;
                }
                pos = end + 1;
            }
            return found ? (maxNode + 1u) : 1u;
        } catch (...) {
            return 1u;
        }
#elif defined(_WIN32)
        ULONG highest = 0;
        if (GetNumaHighestNodeNumber(&highest)) {
            return static_cast<std::uint32_t>(highest + 1);
        }
        return 1u;
#else
        return 1u;
#endif
    }();
    return cached;
}

inline bool has_multiple_numa_nodes() noexcept {
    return supports_numa() && numa_node_count() > 1u;
}

inline NumaPolicy default_numa_policy() noexcept {
    return has_multiple_numa_nodes() ? NumaPolicy::Preferred : NumaPolicy::Off;
}

inline std::uint32_t current_numa_node() noexcept {
    if (!has_multiple_numa_nodes()) return 0u;
#if defined(__linux__) && defined(SYS_getcpu)
    unsigned node = 0;
    if (::syscall(SYS_getcpu, nullptr, &node, nullptr) == 0) {
        return static_cast<std::uint32_t>(node);
    }
    return 0u;
#elif defined(_WIN32)
    PROCESSOR_NUMBER proc{};
    GetCurrentProcessorNumberEx(&proc);
    USHORT node = 0;
    if (GetNumaProcessorNodeEx(&proc, &node)) {
        return static_cast<std::uint32_t>(node);
    }
    return 0u;
#else
    return 0u;
#endif
}

inline bool bind_memory_to_numa(void* ptr, std::size_t bytes,
                                std::uint32_t node, NumaPolicy policy) noexcept {
    if (policy == NumaPolicy::Off || ptr == nullptr || bytes == 0) return false;
#if defined(__linux__) && defined(SYS_mbind)
    constexpr unsigned long kMpolPreferred = 1UL;
    constexpr unsigned long kMpolBind = 2UL;
    constexpr std::size_t kWordBits = sizeof(unsigned long) * 8u;
    constexpr std::size_t kMaxWords = 16u;  // up to 1024 NUMA nodes
    const std::size_t wordIdx = static_cast<std::size_t>(node) / kWordBits;
    if (wordIdx >= kMaxWords) return false;
    unsigned long nodemask[kMaxWords]{};
    nodemask[wordIdx] = 1UL << (static_cast<std::size_t>(node) % kWordBits);
    const unsigned long mode = (policy == NumaPolicy::Bind) ? kMpolBind : kMpolPreferred;
    const unsigned long maxnode = static_cast<unsigned long>(node) + 2UL;
    return ::syscall(SYS_mbind, ptr, bytes, mode, nodemask, maxnode, 0UL) == 0;
#else
    (void)node;
    return false;
#endif
}

// Allocate page-aligned memory backed by the target NUMA node when supported.
// Returns nullptr if NUMA allocation is unavailable/disabled so callers can fall back to heap.
inline void* numa_alloc_pages(std::size_t bytes, std::uint32_t node, NumaPolicy policy) noexcept {
    if (policy == NumaPolicy::Off || bytes == 0 || !supports_numa()) return nullptr;
#if defined(__linux__) && defined(SYS_mbind)
    void* mapped = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapped == MAP_FAILED) return nullptr;
    (void)bind_memory_to_numa(mapped, bytes, node, policy);
    return mapped;
#elif defined(_WIN32)
    (void)policy;
    return VirtualAllocExNuma(GetCurrentProcess(), nullptr, bytes,
                              MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE,
                              static_cast<DWORD>(node));
#else
    (void)node;
    return nullptr;
#endif
}

inline void numa_free_pages(void* ptr, std::size_t bytes) noexcept {
    if (!ptr) return;
#if defined(__linux__) && defined(SYS_mbind)
    ::munmap(ptr, bytes);
#elif defined(_WIN32)
    (void)bytes;
    VirtualFree(ptr, 0, MEM_RELEASE);
#else
    (void)bytes;
#endif
}

} // namespace multi_platforms
