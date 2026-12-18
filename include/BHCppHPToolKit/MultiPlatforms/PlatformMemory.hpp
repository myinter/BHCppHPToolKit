// SPDX-License-Identifier: MIT
// Copyright (c) 2025 Bighiung

#pragma once

#include <cstddef>

#if defined(_WIN32)
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <windows.h>
#elif defined(__unix__) || defined(__APPLE__) || defined(__linux__)
  #include <unistd.h>
#endif

namespace multi_platforms {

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

} // namespace multi_platforms
