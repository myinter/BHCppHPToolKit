// SPDX-License-Identifier: MIT
#pragma once

#include "../MultiPlatforms/PlatformMemory.hpp"
#include "../MultiThreadAndMutex/BHLocks.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <iterator>
#include <limits>
#include <list>
#include <memory>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

#ifdef __linux__
#include <sys/mman.h>
#endif

#if defined(__linux__) && defined(MAP_HUGETLB) && defined(MAP_ANONYMOUS)
#define BH_BLOCK_POOL_HAS_HUGETLB 1
#else
#define BH_BLOCK_POOL_HAS_HUGETLB 0
#endif

namespace block_pool_detail {

inline constexpr bool hasHugeTLB = BH_BLOCK_POOL_HAS_HUGETLB != 0;

// A mapping is split into base-page-aligned extents. Releasing an extent
// splices its existing metadata node back into the free list without allocation.
class HugePageRanges {
    struct Range {
        std::size_t offset;
        std::size_t size;
    };
    using List = std::list<Range>;

public:
    using Iterator = List::iterator;

    explicit HugePageRanges(std::size_t size) : free_{{0, size}} {}

    Iterator claim(std::size_t size) {
        for (auto it = free_.begin(); it != free_.end(); ++it) {
            if (it->size < size) continue;
            if (it->size == size) {
                live_.splice(live_.end(), free_, it);
                return it;
            }
            live_.push_back({it->offset, size});
            it->offset += size;
            it->size -= size;
            return std::prev(live_.end());
        }
        return live_.end();
    }

    bool valid(Iterator it) const { return it != live_.end(); }
    std::size_t offset(Iterator it) const { return it->offset; }

    void release(Iterator it) noexcept {
        auto next = free_.begin();
        while (next != free_.end() && next->offset < it->offset) ++next;
        free_.splice(next, live_, it);
        if (next != free_.end() && it->offset + it->size == next->offset) {
            it->size += next->size;
            free_.erase(next);
        }
        if (it != free_.begin()) {
            auto previous = std::prev(it);
            if (previous->offset + previous->size == it->offset) {
                previous->size += it->size;
                free_.erase(it);
            }
        }
    }

private:
    List free_;
    List live_;
};

class HugePageMapping {
public:
    HugePageMapping(std::size_t size, int pageShift,
                    std::uint32_t numaNode = 0,
                    multi_platforms::NumaPolicy numaPolicy = multi_platforms::NumaPolicy::Off)
        : size_(size), ranges_(size) {
#if BH_BLOCK_POOL_HAS_HUGETLB
        // Linux encodes log2(page size) in the six bits starting at bit 26.
        constexpr auto hugeShift = 26u;
        const auto pageFlag = static_cast<int>(static_cast<unsigned>(pageShift) << hugeShift);
        void* mapped = ::mmap(nullptr, size, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB | pageFlag, -1, 0);
        if (mapped == MAP_FAILED) {
            throw std::system_error(errno, std::generic_category(), "mmap MAP_HUGETLB");
        }
        data_ = static_cast<unsigned char*>(mapped);
        if (numaPolicy != multi_platforms::NumaPolicy::Off) {
            (void)multi_platforms::bind_memory_to_numa(data_, size_, numaNode, numaPolicy);
        }
#else
        (void)size_;
        (void)pageShift;
        (void)numaNode;
        (void)numaPolicy;
        throw std::logic_error("BlockMemPool HugeTLB backend is unavailable");
#endif
    }

    ~HugePageMapping() {
#if BH_BLOCK_POOL_HAS_HUGETLB
        ::munmap(data_, size_);
#endif
    }

    HugePageMapping(const HugePageMapping&) = delete;
    HugePageMapping& operator=(const HugePageMapping&) = delete;

    SmartLock lock;
    unsigned char* data() const noexcept { return data_; }
    HugePageRanges& ranges() noexcept { return ranges_; }

private:
    std::size_t size_;
    HugePageRanges ranges_;
    unsigned char* data_ = nullptr;
};

class HugePageExtent {
public:
    HugePageExtent() = default;
    HugePageExtent(std::shared_ptr<HugePageMapping> mapping, HugePageRanges::Iterator range)
        : mapping_(std::move(mapping)), range_(range),
          data_(mapping_->data() + mapping_->ranges().offset(range_)) {}

    HugePageExtent(HugePageExtent&& other) noexcept
        : mapping_(std::move(other.mapping_)), range_(other.range_),
          data_(std::exchange(other.data_, nullptr)) {}

    HugePageExtent& operator=(HugePageExtent&& other) noexcept {
        if (this != &other) {
            if (mapping_) {
                SmartLock::Guard guard(mapping_->lock);
                mapping_->ranges().release(range_);
            }
            mapping_ = std::move(other.mapping_);
            range_ = other.range_;
            data_ = std::exchange(other.data_, nullptr);
        }
        return *this;
    }

    ~HugePageExtent() {
        if (mapping_) {
            SmartLock::Guard guard(mapping_->lock);
            mapping_->ranges().release(range_);
        }
    }

    HugePageExtent(const HugePageExtent&) = delete;
    HugePageExtent& operator=(const HugePageExtent&) = delete;
    unsigned char* data() const noexcept { return data_; }

private:
    std::shared_ptr<HugePageMapping> mapping_;
    HugePageRanges::Iterator range_;
    unsigned char* data_ = nullptr;
};

class HugePageArena {
public:
    explicit HugePageArena(int pageShift,
                           std::uint32_t numaNode = 0,
                           multi_platforms::NumaPolicy numaPolicy = multi_platforms::NumaPolicy::Off)
        : pageSize_(std::size_t{1} << pageShift),
          pageShift_(pageShift),
          numaNode_(numaNode),
          numaPolicy_(numaPolicy) {
        // Reserve one mapping at startup so configuration errors surface early.
        mappings_.push_back(std::make_shared<HugePageMapping>(
            pageSize_, pageShift_, numaNode_, numaPolicy_));
    }

    HugePageExtent allocate(std::size_t size) {
        SmartLock::Guard guard(lock_);
        for (const auto& mapping : mappings_) {
            SmartLock::Guard pageGuard(mapping->lock);
            auto range = mapping->ranges().claim(size);
            if (mapping->ranges().valid(range)) return {mapping, range};
        }

        if (size > std::numeric_limits<std::size_t>::max() - (pageSize_ - 1))
            throw std::bad_alloc();
        const auto length = (size + pageSize_ - 1) / pageSize_ * pageSize_;
        auto mapping = std::make_shared<HugePageMapping>(
            length, pageShift_, numaNode_, numaPolicy_);
        auto range = mapping->ranges().claim(size);
        mappings_.push_back(mapping);
        return {std::move(mapping), range};
    }

private:
    const std::size_t pageSize_;
    const int pageShift_;
    const std::uint32_t numaNode_;
    const multi_platforms::NumaPolicy numaPolicy_;
    SmartLock lock_;
    std::vector<std::shared_ptr<HugePageMapping>> mappings_;
};

// Manages per-NUMA-node HugePageArena instances for a given huge-page shift so
// threads on different NUMA nodes never suballocate remote huge-page slices.
class NumaHugePageArenaSet {
public:
    static constexpr std::size_t kMaxNumaNodes = 64;

    explicit NumaHugePageArenaSet(int pageShift) noexcept : pageShift_(pageShift) {
        for (auto& slot : arenas_) slot.store(nullptr, std::memory_order_relaxed);
    }

    HugePageArena* arenaFor(std::uint32_t node, multi_platforms::NumaPolicy policy) {
        if (!hasHugeTLB) return nullptr;
        const std::size_t idx = (policy != multi_platforms::NumaPolicy::Off && node < kMaxNumaNodes)
            ? static_cast<std::size_t>(node)
            : 0u;
        if (auto* existing = arenas_[idx].load(std::memory_order_acquire)) {
            return existing;
        }
        SmartLock::Guard guard(lock_);
        if (auto* existing = arenas_[idx].load(std::memory_order_relaxed)) {
            return existing;
        }
        auto* created = new HugePageArena(pageShift_, static_cast<std::uint32_t>(idx), policy);
        arenas_[idx].store(created, std::memory_order_release);
        return created;
    }

private:
    const int pageShift_;
    SmartLock lock_;
    std::array<std::atomic<HugePageArena*>, kMaxNumaNodes> arenas_{};
};

}  // namespace block_pool_detail

#undef BH_BLOCK_POOL_HAS_HUGETLB
