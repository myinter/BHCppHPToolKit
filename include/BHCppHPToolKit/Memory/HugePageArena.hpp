// SPDX-License-Identifier: MIT
#pragma once

#include "../MultiThreadAndMutex/BHLocks.hpp"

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
    HugePageMapping(std::size_t size, int pageShift)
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
#else
        (void)size_;
        (void)pageShift;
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
    explicit HugePageArena(int pageShift)
        : pageSize_(std::size_t{1} << pageShift), pageShift_(pageShift) {
        // Reserve one mapping at startup so configuration errors surface early.
        mappings_.push_back(std::make_shared<HugePageMapping>(pageSize_, pageShift_));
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
        auto mapping = std::make_shared<HugePageMapping>(length, pageShift_);
        auto range = mapping->ranges().claim(size);
        mappings_.push_back(mapping);
        return {std::move(mapping), range};
    }

private:
    const std::size_t pageSize_;
    const int pageShift_;
    SmartLock lock_;
    std::vector<std::shared_ptr<HugePageMapping>> mappings_;
};

}  // namespace block_pool_detail

#undef BH_BLOCK_POOL_HAS_HUGETLB
