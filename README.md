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

## 独占、共享与弱引用

**Unique, shared and weak ownership**

`make_segmented_unique` 返回带池化删除器的独占指针，移动即可移交所有权。`make_segmented_shared` 返回标准 `std::shared_ptr`。最后一个强引用释放时对象析构，最后一个弱引用释放后控制块槽位才能复用。

`make_segmented_unique` returns a unique pointer with a pooled deleter. Move it to transfer ownership. `make_segmented_shared` returns a standard `std::shared_ptr`. The object dies with the last strong owner. The control block slot becomes reusable when the last weak owner releases it.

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

### 侵入式计数

**Intrusive reference counting**

若类型继承 `RefCountedPooledObject<T>`，引用计数保存在对象内部。已有所有者时才可调用 `shared_from_this()`。需要弱引用时使用上面的标准共享指针。

Derive from `RefCountedPooledObject<T>` to store the reference count inside the object. Call `shared_from_this()` only after ownership has been established. Use the standard shared factory above for weak references.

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

池的锁只保护分配操作。用 `SmartLock::Guard` 保护共享数据，读写分离用 `RWSmartLock`，同一线程需要重复加锁时用 `RecursiveSmartLock`。`AtomicSemaphore` 可通过 `release()` 通知等待 `acquire()` 的线程。

Allocator locks protect allocation operations. Guard shared data with `SmartLock::Guard`, use `RWSmartLock` for separate readers and writers, and use `RecursiveSmartLock` for reentrant locking. Signal a thread waiting in `AtomicSemaphore::acquire()` with `release()`.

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
```

### 任务组与屏障

**Task groups and barriers**

用 `workers.getGroupId()` 取得非负组号，调用 `enqueueGroup(id, task)` 添加任务。通过 `setCallbackForGroup(id, callback, false)` 注册完成回调，再调用 `fireGroup(id)` 启动非空组。回调中不要重新进入同一控制器的组操作。

Obtain a nonnegative ID with `workers.getGroupId()` and add tasks with `enqueueGroup(id, task)`. Register completion with `setCallbackForGroup(id, callback, false)`, then start the nonempty group with `fireGroup(id)`. Avoid re-entering group operations on the same controller from the callback.

`enqueueBarrier(task)` 用于提交屏障任务。需要确认结果时使用上面的 future 示例。全局工作队列默认关闭，启用时为所有编译单元统一定义 `BH_ENABLE_GLOBAL_QUEUES`。

Submit a barrier task with `enqueueBarrier(task)`. Use the future pattern above to confirm completion. Global queues are off by default. To enable them, define `BH_ENABLE_GLOBAL_QUEUES` consistently across translation units.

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
