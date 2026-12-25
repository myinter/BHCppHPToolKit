# BHCppHPToolKit

面向 C++20 服务、缓存和任务队列的纯头文件工具库。适合频繁创建短生命周期对象、反复申请网络缓冲区的场景。

A header-only C++20 toolkit for servers, caches and task queues that frequently allocate short-lived objects or network buffers.

- **复用内存。** 分段对象池按类型复用槽位，分块内存池按容量复用缓冲区。临时数据可使用线程本地池。

  **Reuse memory.** Segmented pools reuse slots by type. Block pools reuse buffers by capacity. Thread-local pools handle temporary data.
- **明确所有权。** 池化工厂支持独占、共享和弱引用，普通类型无需继承基类。

  **Express ownership.** Pool-backed factories support unique, shared and weak ownership without requiring a base class.
- **组织并发任务。** 使用线程池提交任务，配合智能锁和池化容器管理共享数据。

  **Schedule work.** Submit jobs to a worker pool and use lock guards to protect shared pooled containers.

[CMake 接入](#cmake) · [对象池](GUIDE.md#objects) · [内存块](GUIDE.md#blocks) · [池化指针](GUIDE.md#pointers) · [线程池](GUIDE.md#workers) · [完整示例](examples/find_package/pools.cpp) · [MIT 许可](LICENSE)

[CMake integration](#cmake) · [Object pools](GUIDE.md#objects) · [Blocks](GUIDE.md#blocks) · [Pointers](GUIDE.md#pointers) · [Workers](GUIDE.md#workers) · [Full example](examples/find_package/pools.cpp) · [MIT license](LICENSE)

## 最小示例

**Minimal example**

保存为 `main.cpp`。程序输出 `upload: 1500 bytes`。后续示例可以依次插入 `main()` 末尾。完整程序见[池化示例](examples/find_package/pools.cpp)。

Save this as `main.cpp`. It prints `upload: 1500 bytes`. Insert the following snippets in order at the end of `main()`. See the [pool example](examples/find_package/pools.cpp) for a complete application.

```cpp
#include <BHCppHPToolKit.hpp>
#include <cstdint>
#include <future>
#include <iostream>
#include <string>

int main() {
    auto buffer = BlockMemPool::global().allocate(1500, true);
    auto task = make_segmented_unique<std::string>("upload");
    auto size = make_segmented_shared<std::size_t>(buffer.byte_size());
    std::cout << *task << ": " << *size << " bytes\n";
}
```

## 分块内存池与大页

**Block allocation and huge pages**

`allocate` 接受字节数，`allocateAs<T>` 接受可平凡复制类型的元素个数。第二个参数为 `true` 时清零。池按 2 的幂分桶，1500 字节默认使用 2048 字节槽位。发送数据时使用 `byte_size()`。

`allocate` takes bytes. `allocateAs<T>` takes an element count for a trivially copyable type. Pass `true` to zero the memory. The pool uses power-of-two size classes, so 1500 bytes fit a 2048-byte slot by default. Send only `byte_size()` bytes.

```cpp
BlockMemPool pool(64, 4096, 1, true);
auto ids = pool.allocateAs<std::uint32_t>(16, true);
ids[0] = 42;
auto scratch = BlockMemPool::threadLocal().allocate(256);
auto moved = std::move(scratch);
```

构造参数依次是最小块大小、预分配容量上限、每段页数、是否同步。先释放块再销毁池，`data()` 返回的指针不得手动释放。跨线程移交用 `global()`，`threadLocal()` 的块只能留在当前线程。

Constructor arguments set the minimum block size, maximum preallocated size, pages per segment and synchronization. Destroy blocks before their pool. Never free `data()` manually. Use `global()` for handoff between threads and keep `threadLocal()` blocks on their owning thread.

可选大页需要在首次分配前调用一次 `BlockMemPool::enableHugePages(BlockMemPool::HugePageSize::MiB2)`。没有 HugeTLB 后端时返回 `false`。不要将这一步放在上面示例的分配之后。

For optional huge pages, call `BlockMemPool::enableHugePages(BlockMemPool::HugePageSize::MiB2)` once before the first allocation. It returns `false` on builds without HugeTLB support.

### BlockMemPool 设计与进阶用法

**BlockMemPool architecture and advanced usage**

- **尺寸分桶与紧凑句柄**：通过 `bit_width(bytes - 1)` 将请求映射到 2 的幂尺寸桶（默认 64B 起，页粒度扩容）。返回的 `Block<T>` 句柄仅占 16 字节（`Segment*` + `slotIndex` + `byteSize`），内置引用计数并支持对齐检查的类型视图 `as<U>()`。
- **动态分片与无锁热路径**：同步池按 `(sizeClass, shard)` 拆分 `alignas(64)` 的独立 `Bucket`，支持按线程数在运行期无锁动态调整分片数（上限 `kMaxShards = 128`，自动向上取整为 2 的幂）。热路径直接原子读取 `_bucketPtrs` 指针表，完全绕过全局目录锁；桶内分配仅持 `RWSmartLock` 读锁并通过 64 位原子位图 `CAS` 并发抢槽；常规释放完全无锁（原子 `fetch_and` + `fetch_sub`）。
- **NUMA 本地物理内存亲和**：内置零外部依赖的 NUMA 原语（Linux 通过 `SYS_getcpu` + `mmap` + `SYS_mbind`，Windows 通过 `VirtualAllocExNuma`，不依赖 `libnuma`）。在**多 NUMA 节点服务器上默认自动开启 `NumaPolicy::Preferred`**，按 NUMA 节点隔离分片槽位并从当前核心所属节点的本地物理内存（或按节点隔离的 `HugePageArena`）分配新段；单 NUMA / macOS 等 UMA 平台自动为 `Off`，零额外开销。可通过 `setNumaPolicy(Off / Preferred / Bind)` 或 `configureGlobalNumaPolicy()` 显式覆盖。
- **线程本地池**：`BlockMemPool::threadLocal()` 仅使用单分片、非原子引用计数和侵入式空闲链表，零锁零原子操作。
- **两层内存回收**：共用 `PoolReclaimPolicy`——释放路径段归零且空段数超过 `maxIdleSegments`（默认 32）时自动回收最老空段；同时支持外部周期调用 `reclaim(nowMs, policy)`，按 `idleCooldownMs`（默认 30s）、`keepIdleSegments`（默认 1）与单次限流 `maxReclaimPerCall`（默认 4）平滑释放空闲段（启用 HugeTLB 时释放的切片归还给进程内 `HugePageArena` 复用）。
- **Size classes and compact handles**: Requests map to power-of-two buckets via `bit_width(bytes - 1)` (starting at 64B by default, growing by OS pages). Each `Block<T>` handle is 24 bytes (`Segment*`, cached data pointer, `slotIndex`, `byteSize`) with reference counting and alignment-checked `as<U>()` views.
- **Dynamic sharding and lock-free hot paths**: Synchronized pools split each size class into 64B-aligned `Bucket` shards whose count can be adjusted lock-free at runtime up to `kMaxShards = 128` (rounded up to a power of two). Hot allocations bypass the global catalog lock via atomic `_bucketPtrs`, acquire only a shared `RWSmartLock` read lock per bucket, and claim slots lock-free with 64-bit atomic bitmap CAS; ordinary releases are completely lock-free.
- **NUMA-local physical memory affinity**: Uses zero-dependency OS primitives (Linux `SYS_getcpu` + `mmap` + `SYS_mbind`, Windows `VirtualAllocExNuma`; no `libnuma` required). Automatically enables `NumaPolicy::Preferred` on multi-NUMA servers—partitioning shards per NUMA node and backing segments from the local node's physical RAM (or per-node `HugePageArena`)—while staying `Off` with zero overhead on single-node/UMA hosts. Override via `setNumaPolicy(Off / Preferred / Bind)` or `configureGlobalNumaPolicy()`.
- **Thread-local pool**: `BlockMemPool::threadLocal()` uses a single shard, non-atomic reference counts, and an intrusive freelist with zero locks or atomics.
- **Two-tier reclamation**: Shares `PoolReclaimPolicy`—the release path auto-reclaims the oldest empty segment once idle segments exceed `maxIdleSegments` (default 32), while periodic `reclaim(nowMs, policy)` smoothly trims segments older than `idleCooldownMs` (default 30s) down to `keepIdleSegments` (default 1), capped by `maxReclaimPerCall` (default 4). With HugeTLB enabled, reclaimed extents return to the process-wide `HugePageArena` for reuse.

```cpp
// 按并发线程数动态调整全局池分片数（自动向上取整到 2 的幂，上限 128）
BlockMemPool::configureGlobalShards(16);

// 显式构造池并指定初始分片数，运行期可并发安全地调整
BlockMemPool customPool(64, 4096, 1, true, /*shardCount=*/8);
customPool.setShardCount(BlockMemPool::recommendedShardCount(24)); // -> 32

// 配置回收策略、查询统计并主动周期回收
PoolReclaimPolicy policy;
policy.keepIdleSegments = 1;
policy.maxIdleSegments = 16;
policy.idleCooldownMs = 30'000;
policy.maxReclaimPerCall = 4;
policy.autoReclaimOnRelease = true;
BlockMemPool::global().setReclaimPolicy(policy);

auto reclaimed = BlockMemPool::global().reclaim();
auto stats = BlockMemPool::global().stats();
(void)reclaimed;
(void)stats;
```

## 对象池与手动回收

**Object pools and manual recycling**

同一类型的单例池使用 `create/recycle`，并发访问时统一使用 `atomic_create/atomic_recycle`。显式创建的池必须由同一个实例回收。两种方式都不能对返回值调用 `delete`。

Use `create/recycle` on a single thread or consistently use `atomic_create/atomic_recycle` for concurrent access to the per-type pool. Return explicit allocations to the same pool instance. Never call `delete` on either kind of pointer.

```cpp
struct Job : PooledObject<Job> {
    std::string text;
    explicit Job(std::string s) : text(std::move(s)) {}
    void reset() override { text.clear(); }
};

auto* job = Job::atomic_create("parse");
job->text += " JSON";
job->atomic_recycle();
SegmentedObjectPool<Job> local;
Job* another = local.allocate("flush");
local.deallocate(another);
```

`recycle` 先调用 `reset()` 再析构，显式池的 `deallocate` 直接析构。归还后不要再访问对象。需要自动回收时优先使用下面的指针工厂。

`recycle` calls `reset()` before destruction. Explicit `deallocate` invokes the destructor directly. Stop using a pointer after recycling it. Use the factories below for automatic cleanup.

### 按类型配置大页与作用域（Global / ThreadLocal）

**Per-type huge pages and pool scope (Global / ThreadLocal)**

`SegmentedObjectPool<T>` 支持按对象类型单独配置是否使用 Linux `MAP_HUGETLB` 大页（`SegmentedObjectPoolHugePageSize::MiB2` / `GiB1`），以及默认使用进程级共享池（`Global`）还是线程本地无锁池（`ThreadLocal`）。与 `BlockMemPool` 全局一次性选择单一规格不同，`SegmentedObjectPool<T>` 允许不同类型在同一进程中分别选择 `2 MiB`、`1 GiB` 或关闭大页：

- **共享 Arena 子分配**：`MiB2` 与 `GiB1` 各自维护一个进程级懒初始化的 `HugePageArena`。多个开启同一规格的类型共享底层大页映射，按系统普通页对齐切分为 `HugePageExtent` 给各个 `Segment`，避免每个类型各占整张大页造成浪费；`Segment` 被 `reclaim()` / `clear()` 回收时，切片归还给 `HugePageArena` 并与相邻空闲区间合并复用（底层大页映射保留到进程退出）。
- **平台兼容与回退**：可用 `SegmentedObjectPool<T>::supportsHugePages()` 提前检查。非 Linux 或无 `MAP_HUGETLB` 支持的构建上会自动回退到常规对齐堆分配，且 `configure()` / `enableHugePages()` / `setHugePages()` 返回 `false`；若类型 `alignof(T) > osPageSize()`，段分配也会自动回退到普通对齐堆内存。Linux 开启大页前需在系统中预留对应规格的 hugepages，否则底层 `mmap(MAP_HUGETLB)` 会抛出 `std::system_error`；传入非法大页枚举值会抛出 `std::invalid_argument`。
- **生效时机**：运行期调用 `enableHugePages()` / `configure()` 会立即更新已构造的 `SegmentedObjectPool<T>::instance()`（已有旧段保留原存储，后续新段从新大页 Arena 分配）；`thread_local_instance()` 在首次构造时读取当前配置。线程本地池分配的对象必须在创建它的线程上且线程退出前销毁或回收。

`SegmentedObjectPool<T>` supports per-type Linux `MAP_HUGETLB` huge-page configuration (`SegmentedObjectPoolHugePageSize::MiB2` / `GiB1`) and default pool scope (`Global` vs. lock-free `ThreadLocal`). Unlike `BlockMemPool`'s single process-wide huge-page mode, different object types can independently choose `2 MiB`, `1 GiB`, or regular pages in the same process:

- **Shared arena suballocation**: `MiB2` and `GiB1` each maintain a lazily initialized process-wide `HugePageArena`. Types sharing the same huge-page size suballocate base-page-aligned `HugePageExtent` slices from the same mappings instead of reserving a full huge page per type. Reclaimed segments merge their extents back into the arena for reuse (underlying huge-page mappings stay mapped until process exit).
- **Platform fallback and constraints**: Check `SegmentedObjectPool<T>::supportsHugePages()` beforehand. Builds without `MAP_HUGETLB` safely fall back to aligned heap allocation and return `false` from `configure()` / `enableHugePages()` / `setHugePages()`. Types with `alignof(T) > osPageSize()` also fall back to regular aligned storage. On Linux, reserve sufficient hugepages in the OS beforehand or `mmap(MAP_HUGETLB)` will throw `std::system_error`; invalid enum values throw `std::invalid_argument`.
- **When changes take effect**: Runtime `enableHugePages()` / `configure()` updates an already-constructed `SegmentedObjectPool<T>::instance()` immediately (existing segments keep their storage; newly grown segments use the new arena). `thread_local_instance()` reads the active configuration on first construction. Objects from a `ThreadLocal` pool must be destroyed or recycled on the owning thread before thread exit.

```cpp
// 方式 1：编译期特化 SegmentedObjectPoolTraits<T>（指定 2 MiB 大页 + 线程本地池）
struct RequestScratch : PooledObject<RequestScratch> {
    int id = 0;
    explicit RequestScratch(int v) : id(v) {}
};

template <>
struct SegmentedObjectPoolTraits<RequestScratch> {
    static constexpr bool use_huge_pages = true;
    static constexpr SegmentedObjectPoolHugePageSize huge_page_size =
        SegmentedObjectPoolHugePageSize::MiB2; // 可选 MiB2 或 GiB1
    static constexpr SegmentedObjectPoolScope default_scope =
        SegmentedObjectPoolScope::ThreadLocal;
    static constexpr std::size_t min_pages_per_segment = 4;
    static constexpr double growth_factor = 1.0;
};

// 按默认作用域（ThreadLocal）分配，recycle 自动归还至原所属池
auto* scratch = RequestScratch::create(1);
scratch->recycle();

// 方式 2：运行期按类型快捷开启指定规格大页（支持 MiB2 / GiB1）
if (SegmentedObjectPool<Job>::supportsHugePages()) {
    bool ok2m = SegmentedObjectPool<Job>::enableHugePages(
        SegmentedObjectPoolHugePageSize::MiB2); // 为 Job 开启 2 MiB 大页
    (void)ok2m;
}

// 方式 3：运行期按类型完整配置（例如为大对象/高频类型切换为 1 GiB 大页 + Global 作用域）
SegmentedObjectPool<Job>::configure({
    .useHugePages = true,
    .hugePageSize = SegmentedObjectPoolHugePageSize::GiB1,
    .scope = SegmentedObjectPoolScope::Global,
});

// 方式 4：针对显式构造的单个池实例单独开关与查询状态
SegmentedObjectPool<Job> customJobPool;
customJobPool.setHugePages(true, SegmentedObjectPoolHugePageSize::MiB2);
bool enabled = customJobPool.usingHugePages();
auto size = customJobPool.hugePageSize();
customJobPool.setHugePages(false); // 关闭后新段切回常规堆分配
(void)enabled;
(void)size;

// 显式指定作用域获取池或创建对象
auto& globalPool = SegmentedObjectPool<Job>::instance();
auto& localPool  = SegmentedObjectPool<Job>::thread_local_instance();
auto* localJob   = Job::create_local("fast-path");
localJob->recycle();

// 线程本地池化智能指针（同线程内零锁使用）
auto localUnique = make_segmented_unique_local<std::string>("tmp");
auto localShared = make_segmented_shared_local<std::string>("shared-tmp");
```

### SegmentedObjectPool 设计、弹性懒分片与主动回收

**SegmentedObjectPool architecture, lazy sharding and reclamation**

- **三层内存架构**：

  - **L1 分段连续存储**：按页对齐分配 `Segment`（支持 `growth` 倍率扩容与 HugeTLB 大页），段内使用侵入式空闲链表复用槽位，保证对象地址局部性。
  - **L2 竞争驱动懒加载分片**：构造时 `activeShardCount() == 0`，不预创建任何分片；`shardCount()` 作为上限（默认 8，最高 `kMaxShards = 64`）。申请时先对线程粘性分片执行 TTAS `try_lock`，无竞争时所有线程紧凑复用最少分片；仅当冲突探测后所有活跃分片均被占用且未达上限时，才按需懒加载新 `Shard`。跨线程归还时通过每分片无锁 `segmentCount` 跳过空分片。
  - **L3 全局单例 TLS 批量缓存**：`instance()` 自动开启每线程 32 槽位本地栈（满 32 批量归还 8 个，空时批量补充 8 个），热路径零锁。
- **本体瘦身与缓存行隔离**：`SegmentedObjectPool<T>` 压缩至 `<= 128` 字节（2 条 64B 缓存行），前 64B 集中放置单线程热字段与多线程 `shardCtrl_` 入口指针，后 64B 放冷路径策略与统计字段；`Shard` 热字段紧凑排布于前 64B；`thread_local_instance()` 不分配 `ShardControl`，零分片元数据开销。
- **全局与按类型分片定制**：支持通过 `configureSegmentedObjectPoolGlobalShards(threads)` 一次性按线程数调整所有未覆盖类型的全局分片上限，也支持通过编译期 `SegmentedObjectPoolTraits<T>::shard_count`（向后兼容未定义该字段的特化）或运行期 `setDefaultShardCount(n)` / `configure({ .shardCount = n })` 为特定类型 `T` 单独定制上限（传 `0` 恢复跟随全局默认）。
- **NUMA 亲和懒分片**：在**多 NUMA 节点服务器上默认自动开启 `NumaPolicy::Preferred`**。每个懒加载的 `Shard` 绑定创建核心的 `numaNode`，分配时仅匹配本节点空闲分片并在本节点本地物理内存（普通页或本节点 `HugePageArena`）上扩容，跨节点释放仍准确归还给原分片。支持全局 `configureSegmentedObjectPoolGlobalNumaPolicy()`、按类型 `setDefaultNumaPolicy()` / `SegmentedObjectPoolTraits<T>::numa_policy` 及实例 `setNumaPolicy()` 单独控制。
- **两层主动回收**：与 `BlockMemPool` 共用 `PoolReclaimPolicy`。释放路径超 `maxIdleSegments` 时自动摘除最老空段；主动回收提供 `reclaim()` / `atomic_reclaim()`（按冷却与限流平滑回收）及 `reclaimIdle()` / `atomic_reclaimIdle()`（立即回收全部空段），并可通过 `stats()` / `atomic_stats()` 观测存活对象、段数和已回收字节数。
- **Three-tier architecture**:

  - **L1 contiguous segments**: Page-aligned `Segment` allocations (supporting geometric `growth` and HugeTLB) with per-segment intrusive freelists for cache locality.
  - **L2 contention-driven lazy sharding**: Starts with `activeShardCount() == 0` and uses `shardCount()` as the ceiling (default 8, max `kMaxShards = 64`). Allocations first `try_lock` the thread's sticky shard; uncontended traffic stays compact on minimal shards, and a new `Shard` is materialized only when all active shards are busy below the ceiling. Cross-thread returns skip empty shards lock-free via atomic `segmentCount`.
  - **L3 per-thread TLS batch cache**: `instance()` enables a 32-slot thread-local stack (refilling/flushing in batches of 8) for lock-free hot paths.
- **Compact layout and cache-line separation**: `SegmentedObjectPool<T>` fits within `<= 128` bytes (two 64B cache lines), packing single-thread hot fields and the `shardCtrl_` pointer into line 0 and cold config/stats into line 1. `Shard` hot fields fit in its first 64B line, and `thread_local_instance()` allocates no `ShardControl`.
- **Global and per-type shard limits**: Call `configureSegmentedObjectPoolGlobalShards(threads)` once to scale the ceiling for all global singletons, or override individual types via `SegmentedObjectPoolTraits<T>::shard_count` (optional, backward-compatible) or runtime `setDefaultShardCount(n)` / `configure({ .shardCount = n })` (`0` restores following the global default).
- **NUMA-aware lazy sharding**: Automatically enables `NumaPolicy::Preferred` on multi-NUMA servers. Each lazily materialized `Shard` binds to the creating core's `numaNode`, allocations match only local-node shards and back segments from local physical memory (regular pages or per-node `HugePageArena`), and cross-node frees still return to the originating shard. Override globally via `configureSegmentedObjectPoolGlobalNumaPolicy()`, per type via `setDefaultNumaPolicy()` / `SegmentedObjectPoolTraits<T>::numa_policy`, or per instance via `setNumaPolicy()`.
- **Two-tier reclamation**: Shares `PoolReclaimPolicy` with `BlockMemPool`—auto-reclaims on release above `maxIdleSegments`, and supports periodic `reclaim()` / `atomic_reclaim()`, immediate `reclaimIdle()` / `atomic_reclaimIdle()`, and `stats()` / `atomic_stats()`.

```cpp
// 1. 服务启动时按总线程数统一配置所有类型全局对象池的分片上限
configureSegmentedObjectPoolGlobalShards(16); // 自动向上取整到 2 的幂（上限 64）

// 2. 为高频/低频类型单独定制分片上限（运行期覆盖，不受全局调整影响）
SegmentedObjectPool<Job>::setDefaultShardCount(32); // 仅 Job 类型上限 32
SegmentedObjectPool<Job>::setDefaultShardCount(0);  // 恢复跟随全局默认

// 3. 编译期按类型特化分片上限
struct HotPacket {
    std::uint64_t seq = 0;
    void mark_in_use() noexcept {}
};
template <>
struct SegmentedObjectPoolTraits<HotPacket> {
    static constexpr bool use_huge_pages = false;
    static constexpr SegmentedObjectPoolHugePageSize huge_page_size =
        SegmentedObjectPoolHugePageSize::MiB2;
    static constexpr SegmentedObjectPoolScope default_scope =
        SegmentedObjectPoolScope::Global;
    static constexpr std::size_t min_pages_per_segment = 1;
    static constexpr double growth_factor = 1.0;
    static constexpr std::size_t shard_count = 32; // 单独定制上限
};

// 4. 观测分片状态与主动周期回收
auto& jobPool = SegmentedObjectPool<Job>::instance();
std::size_t ceiling = jobPool.shardCount();       // 当前分片上限
std::size_t active  = jobPool.activeShardCount(); // 实际已懒加载的分片数

PoolReclaimPolicy objPolicy;
objPolicy.keepIdleSegments = 1;
objPolicy.maxIdleSegments = 32;
objPolicy.idleCooldownMs = 30'000;
objPolicy.maxReclaimPerCall = 4;
jobPool.setReclaimPolicy(objPolicy);

auto objReclaimed = jobPool.atomic_reclaim();     // 周期平滑回收
auto objStats     = jobPool.atomic_stats();
(void)ceiling;
(void)active;
(void)objReclaimed;
(void)objStats;
```

## 池化智能指针：独占、共享与弱引用

**Pooled smart pointers: unique, shared and weak ownership**

池化智能指针把槽位归还交给指针生命周期管理，不需要手动 `delete` 或 `recycle`。对象从按类型管理的 `SegmentedObjectPool<T>` 取得槽位，最后一个所有者释放后对象销毁并可被后续分配复用。根据所有权需求选择：

- `make_segmented_unique<T>`：独占所有权，返回带池化删除器的 `SegmentedUniquePtr<T>`，只能移动。
- `make_segmented_shared<T>`：标准 `std::shared_ptr<T>`，支持 `std::weak_ptr<T>`；对象与控制块一起池化分配。
- `RefCountedPooledObject<T>` 配合 `PooledSharedPtr<T>`：侵入式引用计数，计数保存在对象内部，不提供弱引用。

Pooled smart pointers return slots to the per-type `SegmentedObjectPool<T>` through ownership lifetime instead of manual `delete` or `recycle`. The object is destroyed and its slot becomes reusable when the last owner releases it. Choose based on ownership needs:

- `make_segmented_unique<T>`: unique ownership; returns a move-only `SegmentedUniquePtr<T>` with a pooled deleter.
- `make_segmented_shared<T>`: standard `std::shared_ptr<T>` with `std::weak_ptr<T>` support; object and control block are allocated together from the pool.
- `RefCountedPooledObject<T>` with `PooledSharedPtr<T>`: intrusive reference counting stored inside the object; no weak pointers.

### 独占指针与标准共享指针

**Unique pointers and standard shared pointers**

`make_segmented_unique` 返回带池化删除器的独占指针，移动即可移交所有权，适合函数返回值、容器和明确单一所有者的场景；最后一个所有者析构或 `reset()` 时对象销毁并归还槽位。`make_segmented_shared` 返回标准 `shared_ptr`，可正常使用 `weak_ptr::lock()`、`expired()` 等接口；最后一个强引用释放时对象析构，最后一个弱引用释放后控制块槽位才能复用。池化分配的槽位和执行引用计数操作是线程安全的，可以把 `shared_ptr` 按值传入工作线程；但被共享对象内部字段的并发访问仍需调用方同步。

`make_segmented_unique` returns a unique pointer with a pooled deleter; moving transfers ownership. It fits return values, containers and single-owner state, and destroys the object and returns its slot on `reset()` or destruction. `make_segmented_shared` returns a standard `shared_ptr`, so `weak_ptr::lock()` and `expired()` work as usual. The object dies with the last strong reference, while the control block slot is reused only after the last weak reference is released. Pool slot allocation and reference counting are thread-safe, so you can pass a `shared_ptr` by value to a worker thread; concurrent access to the shared object's fields still requires synchronization.

```cpp
auto one = make_segmented_unique<std::string>("body");
auto owner = std::move(one);
std::shared_ptr<std::string> data = make_segmented_shared<std::string>(*owner);
std::weak_ptr<std::string> observer = data;
auto copy = data;
data.reset();
if (observer.expired()) return 2;
copy.reset();
if (!observer.expired()) return 3;
observer.reset();
```

不要用 `get()` 返回的裸指针重新构造另一个所有者，也不要对池化指针对应的对象调用 `delete`。`weak_ptr` 只延长控制块槽位寿命，不阻止对象析构；使用前通过 `lock()` 取得临时强引用再访问对象。

Never construct another owner from the raw pointer returned by `get()`, and never call `delete` on an object owned by these pointers. A `weak_ptr` keeps the control-block slot alive but does not keep the object alive; call `lock()` to obtain a temporary strong owner before accessing the object.

### 侵入式引用计数与 PooledSharedPtr

**Intrusive reference counting and PooledSharedPtr**

若类型继承 `RefCountedPooledObject<T>`，引用计数保存在对象内部，可省去标准共享指针的独立控制块。单线程创建使用 `T::make_shared(args...)` 或 `make_pooled_shared<T>(args...)`，多线程并发创建使用 `T::atomic_make_shared(args...)` 或 `atomic_make_pooled_shared<T>(args...)`。只有对象已建立所有者后才能调用 `shared_from_this()`；不要在构造函数中调用。需要弱引用或与标准库 `shared_ptr` 互操作时使用上面的 `make_segmented_shared`。

Derive from `RefCountedPooledObject<T>` to store the reference count inside the object and avoid a separate standard control block. Create on one thread with `T::make_shared(args...)` or `make_pooled_shared<T>(args...)`, and for concurrent allocation use `T::atomic_make_shared(args...)` or `atomic_make_pooled_shared<T>(args...)`. Call `shared_from_this()` only after ownership has been established, never from the constructor. Use `make_segmented_shared` above when you need weak references or interoperability with standard `shared_ptr`.

```cpp
struct Message : RefCountedPooledObject<Message> {
    int id;
    explicit Message(int n) : id(n) {}
};

PooledSharedPtr<Message> msg = Message::atomic_make_shared(42);
auto alias = msg->shared_from_this();
msg.reset();
if (alias->id != 42) return 4;
```

`PooledSharedPtr` 复制时增加引用计数，移动时转移所有权，`reset()` 释放一个引用；可用 `use_count()` 和 `unique()` 查询当前计数。最后一个引用释放时自动调用对象的 `reset()` 并归还槽位，不能手动 `delete`、`recycle` 或再次回收同一对象。`adopt()` 不会增加引用计数，仅供工厂和 `shared_from_this()` 内部路径使用；业务代码应始终通过工厂或 `shared_from_this()` 获取指针。`PooledSharedPtr` 的引用计数和槽位回收是原子操作，可把指针按值传入工作线程；多个线程同时修改同一个 `PooledSharedPtr` 变量时仍需外部同步。侵入式指针没有弱引用，且不直接兼容 `std::shared_ptr` 的弱引用语义。

`PooledSharedPtr` increments the count on copy, transfers ownership on move, and releases one reference on `reset()`; `use_count()` and `unique()` report the current count. When the last reference is released, the object's `reset()` runs and its slot returns to the pool; never call `delete`, `recycle`, or reclaim the same object again. `adopt()` does not add a reference and is intended only for the factory and `shared_from_this()` paths; application code should obtain pointers from the factories or `shared_from_this()`. Reference counting and slot recycling are atomic, so the pointer may be captured by value in worker threads; mutating the same `PooledSharedPtr` variable from multiple threads still requires external synchronization. Intrusive pointers have no weak-reference support and are not drop-in compatible with `std::shared_ptr` weak ownership.

## 容器与缓存

**Containers and caches**

用 `PooledString` 存文本，`PooledVector` 存连续元素，`SegmentVector` 按段增长，`PooledList` 维护链表。`PooledMap` 适合有序键，`PooledHashMap` 适合按键查找。

Store text in `PooledString` and contiguous elements in `PooledVector`. Use `SegmentVector` for segmented growth and `PooledList` for linked nodes. Choose `PooledMap` for ordered keys or `PooledHashMap` for hash lookup.

```cpp
PooledString label("upload");
PooledVector<int> batch;
batch.emplace_back(42);
SegmentVector<int> pages;
pages.push_back(1);
PooledList<int> pending;
pending.push_back(42);
PooledMap<int, std::string> names;
names[42] = "Ada";
PooledHashMap<std::string, int> counts;
counts["ok"] = 1;
```

`touch` 将最近访问的键移到头部，缓存容量和淘汰策略由应用控制。环形队列使用 `emplace` 写入，`try_pop` 返回是否读取成功。

`touch` promotes a recently accessed key to the front. The application controls cache capacity and eviction. Write to the ring queue with `emplace` and check whether `try_pop` succeeds.

```cpp
PooledLinkedHashList<std::string, int> recent;
recent.insert_or_assign_back("a", 1);
recent.insert_or_assign_back("b", 2);
recent.touch("a");
RWRingQueue<int> queue(16);
queue.emplace(42);
int value = 0;
if (!queue.try_pop(value)) return 5;
```

## 线程池与同步

**Worker threads and synchronization**

`BHSync.hpp` 提供一套基于 `std::atomic` 的线程同步工具，尽量避开 `std::mutex` 和 `std::condition_variable`，并借鉴 macOS/iOS GCD 的队列调度思想。主要组件：

- `SmartLock`：智能自旋锁，按自旋、让出 CPU、短暂休眠逐级退避，兼顾短临界区和长临界区。
- `RWSmartLock`：读写互斥智能锁，支持多读单写，退避策略与 `SmartLock` 一致。
- `RecursiveSmartLock`：同线程可重入的递归锁，重复加锁不会阻塞自身。
- `AtomicSemaphore`：原子信号量，支持 `acquire`、`release(n)`、非阻塞 `try_acquire` 和带超时的 `try_acquire_for`。
- `BHGCDController`：基于队列的任务线程池，支持线程优先级、barrier 任务、任务组以及完成后回调。

`BHSync.hpp` provides a set of thread synchronization tools built on `std::atomic`. It avoids `std::mutex` and `std::condition_variable` where possible and follows the queue-dispatch model of macOS/iOS GCD. Main components:

- `SmartLock`: smart spin lock that backs off from spinning to yielding and short sleeps; suitable for both short and long critical sections.
- `RWSmartLock`: read-write spin lock with multiple readers and a single writer, using the same backoff strategy as `SmartLock`.
- `RecursiveSmartLock`: reentrant lock for the same thread; re-locking does not block itself.
- `AtomicSemaphore`: atomic semaphore supporting `acquire`, `release(n)`, non-blocking `try_acquire` and timed `try_acquire_for`.
- `BHGCDController`: queue-based worker pool with thread priorities, barrier tasks, task groups and completion callbacks.

在作者的对比测试中，短临界区和高竞争场景下 `SmartLock` 的耗时明显低于 `std::mutex`。实际表现取决于平台、核心数和临界区长度，建议按目标环境测量。

In the author's benchmarks, `SmartLock` had significantly lower overhead than `std::mutex` in short critical sections under high contention. Actual results depend on the platform, core count and critical-section length; measure on your target environment.

`BHGCD::BHGCDController` 管理固定数量的工作线程。构造参数为线程数和 `BHGCD::ThreadPriority`（`UI`、`High`、`Normal`、`Background`，具体效果由平台实现决定）。请使用正数线程数；默认值取自 `std::thread::hardware_concurrency()`，可能为 0。`enqueue` 可在任意线程调用，任务会被复制入队并由工作线程并发执行，普通任务之间不保证执行顺序。

`BHGCD::BHGCDController` owns a fixed set of worker threads. The constructor takes the thread count and a `BHGCD::ThreadPriority` (`UI`, `High`, `Normal`, `Background`; the effect is platform-specific). Choose a positive count; the default comes from `std::thread::hardware_concurrency()` and may be 0. `enqueue` may be called from any thread. Tasks are copied into the queue and run concurrently; no ordering is guaranteed between normal tasks.

下面将共享指针 `alias` 按值传给工作线程，通过 `future` 取得结果或异常。使用正数线程数，先等任务完成，再销毁线程池。析构时未执行的任务可能被丢弃。

Pass the shared pointer `alias` by value and collect the result or exception through a future. Choose a positive worker count and wait for completion before destroying the pool. Shutdown can discard pending work.

```cpp
std::promise<int> done;
auto result = done.get_future();
BHGCD::BHGCDController workers(2, BHGCD::ThreadPriority::Normal);
workers.enqueue([alias, &done] {
    try {
        done.set_value(alias->id + 1);
    } catch (...) {
        done.set_exception(std::current_exception());
    }
});
if (result.get() != 43) return 6;
```

`enqueue` 接受可复制的无参任务，lambda 的捕获也必须可复制；需要传递仅移动对象时，可先放进 `std::shared_ptr` 再按值捕获。任务抛出的异常会在线程池内被捕获并输出到标准错误，不会终止进程；示例仍在任务内用 `try/catch` 将结果或异常交给 `promise`，便于调用方区分成功和失败。跨线程共享数据时按值捕获共享所有权，不要依赖在任务结束前可能失效的栈上引用。

`enqueue` takes a copyable zero-argument task, and lambda captures must also be copyable; wrap move-only state in a `std::shared_ptr` and capture that by value. Exceptions thrown by a task are caught by the pool and written to standard error instead of terminating the process; the example still catches inside the task and forwards the result or exception through a promise so the caller can distinguish success from failure. Capture shared ownership by value instead of relying on stack references that may expire before the task finishes.

析构函数会通知工作线程退出并等待它们结束，尚未开始的任务可能被丢弃。调用方应先等待所需任务完成（例如 `future.get()`）再销毁控制器；不要在任务内销毁所属控制器或阻塞等待同一线程池中的任务，否则可能自我阻塞或耗尽全部工作线程。

The destructor signals workers to exit and joins them; queued tasks that have not started may be discarded. Wait for the work you need (for example `future.get()`) before destroying the controller. Never destroy the owning controller from inside a task, and avoid blocking a worker while waiting for another task on the same pool, which can deadlock or starve all workers.

池的锁只保护分配操作。用 `SmartLock::Guard` 保护共享数据，读写分离用 `RWSmartLock`，同一线程需要重复加锁时用 `RecursiveSmartLock`。`AtomicSemaphore` 可通过 `release()` 通知等待 `acquire()` 的线程，也可用 `release(n)` 一次放行多个等待者。

Allocator locks protect allocation operations. Guard shared data with `SmartLock::Guard`, use `RWSmartLock` for separate readers and writers, and use `RecursiveSmartLock` for reentrant locking. Signal a thread waiting in `AtomicSemaphore::acquire()` with `release()`, or wake multiple waiters at once with `release(n)`.

```cpp
SmartLock mutex;
{
    SmartLock::Guard guard(mutex);
    ++counts["ok"];
}
RWSmartLock rw;
int published = 0;
rw.writeLock();
published = 42;
rw.writeUnlock();
rw.readLock();
int snapshot = published;
rw.readUnlock();
RecursiveSmartLock recursive;
recursive.lock();
recursive.lock();  // 同一线程重入，不会阻塞 / Reentrant from the same thread
recursive.unlock();
recursive.unlock();
```

`AtomicSemaphore` 可以按资源数量控制多个任务的执行顺序。下面的三个任务循环按 `AA -> B -> C` 输出，`semB.acquire(2)` 等待两个 `A`，`semA.release(2)` 再放行下一轮 `A`：

`AtomicSemaphore` can order several tasks by resource count. The three tasks below print `AA -> B -> C` repeatedly: `semB.acquire(2)` waits for two `A`s, and `semA.release(2)` releases the next pair of `A`s.

```cpp
AtomicSemaphore semA(2), semB(0), semC(0);
BHGCD::BHGCDController pool(3);
pool.enqueue([&] {
    for (int i = 0; i < 3; ++i) {
        semA.acquire();
        std::cout << 'A';
        semB.release();
    }
});
pool.enqueue([&] {
    for (int i = 0; i < 3; ++i) {
        semB.acquire(2);
        std::cout << 'B';
        semC.release();
    }
});
pool.enqueue([&] {
    for (int i = 0; i < 3; ++i) {
        semC.acquire();
        std::cout << 'C';
        semA.release(2);
    }
});
```

### 屏障任务

**Barrier tasks**

`enqueueBarrier(task)` 提交一个屏障任务。工作线程取出屏障任务后会等待屏障之前已经出队的普通任务全部结束，并在屏障运行期间暂停其他工作线程取出后续任务；屏障完成后后续任务继续执行。需要确认屏障完成时，仍使用上面的 `promise`/`future` 方式。

Submit a barrier task with `enqueueBarrier(task)`. After taking the barrier task, a worker waits for all previously dequeued normal tasks to finish and pauses other workers from taking subsequent tasks while the barrier runs; later tasks resume after the barrier completes. Use the promise/future pattern above to confirm completion.

```cpp
std::promise<int> atBarrier;
auto barrierReached = atBarrier.get_future();
workers.enqueueBarrier([&atBarrier] { atBarrier.set_value(7); });
if (barrierReached.get() != 7) return 7;
```

不要在屏障任务内部阻塞等待后续普通任务完成，否则后续任务无法被取出，会形成死锁。需要严格顺序时，显式等待前置任务的 `future` 或使用计数器同步进一步确认结果。屏障也可用于简化读写互斥或分阶段任务：把读任务放在屏障之间并行，把写任务本身作为屏障提交。

Do not block inside a barrier task waiting for later normal tasks: later tasks cannot be dequeued until the barrier finishes, which would deadlock. For strict ordering, also wait on earlier tasks’ futures or synchronize with a counter. Barriers also simplify read-write exclusion and phased work: place read tasks between barriers to run in parallel, and submit write tasks as barriers.

### 任务组

**Task groups**

用 `workers.getGroupId()` 取得非负组号（返回负数表示失败，不要使用），再调用 `enqueueGroup(id, task)` 添加任务。组任务在调用 `fireGroup(id)` 之前暂存，不会占用工作线程；调用 `fireGroup(id)` 后进入工作队列执行。完成回调通过 `setCallbackForGroup(id, callback, false)` 注册，再单独调用 `fireGroup(id)` 启动；也可以使用默认的 `fireInstantly=true` 在注册回调时自动触发组任务。

Obtain a nonnegative group ID with `workers.getGroupId()` (do not use a negative result) and add tasks with `enqueueGroup(id, task)`. Group tasks are staged until `fireGroup(id)` is called, without occupying workers; they enter the work queue after `fireGroup(id)`. Register the completion callback with `setCallbackForGroup(id, callback, false)`, then call `fireGroup(id)` separately; the default `fireInstantly=true` may also fire the group when the callback is registered.

回调在最后一个组任务结束后执行；当前实现回调在锁外运行，但仍不要在回调中递归操作同一个组，以免逻辑混乱。析构时会丢弃尚未触发或尚未执行的组任务。对可靠性要求较高的批量汇总，也可直接使用普通任务配合 `future` 或原子计数完成。

The callback runs after the last group task finishes; it runs outside the controller lock, but avoid recursively operating on the same group from the callback. Destruction discards group tasks that were not fired or not executed yet. For reliable aggregation, you can also use normal tasks with futures or an atomic counter.

```cpp
int group = workers.getGroupId();
if (group < 0) return 8;
std::promise<int> groupDone;
auto groupResult = groupDone.get_future();
workers.enqueueGroup(group, [alias] { (void)alias->id; });
workers.setCallbackForGroup(group, [&groupDone] { groupDone.set_value(1); }, false);
if (!workers.fireGroup(group)) return 9;
if (groupResult.get() != 1) return 9;
```

### 按线程协程与阻塞任务卸载（`execBlocking`）

**Per-thread coroutines and blocking task offload (`execBlocking`)**

`BHGCDController` 内置了按工作线程可控上限的协程调度能力，隐藏了底层协程池与阻塞池细节，开发者无需编写 `co_await`，依然以普通“任务”的方式提交重 I/O 工作：

- **配置每线程协程数**：可通过 `BHGCDController(threadCount, priority, coroutinesPerThread)` 统一指定，或传入 `std::array<size_t, N>`（零堆分配）为每个工作线程单独指定协程并发上限；运行期可通过 `setThreadCoroutineLimit(index, maxCoroutines)` 与 `threadCoroutineLimit(index)` 动态调整和查询。
- **提交阻塞重 I/O 任务**：调用 `execBlocking(blockingFn, onComplete)`（或定向到某线程的 `execBlockingOnThread(index, blockingFn, onComplete)`）。`blockingFn` 会自动卸载到内部后台阻塞执行器运行，期间当前工作线程的协程挂起并立即让出线程，继续处理同线程上的其他普通任务或协程；`blockingFn` 完成后自动切回原工作线程执行 `onComplete(result)`。

`BHGCDController` includes built-in per-thread coroutine scheduling that hides coroutine-pool and blocking-pool details behind a plain task API—no `co_await` required:

- **Per-thread coroutine limits**: configure a uniform limit with `BHGCDController(threadCount, priority, coroutinesPerThread)`, or pass a `std::array<size_t, N>` (zero heap allocation) to set a distinct coroutine concurrency limit for each worker thread. Limits can also be adjusted or inspected at runtime via `setThreadCoroutineLimit(index, maxCoroutines)` and `threadCoroutineLimit(index)`.
- **Offloading blocking / heavy-I/O tasks**: call `execBlocking(blockingFn, onComplete)` (or `execBlockingOnThread(index, blockingFn, onComplete)` to pin to a specific worker thread). `blockingFn` is automatically offloaded to an internal background blocking runner while the worker's coroutine suspends and immediately yields the thread to other tasks or coroutines on the same thread; once `blockingFn` completes, `onComplete(result)` resumes automatically on the original worker thread.

```cpp
// 3 个工作线程，分别配置 8 / 4 / 2 个并发协程槽位（使用 std::array 无堆分配）
// 3 worker threads with per-thread coroutine limits of 8, 4, and 2 (zero heap alloc via std::array)
BHGCD::BHGCDController gcd(std::array<std::size_t, 3>{8, 4, 2}, BHGCD::ThreadPriority::Normal);

// 运行期调整指定线程的协程上限 / Adjust a thread's coroutine limit at runtime
gcd.setThreadCoroutineLimit(2, 4);

// 普通任务中遇到重 I/O 时直接调用 execBlocking（免 co_await）：
// 当前工作线程不会被磁盘/数据库 I/O 阻塞，立刻继续处理其他任务；完成后自动回原工作线程执行回调。
// Call execBlocking directly inside an enqueue task when heavy I/O is needed (no co_await):
// The worker thread yields immediately to other tasks instead of blocking on disk/DB I/O,
// and the completion callback automatically runs back on the worker thread.
gcd.enqueue([&gcd] {
    // 1. 先做轻量预处理 / Lightweight preprocessing on the worker thread
    int postId = 42;

    // 2. 遇到重 I/O 时卸载执行，不阻塞当前线程 / Offload heavy I/O without blocking this worker
    gcd.execBlocking(
        [postId]() -> std::string {
            // 执行磁盘读写或数据库查询 / Perform disk or database I/O
            return "post-" + std::to_string(postId);
        },
        [](std::string payload) {
            // 3. 完成后自动回到工作线程继续处理结果 / Handle result back on the worker thread
            (void)payload;
        }
    );
});

// 定向到线程 0 执行阻塞任务与轻任务 / Pin blocking and normal tasks to worker thread 0
gcd.execBlockingOnThread(0, [] { return 42; }, [](int v) { (void)v; });
gcd.enqueueOnThread(0, [] { /* runs immediately on thread 0 even while blocking tasks are suspended */ });
```

### 全局工作队列

**Global queues**

全局工作队列默认关闭。若要启用，需在所有编译单元首次包含 `<BHCppHPToolKit.hpp>` 之前统一定义 `BH_ENABLE_GLOBAL_QUEUES`（推荐通过 CMake 的 `target_compile_definitions` 设置）；`BH_DISABLE_GLOBAL_QUEUES` 优先于启用宏。启用后会在静态初始化阶段创建 `BHGCD::queues` 的四组全局控制器（`ui`、`high`、`normal`、`background`），可以直接提交任务。下面这段代码应放在源文件顶部，不能插在 `main()` 内。

Global worker queues are off by default. To enable them, define `BH_ENABLE_GLOBAL_QUEUES` consistently before the first inclusion of `<BHCppHPToolKit.hpp>` in every translation unit (setting it with CMake `target_compile_definitions` is recommended). `BH_DISABLE_GLOBAL_QUEUES` takes precedence. When enabled, `BHGCD::queues` creates four global controllers (`ui`, `high`, `normal`, `background`) during static initialization, which you can submit to directly. Place the following at the top of a translation unit, not inside `main()`.

```cpp
#define BH_ENABLE_GLOBAL_QUEUES
#include <BHCppHPToolKit.hpp>

BHGCD::queues.normal.enqueue([] { /* work */ });
```

### BHSync 示例集合

**BHSync example collection**

以下示例沿用 `BHSync.hpp` 的包含方式；在本库中可直接包含 `<BHCppHPToolKit.hpp>` 引入全部组件。使用 `BHGCD::queues` 全局队列的示例需要按上一节说明定义 `BH_ENABLE_GLOBAL_QUEUES`。

The examples below keep the original `BHSync.hpp` include style; with this library you can include `<BHCppHPToolKit.hpp>` to bring in all components. Examples that use the `BHGCD::queues` global queues require `BH_ENABLE_GLOBAL_QUEUES` as described in the previous section.

#### SmartLock 与 RecursiveSmartLock

**SmartLock and RecursiveSmartLock**

```cpp
#include "BHSync.hpp"

SmartLock lock;

void criticalSection() {
    lock.lock();   // 加锁 / lock
    // 临界区操作 / critical section
    lock.unlock(); // 解锁 / unlock
}

// 递归锁 / Recursive lock
RecursiveSmartLock rlock;

void recursiveFunction(int depth) {
    rlock.lock();
    if (depth > 0) recursiveFunction(depth - 1);
    rlock.unlock();
}
```

#### RWSmartLock 读写互斥

**RWSmartLock read-write mutex**

```cpp
RWSmartLock rwLock;

void readWriteLock() {

    BHGCD::queues.ui.enqueue([&]() {

        rwLock.readLock();
        std::cout<<"读取任务 0"<<std::endl;
        std::this_thread::sleep_for(std::chrono::milliseconds(rand() % 5000));
        std::cout<<"读取任务 0 完成"<<std::endl;
        rwLock.readUnlock();

    });

    BHGCD::queues.ui.enqueue([&]() {
      
        rwLock.writeLock();
        std::cout<<"写入任务 1"<<std::endl;
        std::this_thread::sleep_for(std::chrono::milliseconds(rand() % 5000));
        std::cout<<"写入任务完成 1"<<std::endl;
        rwLock.writeUnlock();

    });
  
    BHGCD::queues.ui.enqueue([&]() {

        rwLock.readLock();
        std::cout<<"读取任务 1"<<std::endl;
        std::this_thread::sleep_for(std::chrono::milliseconds(rand() % 100));
        std::cout<<"读取任务 1 完成"<<std::endl;
        rwLock.readUnlock();

    });

    BHGCD::queues.ui.enqueue([&]() {
      
        rwLock.writeLock();
        std::cout<<"写入任务 2 "<<std::endl;
        std::this_thread::sleep_for(std::chrono::milliseconds(rand() % 5000));
        std::cout<<"写入任务完成 2 "<<std::endl;
        rwLock.writeUnlock();

    });

  
    BHGCD::queues.ui.enqueue([&]() {
      
        rwLock.writeLock();
        std::cout<<"写入任务 K"<<std::endl;
        std::this_thread::sleep_for(std::chrono::milliseconds(rand() % 5000));
        std::cout<<"写入任务完成 K "<<std::endl;
        rwLock.writeUnlock();

    });

    BHGCD::queues.ui.enqueue([&]() {

        rwLock.readLock();
        std::cout<<"读取任务 S "<<std::endl;
        std::this_thread::sleep_for(std::chrono::milliseconds(rand() % 5000));
        std::cout<<"读取任务 S 完成"<<std::endl;
        rwLock.readUnlock();
  

    });

    BHGCD::queues.ui.enqueue([&]() {

        rwLock.readLock();
        std::cout<<"读取任务 7 "<<std::endl;
        std::this_thread::sleep_for(std::chrono::milliseconds(rand() % 5000));
        std::cout<<"读取任务 7 完成"<<std::endl;
        rwLock.readUnlock();

    });


    BHGCD::queues.ui.enqueue([&]() {

        rwLock.readLock();
        std::cout<<"读取任务 2 "<<std::endl;
        std::this_thread::sleep_for(std::chrono::milliseconds(rand() % 5000));
        std::cout<<"读取任务 2 完成"<<std::endl;
        rwLock.readUnlock();
      


    });


    BHGCD::queues.ui.enqueue([&]() {
      
        rwLock.writeLock();
        std::cout<<"写入任务 s"<<std::endl;
        std::cout<<"写入任务完成 s"<<std::endl;
        rwLock.writeUnlock();

    });


}
```

读写并行操作互斥的效果 / The effect of mutual exclusion for read-write parallel operations:

```text
读取任务 0
读取任务 0 完成
写入任务 1
写入任务完成 1
读取任务 S 
读取任务 S 完成
写入任务 K
写入任务完成 K 
读取任务 2 
读取任务 7 
读取任务 1
读取任务 1 完成
读取任务 2 完成
读取任务 7 完成
写入任务 2 
写入任务完成 2 
写入任务 s
写入任务完成 s
```

#### AtomicSemaphore 多线程同步打印

**AtomicSemaphore synchronised printing**

```cpp
#include <iostream>
#include <thread>
#include "BHSync.hpp"

AtomicSemaphore semA(2), semB(0), semC(0);

void printA() {
    BHGCD::queues.high.enqueue([] {
            for (int i = 0; i < 100; ++i) {
                semA.acquire();
                std::cout << "A";
                semB.release();
            }
    });
}

void printB() {
    BHGCD::queues.high.enqueue([] {
            for (int i = 0; i < 100; ++i) {
                semB.acquire();
                semB.acquire();
                std::cout << "B";
                semC.release();
            }
    });
}

void printC() {
    BHGCD::queues.high.enqueue([] {
            for (int i = 0; i < 100; ++i) {
                semC.acquire();
                std::cout << "C-";
                semA.release(2);
            }
    });
}

int main() {
    printA();
    printB();
    printC();
    return 0;
}
```

功能说明：使用原子信号量控制线程交替打印，保证顺序执行 `AA -> B -> C`。

Description: atomic semaphores synchronize printing in the order `AA -> B -> C`.

```text
AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-AABC-
```

#### BHGCDController Barrier 与普通任务调度

**BHGCDController barrier and normal task scheduling**

```cpp
#include <iostream>
#include "BHSync.hpp"

    // 1. 向 UI 队列提交一些普通任务
    for (int i = 0; i < 5; ++i) {
        BHGCD::queues.ui.enqueue([i]() {
            std::cout<<std::endl << "[UI] Task " << i << " before barrier running on thread "
                      << std::this_thread::get_id() << "\n";
            std::this_thread::sleep_for(std::chrono::milliseconds(5000));
        });
    }

    // 3. 提交一个 barrier 任务
    BHGCD::queues.ui.enqueueBarrier([]() {
        std::cout << "[UI] Barrier Task running (waits all before, blocks after) on thread "
                  << std::this_thread::get_id() << "\n";
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    });

    // 2. 提交 barrier 之后的任务
    for (int i = 5; i < 10; ++i) {
        BHGCD::queues.ui.enqueue([i]() {
            std::cout << "[UI] Task " << i << " before barrier, and before another barrier, running on thread "
                      << std::this_thread::get_id() << "\n";
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        });
    }
  
    // 再次提交barrier任务
    BHGCD::queues.ui.enqueueBarrier([]() {
        std::cout << "\n [UI] Barrier Task running (waits all before, blocks after) on thread "
                  << std::this_thread::get_id() << "\n";
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    });

    // 再次提交barrier任务之后的任务。
    for (int i = 20; i < 30; ++i) {
        BHGCD::queues.ui.enqueue([i]() {
            std::cout << "[UI] Task " << i << " after barrier, running on thread "
                      << std::this_thread::get_id() << "\n";
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        });
    }

    return 0;
```

任务执行顺序 Sequence of execution of tasks:

```text

[UI] Task 0 before barrier running on thread 0x16fe87000
[UI] Task 1 before barrier running on thread 0x16ff9f000
[UI] Task 2 before barrier running on thread 0x17002b000
[UI] Task 3 before barrier running on thread 0x16ff13000
[UI] Task 4 before barrier running on thread 0x16fe87000

[UI] Barrier Task running (waits all before, blocks after) on thread 0x16ff9f000

[UI] Task 5 after barrier, and before another barrier, running on thread 0x16ff13000
[UI] Task 6 after barrier, and before another barrier, running on thread 0x17002b000
[UI] Task 7 after barrier, and before another barrier, running on thread 0x16ff9f000
[UI] Task 8 after barrier, and before another barrier, running on thread 0x16ff13000
[UI] Task 9 after barrier, and before another barrier, running on thread 0x16ff9f000

[UI] Barrier Task running (waits all before, blocks after) on thread 0x17002b000

[UI] Task 20 after barrier, running on thread 0x16ff9f000
[UI] Task 21 after barrier, running on thread 0x17002b000
[UI] Task 22 after barrier, running on thread 0x16ff13000
[UI] Task 25 after barrier, running on thread 0x16ff9f000
[UI] Task 24 after barrier, running on thread 0x17002b000
[UI] Task 26 after barrier, running on thread 0x16ff9f000
[UI] Task 27 after barrier, running on thread 0x16ff13000
[UI] Task 28 after barrier, running on thread 0x17002b000
[UI] Task 29 after barrier, running on thread 0x16ff9f000
```

功能说明：演示 barrier 任务阻塞普通任务的执行顺序，类似 iOS/MacOS GCD 的行为。`BHGCDController` 提供的任务队列可以在多线程环境下保证任务开启的先后顺序，使用 FIFO 顺序触发任务执行；同时可以利用 barrier 方式派发任务实现读写互斥，或者任务的分组/分阶段。

Description: barrier tasks block subsequent normal tasks, mimicking iOS/macOS GCD behavior. The queue guarantees tasks are started in FIFO submission order across threads, and barriers can implement read-write exclusion or staged task groups.

#### BHGCDController 组派发和完成后回调

**BHGCDController group dispatch and completion callback**

```cpp
#include <iostream>
#include "BHSync.hpp"
  
    // 申请一个有效的组的id，用于将任务组合起来
    // Apply for an effective group ID to combine the tasks together
    int groupId = BHGCD::queues.ui.getGroupId();

    BHGCD::queues.ui.setCallbackForGroup(groupId, []() {
        std::cout<<"一家人口都吃完饭了！ The entire family has finished eating!"<<std::endl;
    });

    BHGCD::queues.ui.enqueueGroup(groupId, []() {
        std::cout<<"爸爸吃饭  Father eating"<<std::endl;
    });

    BHGCD::queues.ui.enqueue([]() {
        std::cout<<"普通任务 Normal task"<<std::endl;
    });

    BHGCD::queues.ui.enqueueGroup(groupId, []() {
        std::cout<<"妈妈吃饭 Mother eating "<<std::endl;
    });

    BHGCD::queues.ui.enqueue([]() {
        std::cout<<"普通任务 normal task"<<std::endl;
    });

    BHGCD::queues.ui.enqueueGroup(groupId, []() {
        std::cout<<"孩子吃饭 Child eating"<<std::endl;
    });

    BHGCD::queues.ui.enqueueGroup(groupId, []() {
        std::cout<<"爷爷奶奶吃饭 Grandparents having dinner"<<std::endl;
    });

    BHGCD::queues.ui.enqueueGroup(groupId, []() {
        std::cout<<"外公外婆吃饭 Grandparents from mothers' side having dinner"<<std::endl;
    });

    // 将group启动起来
    // Fire up the group of tasks
    BHGCD::queues.ui.fireGroup(groupId);
```

```text

  爸爸吃饭  Father eating
  普通任务 Normal task
  爷爷奶奶吃饭 Grandparents having dinner
  普通任务 normal task
  外公外婆吃饭 Grandparents from mothers' side having dinner
  孩子吃饭 Child eating
  妈妈吃饭 Mother eating 
  一家人口都吃完饭了！ The entire family has finished eating!
```

#### SmartLock 与 std::mutex 性能对比

**SmartLock vs std::mutex performance**

对比 `SmartLock` 与 `std::mutex` 的性能消耗。

Compare the performance of `SmartLock` and `std::mutex`.

```cpp

// ---------------------------
// 测试 SmartLock 性能 / Test for performance of SmartLock
// ---------------------------
void testSmartSpinLock(size_t numThreads, size_t iterations) {
    SmartLock lock;             // 自定义自旋锁
    size_t counter = 0;             // 共享计数器

    auto start = std::chrono::high_resolution_clock::now();

    std::vector<std::thread> threads;
    for (size_t i = 0; i < numThreads; ++i) {
        threads.emplace_back([&]() {
            for (size_t j = 0; j < iterations; ++j) {
                lock.lock();
                ++counter;
                lock.unlock();
            }
        });
    }
    for (auto &t : threads) t.join();

    auto end = std::chrono::high_resolution_clock::now();
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();

    std::cout << "[SmartLock] Threads=" << numThreads
              << ", Iterations=" << iterations
              << ", Counter=" << counter
              << ", Time=" << elapsed << "ms\n";
}

// ---------------------------
// 测试 std::mutex 性能 / Test for performance of std::mutex
// ---------------------------
void testStdMutex(size_t numThreads, size_t iterations) {
    std::mutex lock;                // 标准互斥锁
    size_t counter = 0;             // 共享计数器

    auto start = std::chrono::high_resolution_clock::now();

    std::vector<std::thread> threads;
    for (size_t i = 0; i < numThreads; ++i) {
        threads.emplace_back([&]() {
            for (size_t j = 0; j < iterations; ++j) {
                std::lock_guard<std::mutex> guard(lock);
                ++counter;
            }
        });
    }
    for (auto &t : threads) t.join();

    auto end = std::chrono::high_resolution_clock::now();
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();

    std::cout << "[std::mutex]    Threads=" << numThreads
              << ", Iterations=" << iterations
              << ", Counter=" << counter
              << ", Time=" << elapsed << "ms\n";
}
```

性能差异 Difference in performance:

临界区内无耗时操作，只修改一个变量的内容：

The code in the critical section only modifies the counter variable, without performing any other operations:

```text
[SmartLock] Threads=8, Iterations=10000000, Counter=80000000, Time=812ms
[std::mutex] Threads=8, Iterations=10000000, Counter=80000000, Time=3024ms
```

临界区内添加模拟的 50ns 耗时操作：

Add simulated 50ns time-consuming operation within the critical section:

```text
[SmartLock] Threads=8, Iterations=100000, Counter=800000, Time=2145ms
[std::mutex] Threads=8, Iterations=100000, Counter=800000, Time=12408ms
```

临界区内添加模拟的 100ns 耗时操作：

Add simulated 100ns time-consuming operation within the critical section:

```text
[SmartLock] Threads=8, Iterations=4000, Counter=32000, Time=81ms
[std::mutex] Threads=8, Iterations=4000, Counter=32000, Time=421ms
```

临界区内添加模拟的 50us 耗时操作：

Add simulated 50us time-consuming operation within the critical section:

```text
[SmartLock] Threads=8, Iterations=4000, Counter=32000, Time=760ms
[std::mutex] Threads=8, Iterations=4000, Counter=32000, Time=2403ms
```

临界区内添加模拟的 100us 耗时操作：

Add simulated 100us time-consuming operation within the critical section:

```text
[SmartLock] Threads=8, Iterations=4000, Counter=32000, Time=845ms
[std::mutex]  Threads=8, Iterations=4000, Counter=32000, Time=2641ms
```

结论：无论临界区内是否包含耗时操作，`SmartLock` 显著降低的开销都可以成倍提高并发任务之间同步时的性能。实际结果随平台变化，建议在目标环境测量。

Conclusion: whether or not the critical section contains time-consuming work, `SmartLock` can significantly reduce synchronization overhead. Actual results vary by platform; measure on your target environment.

## 平台与对齐工具

**Platform and alignment utilities**

查询逻辑 CPU 数和系统页大小可以帮助选择线程数和缓冲区尺寸。绑核是可选操作。在目标线程内调用 `multi_platforms::bindCurrentThreadToCPU(0)` 并检查返回值。

Query logical CPUs and page size when choosing worker counts and buffer sizes. For optional affinity, call `multi_platforms::bindCurrentThreadToCPU(0)` from the target thread and check its return value.

```cpp
auto cores = multi_platforms::getCPUCount();
auto pageBytes = multi_platforms::os_page_size();
auto aligned = foudations::round_up(1500, 64);
```

<a id="cmake"></a>

## 在 CMake 中引入

**CMake integration**

将第一个示例保存为 `main.cpp`，在同一目录创建下面两个文件。需要 CMake 3.20+、C++20 编译器和已初始化的 vcpkg。将 `VCPKG_ROOT` 指向 vcpkg 根目录。

Save the first example as `main.cpp` and create these two files beside it. Use CMake 3.20+, a C++20 compiler and a bootstrapped vcpkg. Set `VCPKG_ROOT` to its root directory.

本仓库的 overlay 从本地源码构建，请保留完整目录。若项目也使用 bh-http，可直接使用 [bh-http 的两个端口](https://github.com/myinter/bh-http/tree/main/ports)，在清单中同时列出 `"bh-http"` 和 `"bhcpphptoolkit"`。

Keep the entire checkout because this overlay builds from local sources. If your project also uses bh-http, use [its two ports](https://github.com/myinter/bh-http/tree/main/ports) and list both `"bh-http"` and `"bhcpphptoolkit"` in the manifest.

`vcpkg.json`

```json
{ "dependencies": ["bhcpphptoolkit"] }
```

`CMakeLists.txt`

```cmake
cmake_minimum_required(VERSION 3.20)
project(demo LANGUAGES CXX)
find_package(BHCppHPToolKit CONFIG REQUIRED)
add_executable(demo main.cpp)
target_link_libraries(demo PRIVATE BHCppHPToolKit::BHCppHPToolKit)
```

在项目根目录执行以下命令。多配置生成器的可执行文件位于 `build/Release/`。

Run these commands from the project root. Multi-config generators place the executable in `build/Release/`.

```sh
git clone --depth 1 https://github.com/myinter/BHCppHPToolKit.git
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" \
  -DVCPKG_OVERLAY_PORTS="$PWD/BHCppHPToolKit/ports"
cmake --build build --config Release
./build/demo
```
