// SPDX-License-Identifier: MIT
#pragma once

#include <BHCppHPToolKit/MultiThreadAndMutex/BHLocks.hpp>
#include "../MultiPlatforms/PlatformThread.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#ifdef BH_POOL_TEST_ACCESS
struct PoolLocalityTestAccess;
#endif

namespace bh_pool {

enum class PoolLocalityMode : unsigned char { Legacy, Topology, LocalCache };

// Several framework roles may be pinned to the same logical CPU. Give them
// separate preferred shards while space is available.
inline constexpr std::size_t poolShardsPerCpu = 4;

struct PoolShardSample {
    std::size_t cluster = 0;
    std::size_t sizeClass = 0;
    std::uint64_t allocations = 0, releases = 0, remoteFrees = 0;
    std::string pool;
    std::uint64_t borrowedAllocations = 0;
};

#ifdef BH_POOL_LOCALITY_DIAGNOSTICS
struct PoolShardCounters;
struct PoolDiagnosticsRegistry {
    SmartLock registryLock;
    std::vector<PoolShardCounters*> shards;
};
inline PoolDiagnosticsRegistry& poolDiagnosticsRegistry() {
    static auto* registry = new PoolDiagnosticsRegistry;
    return *registry;
}
struct alignas(64) PoolShardCounters {
    std::atomic<std::uint64_t> allocations{0}, releases{0}, remoteFrees{0}, borrowedAllocations{0};
    std::size_t cluster = 0, sizeClass = 0;
    std::string pool;
    bool registered = false;
    void attach(std::size_t c, std::size_t s, const char* name) noexcept {
        try {
            cluster = c; sizeClass = s; pool = name;
            auto& registry = poolDiagnosticsRegistry();
            SmartLock::Guard guard(registry.registryLock);
            registry.shards.push_back(this);
            registered = true;
        } catch (...) {} // Diagnostics must not change allocation behavior.
    }
    ~PoolShardCounters() {
        if (!registered) return;
        auto& registry = poolDiagnosticsRegistry();
        SmartLock::Guard guard(registry.registryLock);
        auto it = std::find(registry.shards.begin(), registry.shards.end(), this);
        if (it != registry.shards.end()) registry.shards.erase(it);
    }
    PoolShardSample sample(std::size_t cluster, std::size_t sizeClass = 0) const {
        return {cluster, sizeClass, allocations.load(std::memory_order_relaxed),
                releases.load(std::memory_order_relaxed), remoteFrees.load(std::memory_order_relaxed), pool,
                borrowedAllocations.load(std::memory_order_relaxed)};
    }
};
inline std::vector<PoolShardSample> poolLocalityStats() {
    auto& registry = poolDiagnosticsRegistry();
    SmartLock::Guard guard(registry.registryLock);
    std::vector<PoolShardSample> result;
    for (auto* shard : registry.shards) result.push_back(shard->sample(shard->cluster, shard->sizeClass));
    return result;
}
#endif

inline std::atomic<PoolLocalityMode> poolLocalityModeValue{PoolLocalityMode::LocalCache};
// Cached routing decisions become stale when a process wide mode or a pool's
// routing configuration changes. A single generation covers both changes.
inline std::atomic<std::uint64_t> poolRoutingEpochValue{0};
inline std::uint64_t poolRoutingEpoch() noexcept {
    return poolRoutingEpochValue.load(std::memory_order_acquire);
}

// Only configuration changes and cache creation/retirement take this lock.
// A registration points at a live thread's TLS slot until it is removed.
struct PoolRouteRegistration {
    std::atomic<const void*>* slot = nullptr;
    const void* empty = nullptr;
    PoolRouteRegistration* next = nullptr;
};
inline SmartLock& poolRouteLock() noexcept {
    static SmartLock lock;
    return lock;
}
inline PoolRouteRegistration* poolRouteHead = nullptr;
inline bool activatePoolRoute(PoolRouteRegistration& route, std::atomic<const void*>& slot,
                              const void* empty, const void* table, std::uint64_t epoch) noexcept {
    SmartLock::Guard guard(poolRouteLock());
    if (epoch != poolRoutingEpoch()) return false;
    if (!route.slot) {
        route.slot = &slot;
        route.empty = empty;
        route.next = poolRouteHead;
        poolRouteHead = &route;
    }
    slot.store(table, std::memory_order_release);
    return true;
}
inline void retirePoolRoute(PoolRouteRegistration& route) noexcept {
    SmartLock::Guard guard(poolRouteLock());
    auto** link = &poolRouteHead;
    while (*link && *link != &route) link = &(*link)->next;
    if (*link) *link = route.next;
    if (route.slot) route.slot->store(route.empty, std::memory_order_release);
    route = {};
}
inline void invalidatePoolRoutes() noexcept {
    SmartLock::Guard guard(poolRouteLock());
    poolRoutingEpochValue.fetch_add(1, std::memory_order_release);
    for (auto* route = poolRouteHead; route; route = route->next)
        route->slot->store(route->empty, std::memory_order_release);
}
inline std::atomic<bool> poolSiblingBorrowingValue{true};
inline void configurePoolSiblingBorrowing(bool enabled) noexcept {
    poolSiblingBorrowingValue.store(enabled, std::memory_order_relaxed);
}
inline bool poolSiblingBorrowing() noexcept {
    return poolSiblingBorrowingValue.load(std::memory_order_relaxed);
}
inline void configurePoolLocality(PoolLocalityMode mode) noexcept {
    if (poolLocalityModeValue.exchange(mode, std::memory_order_acq_rel) != mode)
        invalidatePoolRoutes();
}
inline PoolLocalityMode poolLocalityMode() noexcept {
    return poolLocalityModeValue.load(std::memory_order_relaxed);
}

// IDs supplied by the OS are kept for diagnostics. Shard IDs are dense within
// the launcher's allowed CPU set, including when OS CPU IDs have holes.
struct PoolThreadContext {
    unsigned cpuId = 0;
    unsigned physicalCoreId = 0;
    unsigned clusterId = 0;
    unsigned numaNode = 0;
    std::size_t localShardId = 0;
    std::size_t clusterIndex = 0;
    std::size_t shardCount = 0;
    std::size_t clusterCount = 0;
    bool bound = false;
    // Bounded candidates from the same L3 domain, prepared at registration.
    static constexpr std::size_t maxSiblingShards = 8;
    std::array<std::size_t, maxSiblingShards> siblingShards{};
    std::size_t siblingCount = 0;
};

class PoolTopology {
public:
    explicit PoolTopology(const std::vector<multi_platforms::CPUCoreInfo>& allowed) {
        auto cpus = allowed;
        std::sort(cpus.begin(), cpus.end(), [](const auto& a, const auto& b) {
            return a.index < b.index;
        });
        std::vector<std::pair<unsigned, unsigned>> domains;
        for (const auto& cpu : cpus) {
            if (!contexts_.empty() && contexts_.back().cpuId == cpu.index)
                throw std::invalid_argument("duplicate CPU in pool topology");
            const auto domain = std::make_pair(cpu.numaNode, cpu.clusterId);
            auto it = std::find(domains.begin(), domains.end(), domain);
            if (it == domains.end()) {
                domains.push_back(domain);
                it = domains.end() - 1;
            }
            contexts_.push_back({cpu.index, cpu.physicalCoreId, cpu.clusterId,
                                 cpu.numaNode, contexts_.size() * poolShardsPerCpu,
                                 static_cast<std::size_t>(it - domains.begin()),
                                 cpus.size() * poolShardsPerCpu, 0, true});
        }
        for (std::size_t index = 0; index < contexts_.size(); ++index) {
            auto& context = contexts_[index];
            context.clusterCount = domains.size();
            // Prefer other physical cores before SMT siblings. Rotate the
            // starting point so all CPUs do not borrow the same shard first.
            for (bool sameCore : {false, true}) {
                for (std::size_t step = 1; step < contexts_.size() &&
                     context.siblingCount < context.maxSiblingShards; ++step) {
                    const auto& other = contexts_[(index + step) % contexts_.size()];
                    if (other.clusterIndex != context.clusterIndex ||
                        (other.physicalCoreId == context.physicalCoreId) != sameCore) continue;
                    context.siblingShards[context.siblingCount++] = other.localShardId;
                }
            }
            // Include other lanes on the same CPU after other CPUs in the L3.
            for (std::size_t lane = 1; lane < poolShardsPerCpu &&
                 context.siblingCount < context.maxSiblingShards; ++lane)
                context.siblingShards[context.siblingCount++] = context.localShardId + lane;
        }
    }

    const PoolThreadContext* find(unsigned cpu) const noexcept {
        const auto it = std::lower_bound(contexts_.begin(), contexts_.end(), cpu,
            [](const auto& c, unsigned id) { return c.cpuId < id; });
        return it != contexts_.end() && it->cpuId == cpu ? &*it : nullptr;
    }
    std::size_t size() const noexcept { return contexts_.size(); }

private:
    std::vector<PoolThreadContext> contexts_;
};

// Registration is outside the allocation path. When all lanes for a CPU are
// occupied, share the least used lane. The choice stays fixed until unbinding.
class PoolShardRegistry {
public:
    explicit PoolShardRegistry(const std::vector<multi_platforms::CPUCoreInfo>& allowed)
        : topology_(allowed), users_(topology_.size()) {}

    bool acquire(unsigned cpu, PoolThreadContext& result, std::size_t& base, std::size_t& lane) {
        const auto* context = topology_.find(cpu);
        if (!context) return false;
        base = context->localShardId / poolShardsPerCpu;
        SmartLock::Guard guard(lock_);
        lane = 0;
        for (std::size_t i = 1; i < poolShardsPerCpu; ++i)
            if (users_[base][i] < users_[base][lane]) lane = i;
        ++users_[base][lane];
        result = *context;
        result.localShardId += lane;
        if (lane) {
            std::size_t count = 0;
            for (std::size_t i = 0; i < result.siblingCount; ++i)
                if (result.siblingShards[i] != result.localShardId)
                    result.siblingShards[count++] = result.siblingShards[i];
            if (count < result.maxSiblingShards)
                result.siblingShards[count++] = context->localShardId;
            result.siblingCount = count;
        }
        return true;
    }

    void release(std::size_t base, std::size_t lane) noexcept {
        SmartLock::Guard guard(lock_);
        --users_[base][lane];
    }

private:
    PoolTopology topology_;
    SmartLock lock_{true, 40};
    std::vector<std::array<std::size_t, poolShardsPerCpu>> users_;
};

inline thread_local PoolThreadContext poolThreadContextValue{};

// Intrusive TLS list: holders unlink on destruction, so unbinding can drain
// every type's cache without a global registry or a hot path lookup.
struct PoolThreadCleanup {
    void (*flush)() noexcept;
    PoolThreadCleanup* next = nullptr;
};
inline thread_local PoolThreadCleanup* poolThreadCleanups = nullptr;
inline void addPoolThreadCleanup(PoolThreadCleanup* node) noexcept {
    node->next = poolThreadCleanups;
    poolThreadCleanups = node;
}
inline void removePoolThreadCleanup(PoolThreadCleanup* node) noexcept {
    auto** link = &poolThreadCleanups;
    while (*link && *link != node) link = &(*link)->next;
    if (*link) *link = node->next;
}
// Thread exit integration point. The default implementation uses a C++ TLS
// holder; a platform TLS key can invoke the same callback when substituted.
class PoolThreadExitHook {
    PoolThreadCleanup cleanup_;
public:
    explicit PoolThreadExitHook(void (*flush)() noexcept) noexcept : cleanup_{flush, nullptr} {
        addPoolThreadCleanup(&cleanup_);
    }
    PoolThreadExitHook(const PoolThreadExitHook&) = delete;
    ~PoolThreadExitHook() { removePoolThreadCleanup(&cleanup_); }
};
inline void flushPoolThreadCaches() noexcept {
    for (auto* node = poolThreadCleanups; node; node = node->next) node->flush();
}

inline const PoolThreadContext& poolThreadContext() noexcept {
    return poolThreadContextValue;
}

// Call after hard binding. A scheduling hint or a multi-CPU mask is not a bind.
inline bool isCurrentThreadBoundTo(unsigned cpu) noexcept {
#if defined(__linux__)
    std::size_t count = std::max<std::size_t>(CPU_SETSIZE, static_cast<std::size_t>(cpu) + 1);
    for (;;) {
        const auto bytes = CPU_ALLOC_SIZE(count);
        auto* mask = CPU_ALLOC(count);
        if (!mask) return false;
        CPU_ZERO_S(bytes, mask);
        const int rc = ::sched_getaffinity(0, bytes, mask);
        const int error = errno;
        const bool match = rc == 0 && CPU_COUNT_S(bytes, mask) == 1 &&
                           CPU_ISSET_S(cpu, bytes, mask);
        CPU_FREE(mask);
        if (rc == 0) return match;
        if (error != EINVAL || count > static_cast<std::size_t>(std::numeric_limits<int>::max()) / 2)
            return false;
        count *= 2;
    }
#elif defined(_WIN32)
    GROUP_AFFINITY affinity{};
    if (GetActiveProcessorGroupCount() != 1 || cpu >= sizeof(KAFFINITY) * 8 ||
        !GetThreadGroupAffinity(GetCurrentThread(), &affinity)) return false;
    return affinity.Mask == (KAFFINITY{1} << cpu);
#else
    (void)cpu;
    return false;
#endif
}

struct PoolThreadRegistration {
    PoolShardRegistry* registry = nullptr;
    std::size_t base = 0, lane = 0;
    void reset() noexcept {
        flushPoolThreadCaches();
        poolThreadContextValue = {};
        if (registry) {
            registry->release(base, lane);
            registry = nullptr;
        }
    }
    ~PoolThreadRegistration() { reset(); }
};

inline PoolThreadRegistration& poolThreadRegistration() {
    thread_local PoolThreadRegistration registration;
    return registration;
}

// The first registration freezes the process topology. Pass the launcher's
// allowed CPU list, never the already-pinned worker's single-CPU mask.
inline bool registerBoundPoolThread(unsigned cpu,
    const std::vector<multi_platforms::CPUCoreInfo>& allowed) {
    auto& registration = poolThreadRegistration();
    registration.reset();
    if (!isCurrentThreadBoundTo(cpu)) return false;
    static auto* const registry = new PoolShardRegistry(allowed);
    if (!registry->acquire(cpu, poolThreadContextValue, registration.base, registration.lane)) return false;
    registration.registry = registry;
    return true;
}

inline void unregisterPoolThread() noexcept {
    poolThreadRegistration().reset();
}

} // namespace bh_pool
