// SPDX-License-Identifier: MIT
// Copyright (c) 2025 Bighiung

#pragma once

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#if defined(__MINGW32__) && __has_include(<pthread.h>)
#include <pthread.h>
#endif
#elif defined(__linux__)
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#elif defined(__APPLE__)
#include <pthread.h>
#include <mach/mach.h>
#include <mach/thread_policy.h>
#include <sys/sysctl.h>
#endif

namespace multi_platforms {

enum class ThreadPriority {
    UI,
    High,
    Normal,
    Background
};

// CPU类型枚举 / CPU type enumeration
enum class CPUCoreType {
    Unknown, // 未知 Unknown
    Big, // 大核心 Big
    Medium, // 中核 Medium
    Little, // 小核 Little
    HyperThread // 超线程逻辑核 Hyper-thread
};

// CPU类型信息结构体 / CPU type information struct
struct CPUCoreInfo {
    unsigned int index = 0;           // 逻辑核 ID / Logical CPU index
    CPUCoreType type = CPUCoreType::Unknown;
    unsigned int physicalCoreId = 0;  // 所属物理核 ID / Physical core ID (shared by SMT siblings)
    unsigned int clusterId = 0;       // 所属 Cluster / CCD（L3 共享域 ID）/ L3 cache domain (CCD/Cluster) ID
    unsigned int numaNode = 0;        // 所属 NUMA 节点 ID / NUMA node ID
};

namespace detail {

#ifdef _WIN32
template<class Handle>
inline HANDLE windowsThreadHandle(Handle handle) {
    if constexpr (std::is_pointer_v<Handle>) return static_cast<HANDLE>(handle);
#if defined(__MINGW32__) && __has_include(<pthread.h>)
    else return static_cast<HANDLE>(pthread_gethandle(static_cast<pthread_t>(handle)));
#else
    else return reinterpret_cast<HANDLE>(handle);
#endif
}
#endif

inline bool readTextFile(const std::string& path, std::string& output) {
    std::ifstream file(path.c_str(), std::ios::in);
    if (!file.is_open()) {
        return false;
    }

    std::string line;
    if (!std::getline(file, line)) {
        return false;
    }

    output = line;
    return true;
}

inline bool readUnsignedIntFile(const std::string& path, unsigned int& value) {
    std::ifstream file(path.c_str(), std::ios::in);
    if (!file.is_open()) {
        return false;
    }

    file >> value;
    return !file.fail();
}

inline std::vector<unsigned int> parseCPUIndexList(const std::string& text) {
    std::vector<unsigned int> result;
    std::size_t start = 0;

    while (start < text.size()) {
        std::size_t end = text.find(',', start);
        if (end == std::string::npos) {
            end = text.size();
        }

        const std::string token = text.substr(start, end - start);
        const std::size_t dashPos = token.find('-');
        if (dashPos == std::string::npos) {
            if (!token.empty()) {
                result.push_back(static_cast<unsigned int>(std::strtoul(token.c_str(), NULL, 10)));
            }
        } else {
            const unsigned int rangeStart = static_cast<unsigned int>(std::strtoul(token.substr(0, dashPos).c_str(), NULL, 10));
            const unsigned int rangeEnd = static_cast<unsigned int>(std::strtoul(token.substr(dashPos + 1).c_str(), NULL, 10));
            for (unsigned int value = rangeStart; value <= rangeEnd; ++value) {
                result.push_back(value);
            }
        }

        start = end + 1;
    }

    return result;
}

inline CPUCoreType classifyTierByRank(std::size_t rank, std::size_t tierCount) {
    if (tierCount <= 1) {
        return CPUCoreType::Unknown;
    }
    if (tierCount == 2) {
        return rank == 0 ? CPUCoreType::Big : CPUCoreType::Little;
    }
    if (rank == 0) {
        return CPUCoreType::Big;
    }
    if (rank + 1 == tierCount) {
        return CPUCoreType::Little;
    }
    return CPUCoreType::Medium;
}

#ifdef __APPLE__
inline bool sysctlUnsignedInt(const char* name, unsigned int& value) {
    size_t size = sizeof(value);
    return sysctlbyname(name, &value, &size, NULL, 0) == 0;
}
#endif

// 收集CPU核心信息列表 / Collect CPU core information list
inline std::vector<CPUCoreInfo> collectCPUCoreInfos() {
    std::vector<CPUCoreInfo> infos;

#ifdef _WIN32
    SYSTEM_INFO systemInfo;
    GetSystemInfo(&systemInfo);
    const unsigned int logicalCount = static_cast<unsigned int>(systemInfo.dwNumberOfProcessors);
    infos.resize(logicalCount);
    for (unsigned int i = 0; i < logicalCount; ++i) {
        infos[i].index = i;
        infos[i].type = CPUCoreType::Unknown;
        infos[i].physicalCoreId = i;
        infos[i].clusterId = i;
        infos[i].numaNode = 0;
    }

    auto queryRelation = [&](LOGICAL_PROCESSOR_RELATIONSHIP rel, auto&& visitor) {
        DWORD bufferSize = 0;
        GetLogicalProcessorInformationEx(rel, NULL, &bufferSize);
        if (bufferSize == 0) return;
        std::vector<unsigned char> buffer(bufferSize);
        auto* ptr = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data());
        if (!GetLogicalProcessorInformationEx(rel, ptr, &bufferSize)) return;
        DWORD processed = 0;
        while (processed < bufferSize) {
            auto* cur = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data() + processed);
            visitor(*cur);
            processed += cur->Size;
        }
    };

    unsigned int nextPhysicalId = 0;
    queryRelation(RelationProcessorCore, [&](const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX& cur) {
        if (cur.Relationship != RelationProcessorCore) return;
        const bool hasSMT = (cur.Processor.Flags & LTP_PC_SMT) != 0;
        const DWORD_PTR mask = cur.Processor.GroupMask[0].Mask;
        bool firstLogical = true;
        const unsigned int physId = nextPhysicalId++;
        for (unsigned int bit = 0; bit < sizeof(DWORD_PTR) * 8 && bit < logicalCount; ++bit) {
            if ((mask & (static_cast<DWORD_PTR>(1) << bit)) == 0) continue;
            infos[bit].physicalCoreId = physId;
            // Without an L3 relation, keep distinct physical cores separate.
            infos[bit].clusterId = physId;
            infos[bit].type = (hasSMT && !firstLogical) ? CPUCoreType::HyperThread : CPUCoreType::Unknown;
            firstLogical = false;
        }
    });

    unsigned int nextClusterId = 0;
    queryRelation(RelationCache, [&](const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX& cur) {
        if (cur.Relationship != RelationCache || cur.Cache.Level != 3) return;
        const DWORD_PTR mask = cur.Cache.GroupMask.Mask;
        const unsigned int cid = logicalCount + nextClusterId++;
        for (unsigned int bit = 0; bit < sizeof(DWORD_PTR) * 8 && bit < logicalCount; ++bit) {
            if ((mask & (static_cast<DWORD_PTR>(1) << bit)) != 0) {
                infos[bit].clusterId = cid;
            }
        }
    });
    std::map<unsigned int, unsigned int> clusterRemap;
    for (auto& cpu : infos) {
        const auto next = static_cast<unsigned int>(clusterRemap.size());
        cpu.clusterId = clusterRemap.emplace(cpu.clusterId, next).first->second;
    }

    queryRelation(RelationNumaNode, [&](const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX& cur) {
        if (cur.Relationship != RelationNumaNode) return;
        const DWORD_PTR mask = cur.NumaNode.GroupMask.Mask;
        const unsigned int nodeId = static_cast<unsigned int>(cur.NumaNode.NodeNumber);
        for (unsigned int bit = 0; bit < sizeof(DWORD_PTR) * 8 && bit < logicalCount; ++bit) {
            if ((mask & (static_cast<DWORD_PTR>(1) << bit)) != 0) {
                infos[bit].numaNode = nodeId;
            }
        }
    });

#elif defined(__linux__)
    unsigned int logicalCount = static_cast<unsigned int>(std::thread::hardware_concurrency());
    if (logicalCount == 0) {
        long detected = sysconf(_SC_NPROCESSORS_ONLN);
        logicalCount = detected > 0 ? static_cast<unsigned int>(detected) : 1;
    }

    // Online IDs can have holes. Keep the lookup table indexed by the OS ID.
    std::string online;
    if (readTextFile("/sys/devices/system/cpu/online", online)) {
        for (auto id : parseCPUIndexList(online))
            logicalCount = std::max(logicalCount, id + 1u);
    }
    infos.resize(logicalCount);
    std::vector<unsigned int> maxFreq(logicalCount, 0);
    std::vector<bool> primaryThread(logicalCount, true);
    std::vector<unsigned int> rawClusterIds(logicalCount, 0);

    for (unsigned int cpu = 0; cpu < logicalCount; ++cpu) {
        infos[cpu].index = cpu;
        infos[cpu].type = CPUCoreType::Unknown;
        infos[cpu].physicalCoreId = cpu;
        infos[cpu].clusterId = 0;
        infos[cpu].numaNode = 0;

        const std::string cpuBase = "/sys/devices/system/cpu/cpu" + std::to_string(cpu);
        std::string siblingsText;
        if (readTextFile(cpuBase + "/topology/thread_siblings_list", siblingsText)) {
            std::vector<unsigned int> siblings = parseCPUIndexList(siblingsText);
            if (!siblings.empty()) {
                const unsigned int leader = *std::min_element(siblings.begin(), siblings.end());
                infos[cpu].physicalCoreId = leader;
                if (cpu != leader) {
                    primaryThread[cpu] = false;
                    infos[cpu].type = CPUCoreType::HyperThread;
                }
            }
        }

        // Cache index numbers and topology/cluster_id are not portable L3 IDs.
        // Use the shared CPU list to identify the actual L3 domain. If it is
        // unavailable, group only SMT siblings rather than merging sockets.
        rawClusterIds[cpu] = infos[cpu].physicalCoreId;
        for (unsigned int index = 0; index < 32; ++index) {
            const auto cache = cpuBase + "/cache/index" + std::to_string(index);
            unsigned int level = 0;
            if (!readUnsignedIntFile(cache + "/level", level)) break;
            if (level != 3) continue;
            std::string shared;
            if (!readTextFile(cache + "/shared_cpu_list", shared)) continue;
            const auto ids = parseCPUIndexList(shared);
            if (!ids.empty()) rawClusterIds[cpu] = *std::min_element(ids.begin(), ids.end());
            break;
        }

        if (!readUnsignedIntFile(cpuBase + "/cpufreq/cpuinfo_max_freq", maxFreq[cpu])) {
            readUnsignedIntFile(cpuBase + "/cpufreq/scaling_max_freq", maxFreq[cpu]);
        }
    }

    // Normalize cluster IDs into dense 0..N-1 range.
    std::map<unsigned int, unsigned int> clusterRemap;
    for (unsigned int cpu = 0; cpu < logicalCount; ++cpu) {
        const unsigned int raw = rawClusterIds[cpu];
        auto it = clusterRemap.find(raw);
        if (it == clusterRemap.end()) {
            const unsigned int nextId = static_cast<unsigned int>(clusterRemap.size());
            clusterRemap[raw] = nextId;
            infos[cpu].clusterId = nextId;
        } else {
            infos[cpu].clusterId = it->second;
        }
    }

    // Populate NUMA node IDs from /sys/devices/system/node/online.
    std::string onlineNodesText;
    if (readTextFile("/sys/devices/system/node/online", onlineNodesText)) {
        const auto nodes = parseCPUIndexList(onlineNodesText);
        for (unsigned int nodeId : nodes) {
            std::string nodeCpuText;
            if (readTextFile("/sys/devices/system/node/node" + std::to_string(nodeId) + "/cpulist", nodeCpuText)) {
                const auto nodeCpus = parseCPUIndexList(nodeCpuText);
                for (unsigned int cpu : nodeCpus) {
                    if (cpu < logicalCount) {
                        infos[cpu].numaNode = nodeId;
                    }
                }
            }
        }
    }

    std::set<unsigned int, std::greater<unsigned int> > tiers;
    for (unsigned int cpu = 0; cpu < logicalCount; ++cpu) {
        if (primaryThread[cpu] && maxFreq[cpu] > 0) {
            tiers.insert(maxFreq[cpu]);
        }
    }

    std::map<unsigned int, CPUCoreType> tierTypes;
    std::size_t rank = 0;
    for (std::set<unsigned int, std::greater<unsigned int> >::const_iterator it = tiers.begin(); it != tiers.end(); ++it, ++rank) {
        tierTypes[*it] = classifyTierByRank(rank, tiers.size());
    }

    for (unsigned int cpu = 0; cpu < logicalCount; ++cpu) {
        if (!primaryThread[cpu]) {
            continue;
        }
        std::map<unsigned int, CPUCoreType>::const_iterator found = tierTypes.find(maxFreq[cpu]);
        if (found != tierTypes.end()) {
            infos[cpu].type = found->second;
        }
    }

#elif defined(__APPLE__)
    unsigned int logicalCount = 0;
    if (!sysctlUnsignedInt("hw.logicalcpu", logicalCount)) {
        logicalCount = static_cast<unsigned int>(std::thread::hardware_concurrency());
    }
    if (logicalCount == 0) {
        logicalCount = 1;
    }

    infos.resize(logicalCount);
    for (unsigned int i = 0; i < logicalCount; ++i) {
        infos[i].index = i;
        infos[i].type = CPUCoreType::Unknown;
        infos[i].physicalCoreId = i;
        infos[i].clusterId = 0;
        infos[i].numaNode = 0;
    }

    unsigned int perfLevelCount = 0;
    if (sysctlUnsignedInt("hw.nperflevels", perfLevelCount) && perfLevelCount > 1) {
        unsigned int offset = 0;
        for (unsigned int level = 0; level < perfLevelCount && offset < logicalCount; ++level) {
            unsigned int levelCPUs = 0;
            std::string key = "hw.perflevel" + std::to_string(level) + ".logicalcpu";
            if (!sysctlUnsignedInt(key.c_str(), levelCPUs)) {
                key = "hw.perflevel" + std::to_string(level) + ".logicalcpumax";
                if (!sysctlUnsignedInt(key.c_str(), levelCPUs)) {
                    continue;
                }
            }

            CPUCoreType type = classifyTierByRank(level, perfLevelCount);
            for (unsigned int i = 0; i < levelCPUs && offset < logicalCount; ++i, ++offset) {
                infos[offset].type = type;
                infos[offset].clusterId = level;
            }
        }
    } else {
        unsigned int physicalCount = 0;
        if (sysctlUnsignedInt("hw.physicalcpu", physicalCount) && physicalCount > 0 && logicalCount > physicalCount) {
            for (unsigned int i = physicalCount; i < logicalCount; ++i) {
                infos[i].type = CPUCoreType::HyperThread;
                infos[i].physicalCoreId = i % physicalCount;
            }
        }
    }

#else
    unsigned int logicalCount = static_cast<unsigned int>(std::thread::hardware_concurrency());
    if (logicalCount == 0) {
        logicalCount = 1;
    }
    infos.resize(logicalCount);
    for (unsigned int i = 0; i < logicalCount; ++i) {
        infos[i].index = i;
        infos[i].type = CPUCoreType::Unknown;
        infos[i].physicalCoreId = i;
        infos[i].clusterId = 0;
        infos[i].numaNode = 0;
    }
#endif

    return infos;
}

} // namespace detail

inline void setThreadPriority(std::thread &t, ThreadPriority p) {
#ifdef _WIN32
    int pri = THREAD_PRIORITY_NORMAL;
    switch (p) {
        case ThreadPriority::UI: pri = THREAD_PRIORITY_TIME_CRITICAL; break;
        case ThreadPriority::High: pri = THREAD_PRIORITY_HIGHEST; break;
        case ThreadPriority::Normal: pri = THREAD_PRIORITY_NORMAL; break;
        case ThreadPriority::Background: pri = THREAD_PRIORITY_LOWEST; break;
    }
    SetThreadPriority(detail::windowsThreadHandle(t.native_handle()), pri);
#elif defined(__linux__) || defined(__APPLE__)
    sched_param sch{};
    int policy = SCHED_OTHER;
    pthread_getschedparam(t.native_handle(), &policy, &sch);
    switch (p) {
        case ThreadPriority::UI:
            policy = SCHED_FIFO;
            sch.sched_priority = sched_get_priority_max(SCHED_FIFO);
            break;
        case ThreadPriority::High:
            policy = SCHED_FIFO;
            sch.sched_priority = (sched_get_priority_max(SCHED_FIFO) * 3) / 4;
            break;
        case ThreadPriority::Normal:
            policy = SCHED_OTHER;
            sch.sched_priority = 0;
            break;
        case ThreadPriority::Background:
            policy = SCHED_OTHER;
            sch.sched_priority = 0;
            break;
    }
    pthread_setschedparam(t.native_handle(), policy, &sch);
#else
    (void)t;
    (void)p;
#endif
}

// 将某个线程绑定到某个CPU核心 / Bind a thread to a specific CPU core
inline bool bindThreadToCPU(std::thread &t, unsigned int cpuIndex) {
#ifdef _WIN32
    if (cpuIndex >= sizeof(DWORD_PTR) * 8) return false;
    DWORD_PTR mask = static_cast<DWORD_PTR>(1) << cpuIndex;
    return SetThreadAffinityMask(detail::windowsThreadHandle(t.native_handle()), mask) != 0;
#elif defined(__linux__)
    if (cpuIndex >= CPU_SETSIZE) return false;
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(cpuIndex, &cpuset);
    return pthread_setaffinity_np(t.native_handle(), sizeof(cpu_set_t), &cpuset) == 0;
#elif defined(__APPLE__)
    thread_port_t machThreadPort = pthread_mach_thread_np(t.native_handle());
    thread_affinity_policy_data_t policy;
    policy.affinity_tag = static_cast<integer_t>(cpuIndex + 1);
    return thread_policy_set(machThreadPort,
                             THREAD_AFFINITY_POLICY,
                             reinterpret_cast<thread_policy_t>(&policy),
                             THREAD_AFFINITY_POLICY_COUNT) == KERN_SUCCESS;
#else
    (void)t;
    (void)cpuIndex;
    return false;
#endif
}

// 将当前线程绑定到某个CPU核心 / Bind the current thread to a specific CPU core
inline bool bindCurrentThreadToCPU(unsigned int cpuIndex) {
#ifdef _WIN32
    if (cpuIndex >= sizeof(DWORD_PTR) * 8) return false;
    if (!SetThreadAffinityMask(GetCurrentThread(), static_cast<DWORD_PTR>(1) << cpuIndex))
        return false;
#elif defined(__linux__)
    if (cpuIndex >= CPU_SETSIZE) return false;
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(cpuIndex, &cpuset);
    if (pthread_setaffinity_np(pthread_self(), sizeof(cpuset), &cpuset) != 0)
        return false;
#elif defined(__APPLE__)
    // A Mach affinity tag is a hint, never a verified logical CPU ID.
    thread_affinity_policy_data_t policy;
    policy.affinity_tag = static_cast<integer_t>(cpuIndex + 1);
    return thread_policy_set(pthread_mach_thread_np(pthread_self()),
                             THREAD_AFFINITY_POLICY,
                             reinterpret_cast<thread_policy_t>(&policy),
                             THREAD_AFFINITY_POLICY_COUNT) == KERN_SUCCESS;
#else
    (void)cpuIndex;
    return false;
#endif
    return true;
}

inline int getCurrentCPUIndex() noexcept {
#if defined(__linux__)
    return ::sched_getcpu();
#elif defined(_WIN32)
    return static_cast<int>(::GetCurrentProcessorNumber());
#else
    return -1;
#endif
}

// 提供懒加载缓存的CPU核心信息列表 / Provide a lazily loaded cached list of CPU core information
inline const std::vector<CPUCoreInfo>& detectCPUCoreInfos() {
    static const std::vector<CPUCoreInfo> infos = detail::collectCPUCoreInfos();
    return infos;
}

inline const std::vector<CPUCoreInfo>& getCPUCoreInfos() {
    return detectCPUCoreInfos();
}

inline unsigned int getCPUCount() {
    return static_cast<unsigned int>(getCPUCoreInfos().size());
}

inline CPUCoreType getCPUCoreType(unsigned int cpuIndex) {
    const std::vector<CPUCoreInfo>& infos = getCPUCoreInfos();
    if (cpuIndex >= infos.size()) {
        return CPUCoreType::Unknown;
    }
    return infos[cpuIndex].type;
}

inline const CPUCoreInfo* getCPUCoreInfo(unsigned int cpuIndex) {
    const std::vector<CPUCoreInfo>& infos = getCPUCoreInfos();
    if (cpuIndex >= infos.size()) {
        return nullptr;
    }
    return &infos[cpuIndex];
}

// 获取指定逻辑核心所属的 Cluster / CCD（L3 共享域 ID）
inline unsigned int getCPUClusterId(unsigned int cpuIndex) {
    const auto* info = getCPUCoreInfo(cpuIndex);
    return info ? info->clusterId : 0u;
}

// 获取指定逻辑核心所属的 NUMA 节点 ID
inline unsigned int getCPUNumaNode(unsigned int cpuIndex) {
    const auto* info = getCPUCoreInfo(cpuIndex);
    return info ? info->numaNode : 0u;
}

// 获取当前主机 Cluster / CCD 总数
inline unsigned int getCPUClusterCount() {
    static const unsigned int count = []() -> unsigned int {
        const auto& infos = getCPUCoreInfos();
        unsigned int maxId = 0;
        for (const auto& info : infos) {
            if (info.clusterId > maxId) maxId = info.clusterId;
        }
        return infos.empty() ? 1u : (maxId + 1u);
    }();
    return count;
}

// 获取指定 Cluster / CCD 内的全部逻辑核心 ID
inline std::vector<unsigned int> getCPUIdsInCluster(unsigned int clusterId) {
    std::vector<unsigned int> result;
    for (const auto& info : getCPUCoreInfos()) {
        if (info.clusterId == clusterId) {
            result.push_back(info.index);
        }
    }
    return result;
}

// 获取当前线程所在核心的 Cluster / CCD ID（未绑核且平台不支持时返回 0）
inline unsigned int getCurrentCPUClusterId() {
    const int cpu = getCurrentCPUIndex();
    return cpu >= 0 ? getCPUClusterId(static_cast<unsigned int>(cpu)) : 0u;
}

// 获取当前线程所在核心的 NUMA 节点 ID（未绑核且平台不支持时返回 0）
inline unsigned int getCurrentCPUNumaNode() {
    const int cpu = getCurrentCPUIndex();
    return cpu >= 0 ? getCPUNumaNode(static_cast<unsigned int>(cpu)) : 0u;
}

} // namespace multi_platforms
