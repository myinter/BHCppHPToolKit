// SPDX-License-Identifier: MIT
#pragma once

#include "BlockSizeClasses.hpp"
#include "OSPageAllocator.hpp"
#include "PoolThreadContext.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <utility>
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif
#if defined(_WIN32)
#include <windows.h>
#include <intrin.h>
#else
#include <pthread.h>
#endif
#if defined(__linux__) && defined(__GLIBC__) && __has_include(<sys/rseq.h>) && \
    (defined(__x86_64__) || defined(__aarch64__))
#include <sys/rseq.h>
#define BH_BMALLOC_GLIBC_RSEQ 1
#pragma weak __rseq_size
#pragma weak __rseq_offset
#else
#define BH_BMALLOC_GLIBC_RSEQ 0
#endif
#if defined(__linux__)
#include <fcntl.h>
#include <sched.h>
#include <unistd.h>
#endif

namespace bmalloc {
namespace detail {

#if defined(_MSC_VER)
#define BH_BMALLOC_INLINE __forceinline
#define BH_BMALLOC_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define BH_BMALLOC_INLINE inline __attribute__((always_inline))
#define BH_BMALLOC_NOINLINE __attribute__((noinline))
#else
#define BH_BMALLOC_INLINE inline
#define BH_BMALLOC_NOINLINE
#endif

#ifndef BH_BMALLOC_SEGMENT_SHIFT
#define BH_BMALLOC_SEGMENT_SHIFT 22
#endif
static_assert(BH_BMALLOC_SEGMENT_SHIFT == 22 || BH_BMALLOC_SEGMENT_SHIFT == 25);
inline constexpr std::size_t segmentBytes = std::size_t{1} << BH_BMALLOC_SEGMENT_SHIFT;
inline constexpr std::size_t pageBytes = 65536;
inline constexpr std::size_t mediumBytes = 524288;
inline constexpr std::size_t maxRegular = mediumBytes;
inline constexpr std::size_t pageCount = segmentBytes / pageBytes;
// Keep the shared BlockMemPool size classes unchanged. Extra classes are
// available only through the explicit 8-byte-aligned allocation API.
inline constexpr unsigned baseClassCount = block_pool_detail::BlockSizeClasses::arithmetic(maxRegular) + 1;
inline constexpr unsigned classCount = baseClassCount;
static_assert(classCount <= 256);
static_assert([] {
    for (unsigned i = 0; i < baseClassCount; ++i)
        if (block_pool_detail::BlockSizeClasses::bytes(i) % alignof(std::max_align_t)) return false;
    return true;
}());
inline constexpr std::size_t domainCount = 256;
inline constexpr std::size_t cpuCount = 4096;
inline constexpr std::size_t bumpBatch = 256;
inline constexpr std::uint64_t magic = 0x424d414c4c4f4331ull;
static_assert(sizeof(void*) == 8 && alignof(std::max_align_t) <= 16);
using Pages = bh_pool::detail::OSPageAllocator;
using Mapping = Pages::Mapping;
using Policy = multi_platforms::NumaPolicy;

struct Node { Node* next; };
struct Segment;
struct Domain;
struct alignas(64) Page {
    Node* free = nullptr;             // allocation list, owner only
    Segment* segment = nullptr;
    Page* next = nullptr;             // owned list or abandoned inbox
    Page* prev = nullptr;             // owned size-class list
    std::atomic<std::uintptr_t> owner{0};
    std::uint32_t bump = 0;
    std::uint32_t capacity = 0;
    std::uint16_t index = 0;
    std::uint16_t sliceOffset = 0;      // distance to the first slice
    std::uint8_t cls = 0;
    std::uint8_t span = 0;
    bool inFull = false;
    alignas(64) std::atomic<Node*> xthreadFree{nullptr};
    std::uint64_t emptySince = 0;
    bool emptyObserved = false;
    unsigned char* data() noexcept;
};
static_assert(sizeof(Page) == 128 && offsetof(Page, xthreadFree) == 64);
// The 32 MiB layout has 512 descriptors, so its control area spans two
// slices. The default 4 MiB layout needs only one.
inline constexpr std::size_t headerPages = pageCount <= 64 ? 1 : 2;
struct alignas(64) Segment {
    const std::uint64_t signature = magic;
    const std::uint32_t kind = 0;
    unsigned hugeShift = 0;
    Mapping mapping{};
    Domain* domain = nullptr;
    Segment* next = nullptr;
    std::array<std::uint64_t, pageCount / 64> occupied{};
    std::array<std::uint64_t, pageCount / 64> purged{};
    std::uint64_t idleSince = 0;
    bool idleObserved = false;
    std::size_t directSize = 0;
    std::array<Page, pageCount> pages{};
    Segment() noexcept {
        occupied[0] = (std::uint64_t{1} << headerPages) - 1;
        for (std::size_t i = 0; i < pageCount; ++i) {
            pages[i].segment = this;
            pages[i].index = static_cast<std::uint16_t>(i);
        }
    }
};
static_assert(sizeof(Segment) <= headerPages * pageBytes);
inline constexpr std::size_t directHeaderBytes =
    (sizeof(Segment) + pageBytes - 1) & ~(pageBytes - 1);
static_assert(directHeaderBytes / pageBytes < pageCount);
static_assert(std::atomic<Node*>::is_always_lock_free);
inline unsigned char* Page::data() noexcept {
    return reinterpret_cast<unsigned char*>(segment) + std::size_t(index) * pageBytes;
}
struct Lock {
    std::atomic_flag flag = ATOMIC_FLAG_INIT;
    void lock() noexcept {
        while (flag.test_and_set(std::memory_order_acquire)) {
#if defined(__x86_64__) || defined(_M_X64)
            _mm_pause();
#elif defined(__aarch64__)
            __asm__ __volatile__("yield");
#endif
        }
    }
    void unlock() noexcept { flag.clear(std::memory_order_release); }
};
struct Guard {
    Lock& lock;
    explicit Guard(Lock& l) noexcept : lock(l) { lock.lock(); }
    ~Guard() { lock.unlock(); }
};
struct alignas(64) Domain {
    std::atomic<std::uint64_t> key{0};
    std::atomic<std::uint64_t> nextMaintenance{0};
    Lock lock;                       // slow segment management and inbox consumer
    Segment* segments = nullptr;
    std::array<std::atomic<Page*>, classCount> inbox{};
    std::array<Page*, classCount> abandoned{};
    std::size_t segmentCount = 0;
    unsigned maintenanceClass = 0;
};
struct alignas(64) Heap {
    alignas(64) std::array<Page*, 129> pagesDirect{};
    std::array<Page*, classCount> direct{};
    std::array<Page*, classCount> owned{};
    std::array<Page*, classCount> full{};
    std::array<Page*, classCount> cursor{};
    constexpr Heap() noexcept;
};
inline constinit Page emptyPage{};
constexpr Heap::Heap() noexcept {
    direct.fill(&emptyPage);
    pagesDirect.fill(&emptyPage);
}
static_assert(offsetof(Heap, pagesDirect) == 0 && alignof(Heap) == 64);
inline constinit Heap emptyHeap{};
inline constexpr std::uintptr_t directOwner = 1;
inline constinit std::array<Domain, domainCount> domains{};
inline constinit std::array<std::atomic<std::uint64_t>, cpuCount> cpuDomains{};
inline constinit std::atomic<unsigned> hugeConfig{0}; // high bit freezes configuration
inline constexpr unsigned started = 1u << 31;

#if defined(__ELF__) && (defined(__GNUC__) || defined(__clang__)) && !defined(BH_BMALLOC_DYNAMIC_TLS)
#define BH_BMALLOC_TLS __attribute__((tls_model("initial-exec")))
#else
#define BH_BMALLOC_TLS
#endif
inline thread_local Heap* tlsHeap BH_BMALLOC_TLS = &emptyHeap;
inline thread_local bool initializing BH_BMALLOC_TLS = false;

inline std::uint64_t nowMs() noexcept {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
inline std::uint64_t domainKey(std::uint32_t node, std::uint32_t l3) noexcept {
    return (std::uint64_t(node) + 1) << 32 | (std::uint64_t(l3) + 1);
}
// rseq supplies a CPU hint. Page ownership remains valid across migration.
inline int rseqCpu() noexcept {
#if BH_BMALLOC_GLIBC_RSEQ
    if (&__rseq_size && &__rseq_offset && __rseq_size >= 20) {
        auto* area = reinterpret_cast<const struct rseq*>(
            static_cast<const char*>(__builtin_thread_pointer()) + __rseq_offset);
        const auto cpu = __atomic_load_n(&area->cpu_id, __ATOMIC_RELAXED);
        if (cpu < cpuCount) return static_cast<int>(cpu);
    }
#endif
    return -1;
}
#if defined(__linux__)
// Read the first integer in a sysfs attribute without using the heap.
inline int cpuAttribute(unsigned cpu, unsigned index, const char* name) noexcept {
    char path[160];
    char* out = path;
    auto append = [&out](const char* text) { while (*text) *out++ = *text++; };
    auto number = [&out](unsigned value) {
        char digits[12]; unsigned n = 0;
        do { digits[n++] = char('0' + value % 10); value /= 10; } while (value);
        while (n) *out++ = digits[--n];
    };
    append("/sys/devices/system/cpu/cpu"); number(cpu);
    append("/cache/index"); number(index); append("/"); append(name); *out = 0;
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    char text[32];
    const auto count = ::read(fd, text, sizeof(text));
    ::close(fd);
    if (count <= 0 || text[0] < '0' || text[0] > '9') return -1;
    unsigned value = 0;
    for (std::ptrdiff_t i = 0; i < count && text[i] >= '0' && text[i] <= '9'; ++i) {
        value = value * 10 + unsigned(text[i] - '0');
        if (value >= cpuCount) return -1;
    }
    return static_cast<int>(value);
}
inline int l3FirstCpu(unsigned cpu) noexcept {
    for (unsigned index = 0; index < 8; ++index) {
        const int level = cpuAttribute(cpu, index, "level");
        if (level < 0) break;
        if (level == 3) return cpuAttribute(cpu, index, "shared_cpu_list");
    }
    return -1;
}
#endif
inline std::uint64_t currentDomainKey() noexcept {
    const auto& ctx = bh_pool::poolThreadContext();
#if defined(__linux__)
    int cpu = ctx.bound ? static_cast<int>(ctx.cpuId) : rseqCpu();
    if (cpu < 0) cpu = ::sched_getcpu();
    if (cpu >= 0 && static_cast<unsigned>(cpu) < cpuCount) {
        auto& slot = cpuDomains[static_cast<unsigned>(cpu)];
        if (const auto key = slot.load(std::memory_order_acquire)) return key;
        const auto node = ctx.bound ? ctx.numaNode : Pages::currentNode();
        const int first = l3FirstCpu(static_cast<unsigned>(cpu));
        if (!ctx.bound && ::sched_getcpu() != cpu)
            return (std::uint64_t(node) + 1) << 32;
        const auto key = first >= 0 ? domainKey(node, static_cast<std::uint32_t>(first))
            : (std::uint64_t(node) + 1) << 32;
        std::uint64_t empty = 0;
        if (slot.compare_exchange_strong(empty, key, std::memory_order_acq_rel, std::memory_order_acquire))
            return key;
        return empty;
    }
#endif
#if defined(_WIN32)
    if (!ctx.bound) {
        PROCESSOR_NUMBER cpu{};
        GetCurrentProcessorNumberEx(&cpu);
        const unsigned index = unsigned(cpu.Group) * 64 + cpu.Number;
        if (index < cpuCount) {
            const auto key = cpuDomains[index].load(std::memory_order_acquire);
            if (key) return key;
        }
    }
#endif
    if (ctx.bound && ctx.clusterIndex < UINT32_MAX)
        return domainKey(ctx.numaNode, static_cast<std::uint32_t>(ctx.clusterIndex));
    const int hintCpu = rseqCpu();
    if (hintCpu >= 0) {
        const auto key = cpuDomains[static_cast<unsigned>(hintCpu)].load(std::memory_order_relaxed);
        if (key) return key;
    }
    const auto node = Pages::currentNode();
    return (std::uint64_t(node) + 1) << 32; // node-only domain
}
inline Domain& domainFor(std::uint64_t key) noexcept {
    std::size_t index = static_cast<std::size_t>((key ^ (key >> 32)) * 11400714819323198485ull) % domainCount;
    for (std::size_t n = 0; n < domainCount; ++n, index = (index + 1) % domainCount) {
        auto& d = domains[index];
        auto found = d.key.load(std::memory_order_acquire);
        if (found == key) return d;
        if (!found && d.key.compare_exchange_strong(found, key, std::memory_order_acq_rel))
            return d;
        if (found == key) return d;
    }
    // A bounded table may lose locality when all entries are occupied.
    return domains[0];
}
inline unsigned classFor(std::size_t bytes) noexcept {
    return block_pool_detail::BlockSizeClasses::index(bytes);
}
inline std::size_t classBytes(unsigned cls) noexcept {
    return block_pool_detail::BlockSizeClasses::bytes(cls);
}
inline Page* pageFor(const void* p, Segment*& segment) noexcept {
    const auto addr = reinterpret_cast<std::uintptr_t>(p);
    segment = reinterpret_cast<Segment*>(addr & ~(std::uintptr_t(segmentBytes) - 1));
    auto* page = &segment->pages[(addr & (segmentBytes - 1)) >> 16];
    if (page->sliceOffset) [[unlikely]] page -= page->sliceOffset;
    return page;
}
inline void publish(Page* page, Domain& domain) noexcept {
    auto& inbox = domain.inbox[page->cls];
    Page* head = inbox.load(std::memory_order_relaxed);
    do { page->next = head; }
    while (!inbox.compare_exchange_weak(head, page, std::memory_order_release, std::memory_order_relaxed));
    // The consumer may now own the page.
}
// Detach an inbox batch before inspecting it. Pages in the detached batch
// remain occupied in their segments until a domain-locked collector sees them.
inline Page* takePublished(Domain& domain, unsigned cls, Heap* owner) noexcept {
    auto& inbox = domain.inbox[cls];
    Page* list = inbox.exchange(nullptr, std::memory_order_acquire);
    if (!list) return nullptr;
    Page* selected = nullptr;
    Page** link = &list;
    for (unsigned n = 0; *link && n < 8; ++n, link = &(*link)->next) {
        auto* p = *link;
        if (p->free || p->bump < p->capacity ||
            p->xthreadFree.load(std::memory_order_acquire)) {
            *link = p->next;
            selected = p;
            break;
        }
    }
    if (list) {
        Page* tail = list;
        while (tail->next) tail = tail->next;
        Page* head = inbox.load(std::memory_order_relaxed);
        do { tail->next = head; }
        while (!inbox.compare_exchange_weak(head, list, std::memory_order_release,
                                             std::memory_order_relaxed));
    }
    if (selected) {
        selected->next = nullptr;
        selected->emptyObserved = false;
        selected->owner.store(reinterpret_cast<std::uintptr_t>(owner), std::memory_order_release);
    }
    return selected;
}
// Called only when the allocation list is empty.
inline bool harvest(Page* page) noexcept {
    if (!page->xthreadFree.load(std::memory_order_relaxed)) return false;
    if (auto* head = page->xthreadFree.exchange(nullptr, std::memory_order_acquire)) {
        page->free = head;
        return true;
    }
    return false;
}
inline void fill(Page* page) noexcept {
    if (page->free) return;
    if (harvest(page)) return;
    const auto size = classBytes(page->cls);
    const auto n = std::min<std::size_t>(bumpBatch, page->capacity - page->bump);
    const auto end = page->bump + n;
    for (auto i = end; i > page->bump; --i) {
        auto* node = reinterpret_cast<Node*>(page->data() + (i - 1) * size);
        ::new (node) Node{page->free};
        page->free = node;
    }
    page->bump = static_cast<std::uint32_t>(end);
}
inline void collectInbox(Domain& d, unsigned cls) noexcept {
    Page* p = d.inbox[cls].exchange(nullptr, std::memory_order_acquire);
    while (p) {
        Page* next = p->next;
        p->next = d.abandoned[cls];
        d.abandoned[cls] = p;
        p = next;
    }
}
inline bool claimSlices(Segment* s, unsigned span, unsigned& index) noexcept {
    const unsigned first = (unsigned(headerPages) + span - 1) & ~(span - 1);
    for (unsigned i = first; i + span <= pageCount; i += span) {
        const auto word = i / 64;
        const unsigned shift = i % 64;
        const auto mask = ((std::uint64_t{1} << span) - 1) << shift;
        if (!(s->occupied[word] & mask)) {
            s->occupied[word] |= mask;
            if (s->purged[word] & mask) {
                Pages::reuse(reinterpret_cast<unsigned char*>(s) + i * pageBytes, span * pageBytes);
                s->purged[word] &= ~mask;
            }
            s->idleObserved = false;
            index = i;
            return true;
        }
    }
    return false;
}
inline void collectDomain(Domain&, std::uint64_t, std::uint64_t, std::uint64_t, std::size_t, bool = false) noexcept;
inline thread_local unsigned maintenanceTicks = 0;
inline void maintainOccasionally(Domain& d) noexcept {
    if ((++maintenanceTicks & 63u) != 0) return;
    const auto now = nowMs();
    auto next = d.nextMaintenance.load(std::memory_order_relaxed);
    if (now >= next && d.nextMaintenance.compare_exchange_strong(
            next, now + 100, std::memory_order_relaxed)) {
        // Only abandoned pages are eligible. Run outside the domain lock.
        collectDomain(d, now, 15, 1000, 1, true);
    }
}
inline Page* acquirePage(Domain& d, unsigned cls, Heap* owner) {
    maintainOccasionally(d);
    // Newly abandoned pages have not been purged. Taking them from the
    // inbox does not need the segment management lock.
    if (auto* page = takePublished(d, cls, owner)) return page;
    Guard guard(d.lock);
    collectInbox(d, cls);
    Page** link = &d.abandoned[cls];
    while (auto* page = *link) {
        // A remote producer may publish after this check. The page stays
        // available for a later acquisition in that case.
        if (page->free ||
            page->bump < page->capacity || page->xthreadFree.load(std::memory_order_acquire)) {
            *link = page->next;
            page->next = nullptr;
            page->emptyObserved = false;
            if (page->segment->purged[page->index / 64] & (std::uint64_t{1} << (page->index % 64))) {
                Pages::reuse(page->data(), std::size_t(page->span) * pageBytes);
                const auto mask = ((std::uint64_t{1} << page->span) - 1) << (page->index % 64);
                page->segment->purged[page->index / 64] &= ~mask;
            }
            page->owner.store(reinterpret_cast<std::uintptr_t>(owner), std::memory_order_release);
            return page;
        }
        link = &page->next;
    }
    const unsigned span = classBytes(cls) <= 8192 ? 1 : 8;
    unsigned index = 0;
    Segment* s = d.segments;
    while (s && !claimSlices(s, span, index)) s = s->next;
    if (!s) {
        const unsigned shift = hugeConfig.fetch_or(started, std::memory_order_acq_rel) & ~started;
        const auto key = d.key.load(std::memory_order_relaxed);
        const auto node = key ? static_cast<std::uint32_t>((key >> 32) - 1) : 0;
        auto mapping = Pages::mapSegment(segmentBytes, node,
            multi_platforms::supports_numa() ? Policy::Preferred : Policy::Off, shift);
        s = ::new (mapping.aligned) Segment();
        s->mapping = mapping;
        s->domain = &d;
        s->hugeShift = shift;
        s->next = d.segments;
        d.segments = s;
        ++d.segmentCount;
        (void)claimSlices(s, span, index);
    }
    Page* page = &s->pages[index];
    for (unsigned j = 0; j < span; ++j) s->pages[index + j].sliceOffset = j;
    page->cls = static_cast<std::uint8_t>(cls);
    page->span = static_cast<std::uint8_t>(span);
    page->capacity = static_cast<std::uint32_t>((span * pageBytes) / classBytes(cls));
    page->bump = 0;
    page->inFull = false;
    page->emptyObserved = false;
    page->emptySince = 0;
    page->free = nullptr;
    page->xthreadFree.store(nullptr, std::memory_order_relaxed);
    page->owner.store(reinterpret_cast<std::uintptr_t>(owner), std::memory_order_release);
    return page;
}
inline void releaseOwned(Heap* heap) noexcept {
    heap->direct.fill(&emptyPage);
    heap->pagesDirect.fill(&emptyPage);
    heap->cursor.fill(nullptr);
    for (auto* lists : {&heap->owned, &heap->full}) for (auto& first : *lists) {
        Page* p = std::exchange(first, nullptr);
        while (p) {
            Page* next = p->next;
            auto* domain = p->segment->domain;
            p->owner.store(0, std::memory_order_release);
            publish(p, *domain);
            p = next;
        }
    }
}
inline void abandon(Heap* heap) noexcept {
    if (!heap) return;
    if (tlsHeap == heap) tlsHeap = &emptyHeap;
    releaseOwned(heap);
    Pages::destroy(heap);
}

#if defined(_WIN32)
inline DWORD exitKey = FLS_OUT_OF_INDEXES;
inline INIT_ONCE exitOnce = INIT_ONCE_STATIC_INIT;
inline VOID CALLBACK onThreadExit(PVOID p) { abandon(static_cast<Heap*>(p)); }
inline BOOL CALLBACK createExitKey(PINIT_ONCE, PVOID, PVOID*) {
    exitKey = FlsAlloc(onThreadExit);
    return TRUE;
}
inline bool ensureExitKey() noexcept {
    return InitOnceExecuteOnce(&exitOnce, createExitKey, nullptr, nullptr) && exitKey != FLS_OUT_OF_INDEXES;
}
inline bool setExitValue(Heap* h) noexcept { return FlsSetValue(exitKey, h) != 0; }
#else
inline pthread_key_t exitKey;
inline pthread_once_t exitOnce = PTHREAD_ONCE_INIT;
inline int exitError = 0;
inline void onThreadExit(void* p) noexcept { abandon(static_cast<Heap*>(p)); }
inline void createExitKey() noexcept { exitError = pthread_key_create(&exitKey, onThreadExit); }
inline bool ensureExitKey() noexcept { return pthread_once(&exitOnce, createExitKey) == 0 && !exitError; }
inline bool setExitValue(Heap* h) noexcept { return pthread_setspecific(exitKey, h) == 0; }
#endif
inline Heap* getHeap() noexcept {
    if (tlsHeap != &emptyHeap) return tlsHeap;
    if (initializing) return nullptr;
    initializing = true;
    Heap* heap = nullptr;
    try {
        if (ensureExitKey()) {
            heap = Pages::create<Heap>();
            if (!setExitValue(heap)) { Pages::destroy(heap); heap = nullptr; }
        }
    } catch (...) {}
    if (heap) tlsHeap = heap;
    initializing = false;
    return heap;
}
inline void* directAlloc(std::size_t bytes) {
    if (bytes > std::numeric_limits<std::size_t>::max() - directHeaderBytes) return nullptr;
    auto m = Pages::mapAligned(bytes + directHeaderBytes, segmentBytes);
    auto* segment = ::new (m.aligned) Segment();
    segment->mapping = m;
    segment->directSize = bytes;
    segment->pages[directHeaderBytes / pageBytes].owner.store(directOwner, std::memory_order_relaxed);
    return static_cast<unsigned char*>(m.aligned) + directHeaderBytes;
}
inline void setDirect(Heap* heap, unsigned cls, Page* page) noexcept {
    heap->direct[cls] = page;
    if (classBytes(cls) <= 1024) {
        const auto end = classBytes(cls) / 8;
        const auto begin = cls ? classBytes(cls - 1) / 8 + 1 : 1;
        for (auto i = begin; i <= end; ++i) heap->pagesDirect[i] = page;
    }
}
inline void unlinkPage(Page*& first, Page* page) noexcept {
    if (page->prev) page->prev->next = page->next;
    else first = page->next;
    if (page->next) page->next->prev = page->prev;
    page->next = page->prev = nullptr;
}
inline void linkPage(Page*& first, Page* page) noexcept {
    page->prev = nullptr;
    page->next = first;
    if (first) first->prev = page;
    first = page;
}
BH_BMALLOC_NOINLINE inline void relinkFull(Heap* heap, Page* page) noexcept {
    const unsigned cls = page->cls;
    if (heap->cursor[cls] == page) heap->cursor[cls] = nullptr;
    unlinkPage(heap->full[cls], page);
    page->inFull = false;
    linkPage(heap->owned[cls], page);
}
inline void markFull(Heap* heap, Page* page) noexcept {
    const unsigned cls = page->cls;
    // A subsequent page acquisition may fail. Never leave the direct entry
    // pointing at a page that has already moved to the full list.
    if (heap->direct[cls] == page) setDirect(heap, cls, &emptyPage);
    unlinkPage(heap->owned[cls], page);
    page->inFull = true;
    linkPage(heap->full[cls], page);
}
// Small pages tend to alternate between full and non-full frequently.
// Keeping them on the owned list avoids repeated unlink/relink operations.
inline Page* slowPageUnsplit(Heap* heap, unsigned cls) {
    Page* page = heap->direct[cls];
    if (page != &emptyPage) {
        fill(page);
        if (page->free) return page;
    }
    Page* p = heap->cursor[cls] ? heap->cursor[cls] : heap->owned[cls];
    for (unsigned n = 0; p && n < 8; ++n) {
        Page* next = p->next ? p->next : heap->owned[cls];
        heap->cursor[cls] = next;
        if (p != page) {
            fill(p);
            if (p->free) { setDirect(heap, cls, p); return p; }
        }
        p = next;
    }
    page = acquirePage(domainFor(currentDomainKey()), cls, heap);
    page->inFull = false;
    linkPage(heap->owned[cls], page);
    setDirect(heap, cls, page);
    fill(page);
    return page->free ? page : nullptr;
}
inline Page* slowPage(Heap* heap, unsigned cls) {
    if (classBytes(cls) <= 1024) return slowPageUnsplit(heap, cls);
    Page* page = heap->direct[cls];
    if (page != &emptyPage) {
        fill(page);
        if (page->free) return page;
        markFull(heap, page);
    }
    for (unsigned n = 0; heap->owned[cls] && n < 8; ++n) {
        page = heap->owned[cls];
        fill(page);
        if (page->free) { setDirect(heap, cls, page); return page; }
        markFull(heap, page);
    }
    // Remote frees cannot modify owner lists. Probe a bounded number of
    // full pages, rotating the cursor across successive slow-path visits.
    Page* p = heap->cursor[cls] ? heap->cursor[cls] : heap->full[cls];
    for (unsigned n = 0; p && n < 8; ++n) {
        Page* next = p->next ? p->next : heap->full[cls];
        heap->cursor[cls] = next;
        if (p->xthreadFree.load(std::memory_order_relaxed)) fill(p);
        if (p->free) { relinkFull(heap, p); setDirect(heap, cls, p); return p; }
        p = next;
    }
    auto& domain = domainFor(currentDomainKey());
    page = acquirePage(domain, cls, heap);
    page->inFull = false;
    linkPage(heap->owned[cls], page);
    setDirect(heap, cls, page);
    fill(page);
    return page->free ? page : nullptr;
}

inline void* regularAllocSlow(std::size_t bytes) {
    auto* heap = getHeap();
    if (!heap) return directAlloc(bytes); // recursive bootstrap or TLS setup failure
    const unsigned cls = classFor(bytes);
    Page* page = heap->direct[cls];
    if (page == &emptyPage || !page->free) page = slowPage(heap, cls);
    if (!page) return nullptr;
    Node* p = page->free;
    page->free = p->next;
    return p;
}

BH_BMALLOC_NOINLINE inline void* allocateSlow(std::size_t bytes) noexcept {
    if (!bytes) return nullptr;
    try {
        return bytes <= maxRegular ? regularAllocSlow(bytes) : directAlloc(bytes);
    } catch (...) { return nullptr; }
}

BH_BMALLOC_NOINLINE inline void freeDirect(Page* page) noexcept {
    auto* segment = page->segment;
    const auto mapping = segment->mapping;
    segment->~Segment();
    Pages::unmap(mapping);
}

BH_BMALLOC_NOINLINE inline void freeRemote(Page* page, Node* node) noexcept {
    auto* head = page->xthreadFree.load(std::memory_order_relaxed);
    do { node->next = head; }
    while (!page->xthreadFree.compare_exchange_weak(head, node, std::memory_order_release,
                                                   std::memory_order_relaxed));
    // The owner may immediately harvest and retire the page after publication.
}

inline void collectDomain(Domain& d, std::uint64_t now, std::uint64_t purgeDelay,
                          std::uint64_t unmapDelay, std::size_t keep, bool incremental) noexcept {
    Page* purge = nullptr;
    Segment* retired = nullptr;
    d.lock.lock();
    const unsigned first = incremental ? d.maintenanceClass : 0;
    const unsigned classes = incremental ? std::min(4u, classCount) : classCount;
    if (incremental) d.maintenanceClass = (first + classes) % classCount;
    for (unsigned step = 0; step < classes; ++step) {
        const unsigned cls = (first + step) % classCount;
        collectInbox(d, cls);
        Page** link = &d.abandoned[cls];
        unsigned examined = 0;
        while (Page* p = *link) {
            if (incremental && examined++ >= 1) break;
            std::size_t freeCount = 0;
            for (Node* n = p->free; n; n = n->next) ++freeCount;
            Node* remote = p->xthreadFree.exchange(nullptr, std::memory_order_acquire);
            while (remote) {
                Node* next = remote->next;
                remote->next = p->free;
                p->free = remote;
                ++freeCount;
                remote = next;
            }
            if (freeCount != p->bump) { link = &p->next; continue; }
            if (!p->emptyObserved) { p->emptyObserved = true; p->emptySince = now; }
            const auto age = now >= p->emptySince ? now - p->emptySince : 0;
            auto* seg = p->segment;
            const auto index = unsigned(p->index), span = unsigned(p->span);
            const auto mask = ((std::uint64_t{1} << span) - 1) << (index % 64);
            if (age >= unmapDelay) {
                *link = p->next;
                seg->occupied[index / 64] &= ~mask;
                for (unsigned j = 0; j < span; ++j) seg->pages[index + j].sliceOffset = 0;
                p->next = nullptr;
                continue;
            }
            if (age >= purgeDelay && !seg->hugeShift && !(seg->purged[index / 64] & mask)) {
                // Keep the slice occupied while the syscall runs. Removing
                // the page from the abandoned list prevents its adoption.
                *link = p->next;
                p->next = purge;
                purge = p;
                continue;
            }
            link = &p->next;
        }
    }
    Segment** link = &d.segments;
    unsigned scanned = 0;
    while (Segment* seg = *link) {
        if (incremental && scanned++ >= 4) break;
        bool empty = seg->occupied[0] == ((std::uint64_t{1} << headerPages) - 1);
        for (std::size_t i = 1; i < seg->occupied.size(); ++i) empty &= seg->occupied[i] == 0;
        if (!empty) { seg->idleObserved = false; link = &seg->next; continue; }
        if (!seg->idleObserved) { seg->idleObserved = true; seg->idleSince = now; }
        const auto age = now >= seg->idleSince ? now - seg->idleSince : 0;
        if (d.segmentCount <= keep || age < unmapDelay) { link = &seg->next; continue; }
        *link = seg->next;
        --d.segmentCount;
        seg->next = retired;
        retired = seg;
    }
    d.lock.unlock();
    while (purge) {
        Page* p = purge;
        purge = p->next;
        const bool ok = Pages::purge(p->data(), std::size_t(p->span) * pageBytes);
        d.lock.lock();
        if (ok) {
            const auto mask = ((std::uint64_t{1} << p->span) - 1) << (p->index % 64);
            p->segment->purged[p->index / 64] |= mask;
            p->free = nullptr;
            p->bump = 0;
        }
        p->next = d.abandoned[p->cls];
        d.abandoned[p->cls] = p;
        d.lock.unlock();
    }
    while (retired) {
        Segment* seg = retired;
        retired = seg->next;
        const auto mapping = seg->mapping;
        seg->~Segment();
        Pages::unmap(mapping);
    }
}

} // namespace detail

// Call at startup to register the exit callback ahead of the first allocation.
inline bool initialize() noexcept {
    if (detail::initializing) return false;
    detail::initializing = true;
    const bool ok = detail::ensureExitKey();
    detail::initializing = false;
    return ok;
}
// Configure before the first regular segment is mapped. A requested HugeTLB
// mapping is strict and allocation fails if the OS cannot supply it.
inline bool configureHugePages(unsigned shift) noexcept {
    if (shift != 0 && shift != 21 && shift != 30) return false;
    auto old = detail::hugeConfig.load(std::memory_order_acquire);
    do {
        if (old & detail::started) return false;
    } while (!detail::hugeConfig.compare_exchange_weak(old, shift, std::memory_order_acq_rel));
    return true;
}
// Populate at startup with the same L3 indices used by PoolThreadContext.
inline bool configureCpuDomain(unsigned cpu, std::uint32_t numa, std::uint32_t l3) noexcept {
    if (cpu >= detail::cpuCount || l3 == UINT32_MAX || numa == UINT32_MAX) return false;
    detail::cpuDomains[cpu].store(detail::domainKey(numa, l3), std::memory_order_release);
    return true;
}
inline bool hasRseqCpu() noexcept { return detail::rseqCpu() >= 0; }
BH_BMALLOC_INLINE void* malloc(std::size_t bytes) noexcept {
    if (bytes <= 1024) [[likely]] {
        auto* page = detail::tlsHeap->pagesDirect[(bytes + 7) >> 3];
        if (auto* p = page->free) [[likely]] {
            page->free = p->next;
            return p;
        }
    } else if (bytes <= detail::maxRegular) {
        auto* page = detail::tlsHeap->direct[detail::classFor(bytes)];
        if (auto* p = page->free) {
            page->free = p->next;
            return p;
        }
    }
    return detail::allocateSlow(bytes);
}
BH_BMALLOC_INLINE void free(void* p) noexcept {
    if (!p) return;
    detail::Segment* segment;
    auto* page = detail::pageFor(p, segment);
    auto* heap = detail::tlsHeap;
    const auto owner = page->owner.load(std::memory_order_relaxed);
    if (owner == reinterpret_cast<std::uintptr_t>(heap)) [[likely]] {
        auto* node = ::new (p) detail::Node;
        auto* previous = page->free;
        node->next = previous;
        page->free = node;
        if (!previous && page->inFull) [[unlikely]] detail::relinkFull(heap, page);
        return;
    }
    if (owner == detail::directOwner) {
        detail::freeDirect(page);
        return;
    }
    detail::freeRemote(page, ::new (p) detail::Node);
}
inline std::size_t usable_size(const void* p) noexcept {
    if (!p) return 0;
    detail::Segment* segment;
    auto* page = detail::pageFor(p, segment);
    if (page->owner.load(std::memory_order_relaxed) == detail::directOwner) return segment->directSize;
    return detail::classBytes(page->cls);
}
inline void* calloc(std::size_t count, std::size_t size) noexcept {
    if (!count || !size || count > std::numeric_limits<std::size_t>::max() / size) return nullptr;
    const auto bytes = count * size;
    void* p = bmalloc::malloc(bytes);
    if (p) std::memset(p, 0, bytes);
    return p;
}
inline void* realloc(void* p, std::size_t size) noexcept {
    if (!p) return bmalloc::malloc(size);
    if (!size) { bmalloc::free(p); return nullptr; }
    const auto old = usable_size(p);
    if (size <= old && size > old / 2 &&
        reinterpret_cast<std::uintptr_t>(p) % alignof(std::max_align_t) == 0) return p;
    void* replacement = bmalloc::malloc(size);
    if (!replacement) return nullptr;
    std::memcpy(replacement, p, std::min(old, size));
    bmalloc::free(p);
    return replacement;
}
// Only abandoned pages are reclaimed. Current-thread pages are first handed
// back to their domains. Other threads' pages remain owned and untouched.
inline void collect(std::uint64_t purgeDelayMs = 1000, std::uint64_t unmapDelayMs = 10000,
                    std::size_t keepSegmentsPerDomain = 1) noexcept {
    if (auto* heap = detail::tlsHeap; heap != &detail::emptyHeap) detail::releaseOwned(heap);
    const auto now = detail::nowMs();
    for (auto& d : detail::domains)
        if (d.key.load(std::memory_order_acquire))
            detail::collectDomain(d, now, purgeDelayMs, unmapDelayMs, keepSegmentsPerDomain);
}

} // namespace bmalloc

#undef BH_BMALLOC_TLS
#undef BH_BMALLOC_GLIBC_RSEQ
#undef BH_BMALLOC_INLINE
#undef BH_BMALLOC_NOINLINE

