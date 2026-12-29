// This executable alone replaces array allocation. Fail one segment allocation
// after the source and destination have already been constructed.
#include <BHCppHPToolKit/HPContainer/PooledBuffer.hpp>
#include <cstdlib>
#include <new>
#include <string>

static thread_local bool failLargeArray = false;

void* operator new[](std::size_t n) {
    if (failLargeArray && n >= 1024 * 1024) {
        failLargeArray = false;
        throw std::bad_alloc();
    }
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

int main() {
    BlockMemPool pool(64, 4096, 1, false);
    PooledBuffer buf(pool);
    buf.assign("original");
    const auto ptr = buf.data();
    const auto cap = buf.capacity();
    std::string large(1024 * 1024, 'x');
    failLargeArray = true;
    try {
        buf.assign(large);
        return 1;
    } catch (const std::bad_alloc&) {
        if (failLargeArray || buf.data() != ptr || buf.capacity() != cap ||
            buf.view() != "original") return 2;
    }
    buf.assign(large);
    return buf.view() == large ? 0 : 3;
}
