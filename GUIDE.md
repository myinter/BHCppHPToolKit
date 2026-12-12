# BHCppHPToolKit 开发指南

**Developer guide**

[返回快速开始](README.md)

[Back to the quick start](README.md)

C++20 纯头文件工具库，提供按类型复用的对象槽、按容量复用的内存块、池化容器和线程调度。

A header-only C++20 toolkit for typed object slots, reusable byte buffers, pooled containers and worker threads.

[安装](#install) · [内存块](#blocks) · [对象池](#objects) · [指针](#pointers) · [容器](#containers) · [线程池](#workers)

[Install](#install) · [Blocks](#blocks) · [Objects](#objects) · [Pointers](#pointers) · [Containers](#containers) · [Workers](#workers)

<a id="install"></a>

## 使用 vcpkg Overlay Ports

**Installation**

需要 Git、CMake 3.20+、C++20 编译器和已引导的 vcpkg。以下为 POSIX shell 命令，`VCPKG_ROOT` 指向 vcpkg 根目录。本仓库的 [overlay](ports/bhcpphptoolkit/) 使用当前检出的源码。请保留整个仓库。

Use Git, CMake 3.20+, a C++20 compiler and a bootstrapped vcpkg. Set `VCPKG_ROOT` to its root. The overlay builds from the checkout, so keep the repository intact. Commands use a POSIX shell.

### 清单模式

**Manifest mode**

```sh
git clone https://github.com/myinter/BHCppHPToolKit.git
cd BHCppHPToolKit
cmake -S examples/find_package -B out/demo -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" \
  -DVCPKG_OVERLAY_PORTS="$PWD/ports"
cmake --build out/demo --config Release --target pools
./out/demo/pools
```

成功时退出码为 0。多配置生成器使用 `out/demo/Release/pools`。新工程在 `CMakeLists.txt` 旁放置 `vcpkg.json`，复用上述工具链和绝对 overlay 路径。

Success returns zero. Multi-config generators use `out/demo/Release/pools`. In your application place this manifest beside `CMakeLists.txt` and use the same toolchain and absolute overlay path.

```json
{ "dependencies": ["bhcpphptoolkit"] }
```

```cmake
cmake_minimum_required(VERSION 3.20)
project(demo LANGUAGES CXX)
find_package(BHCppHPToolKit 0.2 CONFIG REQUIRED)
add_executable(demo main.cpp)
target_link_libraries(demo PRIVATE BHCppHPToolKit::BHCppHPToolKit)
```

### 经典模式

**Classic mode**

```sh
"$VCPKG_ROOT/vcpkg" install bhcpphptoolkit --classic --overlay-ports="$PWD/ports"
cmake -S examples/find_package -B out/classic -DVCPKG_MANIFEST_MODE=OFF \
  -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake"
cmake --build out/classic --config Release
```

### 与 bh-http 一起使用

**Using both libraries**

[bh-http 的端口清单](https://github.com/myinter/bh-http/blob/main/ports/bh-http/vcpkg.json) 将 `bhcpphptoolkit` 列为必需依赖。其 `ports/` 同时包含两个端口。仅使用 HTTP API 时只需声明 `bh-http`。应用直接使用池化 API 时，可以显式声明两个包。可以只复制 bh-http 主分支的 `ports/`，两个子目录都要保留。不要叠加两个同名端口目录。

The [bh-http port manifest](https://github.com/myinter/bh-http/blob/main/ports/bh-http/vcpkg.json) lists `bhcpphptoolkit` as a required dependency. The repository supplies both ports. Requesting bh-http pulls in this toolkit automatically. If your code uses both APIs directly, declare both and use just the bh-http overlay. Its main branch provides a portable `ports/` directory with both release hashes pinned.

```sh
git clone --depth 1 https://github.com/myinter/bh-http.git
"$VCPKG_ROOT/vcpkg" install bh-http bhcpphptoolkit --classic --overlay-ports="$PWD/bh-http/ports"
```

```json
{ "dependencies": ["bh-http", "bhcpphptoolkit"] }
```

```cmake
find_package(bh-http CONFIG REQUIRED)
find_package(BHCppHPToolKit CONFIG REQUIRED)
target_link_libraries(demo PRIVATE bh::http BHCppHPToolKit::BHCppHPToolKit)
```

## 如何选择

**Choosing an allocator**

| 需求 | 接口 | 归还时机 |
| --- | --- | --- |
| 网络缓冲区 | `BlockMemPool::allocate` | Block 析构 |
| 手动对象池 | `PooledObject<T>` | 成对回收 |
| 单一所有者 | `make_segmented_unique<T>` | reset 或析构 |
| 共享与弱引用 | `make_segmented_shared<T>` | 最后弱引用释放后归还槽 |
| 对象内引用计数 | `PooledSharedPtr<T>` | 最后一个持有者释放 |

| Need | API | Release |
| --- | --- | --- |
| Byte buffer | `BlockMemPool::allocate` | Block destruction |
| Manual slots | `PooledObject<T>` | Matching recycle |
| One owner | `make_segmented_unique<T>` | Reset or destruction |
| Shared and weak | `make_segmented_shared<T>` | Slot returned after last weak owner |
| Intrusive ownership | `PooledSharedPtr<T>` | Last owner |

以下片段摘自[可运行示例](examples/find_package/pools.cpp)。类型定义放在文件作用域，操作语句按顺序放进 `main()`。池同步只能保护分配器。共享对象内容仍需要锁或其他同步。

These excerpts come from the runnable example. Put types at file scope and statements in order inside `main()`. Synchronizing an allocator does not synchronize access to the objects it stores.

<a id="blocks"></a>

## 分块内存池

**Block memory pool (BlockMemPool)**

[实现](include/BHCppHPToolKit/Memory/BlockMemPool.hpp)按 2 的幂次划分容量。构造参数依次为最小块字节数、预分配容量上限、每段页数、是否同步。第二项不会限制更大的请求。默认参数下 1500 字节落入 2048 字节桶。用 `byte_size()` 决定发送长度，避免发送容量中的多余字节。

Capacity classes grow by powers of two. Constructor arguments are minimum bytes, maximum preallocated size, pages per segment and synchronization. Larger allocations remain possible. A 1500-byte request fits a 2048-byte slot. Send only `byte_size()` bytes.

```cpp
#include <BHCppHPToolKit.hpp>
#include <atomic>
#include <cstdint>
#include <future>
#include <string>

BlockMemPool pool(64, 4096, 1, true);
auto bytes = pool.allocate(1500, true);
auto ids = pool.allocateAs<std::uint32_t>(16, true);
ids[0] = 42;
auto moved = std::move(bytes);
if (moved.byte_size() != 1500 || ids.size() != 16) return 1;
```

`true` 表示清零。普通分配可能包含之前的内容。`allocateAs<T>` 接受可平凡复制的类型，参数是元素个数。块只能移动，`data()` 是借用指针，不调用 free 或 delete。先创建池，后创建块，让块先析构。

Pass true to zero the requested bytes. Reused memory may otherwise contain old data. Typed allocations take an element count and require a trivially copyable type. Blocks are move-only. Never free the borrowed `data()` pointer. Destroy all blocks before their pool.

- `BlockMemPool::global()` 用于共享存储或跨线程移交。

  Use `BlockMemPool::global()` for shared storage and thread handoff.

- `BlockMemPool::threadLocal()` 仅用于当前线程，在线程退出前释放所有块和容器。

  With `BlockMemPool::threadLocal()`, keep all blocks and containers on the owning thread and destroy them before it exits.

<a id="objects"></a>

## 分段对象池

**Segmented object pool (SegmentedObjectPool)**

[对象池](include/BHCppHPToolKit/Memory/SegmentedObjectPool.hpp)按类型取得槽位，构造对象，回收时析构并复用槽。通过 CRTP 继承 `PooledObject<Job>` 提供池所需的状态接口。

The pool constructs an object in a type-specific slot. Recycling destroys the object and returns its slot. Deriving from `PooledObject<Job>` supplies the required state hooks.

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

- 单线程使用 `create()/recycle()`。共享同一类型池时统一使用 `atomic_create()/atomic_recycle()`。回收调用 reset 和析构，不要重复回收。

  Use one access mode per pool. Recycling calls reset and destruction. Never recycle twice.

- 显式池用同一实例的 `allocate/deallocate` 或 `atomic_allocate/atomic_deallocate`。不要对这些地址调用单例的 recycle。显式池直接析构对象，不调用 reset。

  Pair each allocation with the same pool instance. Explicit deallocation runs the destructor directly.

- 清空池前先归还所有对象。原子接口持锁执行构造和析构，避免在其中重入同一池。

  Return all objects before clearing. Avoid re-entering a locked pool from constructors or destructors.

<a id="pointers"></a>

## 池化指针

**Pool-backed pointers**

### 独占和标准共享所有权

**Unique and standard shared ownership**

普通类型可直接使用[分段分配工厂](include/BHCppHPToolKit/Memory/SegmentedShared.hpp)。独占指针带专用删除器，可移动。共享工厂用 `std::allocate_shared` 合并控制块与对象，支持标准弱引用。

Use these factories with ordinary types. Unique ownership uses a custom deleter. Shared ownership combines object and control block and supports standard weak pointers.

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

最后一个强引用释放时析构对象。弱引用仍占用控制块，调用 `observer.lock()` 可尝试取得强引用。不要用 `get()` 返回的裸指针重新构造另一个所有者。

The object dies with its last strong owner. A weak pointer retains the control block. Acquire a temporary strong owner with `observer.lock()`. Never construct a fresh owner from `get()`.

### 侵入式引用计数

**Intrusive reference counting**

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

引用计数存在对象内部。已有所有者时才能使用 `shared_from_this()`。单线程可用 `Message::make_shared`，并发分配使用 `atomic_make_shared`。复制增加引用，移动转移引用，reset 释放一个引用。需要弱引用或与标准库互操作时使用上面的标准共享工厂。

The counter lives inside the object. Call `shared_from_this()` only on an owned instance. Use `make_shared` for single-threaded allocation or `atomic_make_shared` for concurrent allocation. Copies retain, moves transfer and reset releases. Prefer the standard factory for weak references or standard library interoperation.

<a id="containers"></a>

## 池化容器

**Pooled containers**

```cpp
PooledHashMap<std::string, int> counts;
counts["ok"] = 1;
PooledLinkedHashList<std::string, int> recent;
recent.insert_or_assign_back("a", 1);
recent.insert_or_assign_back("b", 2);
recent.touch("a");
if (recent.front().first != "a") return 5;
```

`touch` 将已有键移动到头部，适合维护最近使用顺序。缓存需要自行限制条数和字节。跨线程修改同一个容器时可用 `SmartLock::Guard guard(lock)` 保护整个操作。

Use touch to promote a key to the front. Enforce entry and byte limits in the application. Protect compound changes to shared containers with a guard such as `SmartLock::Guard guard(lock)`.

<a id="workers"></a>

## 线程池

**Thread pool (BHGCDController)**

[线程池](include/BHCppHPToolKit/MultiThreadAndMutex/BHSync.hpp)构造时创建工作线程，enqueue 接收可复制的无参任务。示例按值捕获上面的共享指针，使用 future 获取结果和异常。

The controller creates workers on construction. Enqueue a copyable zero-argument task. Capture the shared pointer above by value and return results and exceptions through a future.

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

- 使用正数线程数。先等待任务完成，再销毁控制器。析构会通知线程退出并 join，未执行的任务可能被丢弃。

  Choose a positive worker count. Wait explicitly before destroying the controller. Shutdown joins workers but may discard pending work.

- 不要在任务内销毁所属线程池，避免等待同池中无法获得工作线程的任务。

  Keep the pool alive outside its tasks. Avoid blocking workers on tasks that require those same workers.

- 全局队列默认关闭。若需要，为所有编译单元统一定义 `BH_ENABLE_GLOBAL_QUEUES`，`BH_DISABLE_GLOBAL_QUEUES` 优先。

  Global queues are opt-in. Define the enable macro consistently. The disable macro takes precedence.

## 源码构建与测试

**Source build and tests**

在工具库根目录执行。

Run from the toolkit root.

```sh
cmake -S . -B build -DBHCPPHP_TOOLKIT_TESTS=ON
cmake --build build
ctest --test-dir build --output-on-failure
cmake --install build --prefix "$PWD/install"
```

[MIT 许可证](LICENSE)

[MIT license](LICENSE)
