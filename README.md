# BHCppHPToolKit

面向 C++20 服务、缓存和任务队列的纯头文件工具库。适合频繁创建短生命周期对象、反复申请网络缓冲区的场景。

A header-only C++20 toolkit for servers, caches and task queues that frequently allocate short-lived objects or network buffers.

- **复用内存。** 分段对象池按类型复用槽位，分块内存池按容量复用缓冲区。临时数据可使用线程本地池。

  **Reuse memory.** Segmented pools reuse slots by type. Block pools reuse buffers by capacity. Thread-local pools handle temporary data.

- **明确所有权。** 池化工厂支持独占、共享和弱引用，普通类型无需继承基类。

  **Express ownership.** Pool-backed factories support unique, shared and weak ownership without requiring a base class.

- **组织并发任务。** 使用线程池提交任务，配合智能锁和池化容器管理共享数据。

  **Schedule work.** Submit jobs to a worker pool and use lock guards to protect shared pooled containers.

## 快速开始

**Quick start**

需要 CMake 3.20+、C++20 编译器和已初始化的 vcpkg。将 `VCPKG_ROOT` 指向 vcpkg 根目录。在空目录中保存以下三个文件。

Use CMake 3.20+, a C++20 compiler and a bootstrapped vcpkg. Set `VCPKG_ROOT` to its root and save these three files in an empty directory.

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

`main.cpp`

```cpp
#include <BHCppHPToolKit.hpp>
#include <iostream>
#include <string>

int main() {
    auto buffer = BlockMemPool::global().allocate(1500, true);
    auto job = make_segmented_unique<std::string>("upload");
    auto size = make_segmented_shared<std::size_t>(buffer.byte_size());
    std::cout << *job << ": " << *size << " bytes\n";
}
```

## 通过 vcpkg Overlay Ports 构建

**Build with vcpkg Overlay Ports**

```sh
git clone --depth 1 https://github.com/myinter/BHCppHPToolKit.git
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" \
  -DVCPKG_OVERLAY_PORTS="$PWD/BHCppHPToolKit/ports"
cmake --build build --config Release
./build/demo
```

输出为 `upload: 1500 bytes`。块和智能指针离开作用域时自动归还资源。池化指针管理生命周期，共享数据的并发写入仍需同步。

The program prints `upload: 1500 bytes`. The buffer and smart pointers release their resources on scope exit. Synchronize concurrent writes to shared data separately.

[对象池](GUIDE.md#objects) · [内存块](GUIDE.md#blocks) · [池化指针](GUIDE.md#pointers) · [线程池](GUIDE.md#workers) · [完整示例](examples/find_package/pools.cpp) · [MIT 许可](LICENSE)

[Object pools](GUIDE.md#objects) · [Blocks](GUIDE.md#blocks) · [Pointers](GUIDE.md#pointers) · [Workers](GUIDE.md#workers) · [Full example](examples/find_package/pools.cpp) · [MIT license](LICENSE)
