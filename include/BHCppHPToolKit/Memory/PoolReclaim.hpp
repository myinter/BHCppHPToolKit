// SPDX-License-Identifier: MIT
#pragma once

#include <chrono>
#include <cstdint>

struct PoolReclaimPolicy {
    std::uint32_t keepIdleSegments = 1;
    std::uint32_t maxIdleSegments = 32;
    std::uint64_t idleCooldownMs = 30'000;
    std::uint32_t maxReclaimPerCall = 4;
    bool autoReclaimOnRelease = true;
};

struct PoolStats {
    std::uint32_t liveObjects = 0;
    std::uint32_t totalSegments = 0;
    std::uint32_t emptySegments = 0;
    std::uint32_t reclaimedSegments = 0;
    std::uint64_t reservedBytes = 0;
    std::uint64_t reclaimedBytes = 0;
};

struct PoolReclaimResult {
    std::uint32_t segments = 0;
    std::uint64_t bytes = 0;
};

inline std::uint64_t poolNowMs() noexcept {
    using Clock = std::chrono::steady_clock;
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::now().time_since_epoch())
            .count());
}
