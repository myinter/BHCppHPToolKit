// SPDX-License-Identifier: MIT
#pragma once

#include <BHCppHPToolKit/MultiThreadAndMutex/BHLocks.hpp>
#include "PoolThreadContext.hpp"
#include "OSPageAllocator.hpp"
#include "../MultiThreadAndMutex/BHLocks.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <type_traits>
#include <cstring>

namespace bh_pool {
// Stack-only, thread-confined scope for bounded destruction loops. Each token
// already pins its owner. Never merge different owners, shards or pool types.
class RemoteFreeBatch {
    using Submit = void (*)(void*, const std::byte*, std::size_t) noexcept;
    inline static thread_local RemoteFreeBatch* active_ = nullptr;
    RemoteFreeBatch* previous_ = active_;
    void* owner_ = nullptr;
    Submit submit_ = nullptr;
    std::size_t count_ = 0;
    std::byte entries_[8 * 32];
public:
    RemoteFreeBatch() noexcept { active_ = this; }
    RemoteFreeBatch(const RemoteFreeBatch&) = delete;
    RemoteFreeBatch& operator=(const RemoteFreeBatch&) = delete;
    ~RemoteFreeBatch() { active_ = previous_; flush(); }
    static RemoteFreeBatch* current() noexcept { return active_; }
    void flush() noexcept {
        if (count_) submit_(owner_, entries_, std::exchange(count_, 0));
    }
    template<class Entry>
    void append(void* owner, Submit submit, const Entry& entry) noexcept {
        static_assert(sizeof(Entry) <= 32 && std::is_trivially_copyable_v<Entry>);
        if (count_ && (owner_ != owner || submit_ != submit)) flush();
        owner_ = owner;
        submit_ = submit;
        std::memcpy(entries_ + count_ * sizeof(Entry), &entry, sizeof(Entry));
        if (++count_ == 8) flush();
    }
};
} // namespace bh_pool

#include "PoolIntrusiveCache.hpp"
