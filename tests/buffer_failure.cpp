// Fail one OS mapping after the source and destination have been constructed.
#define BH_POOL_TEST_ALLOC_FAILURE 1
#include <BHCppHPToolKit/HPContainer/PooledBuffer.hpp>
#include <cstdlib>
#include <new>
#include <string>

int main() {
    BlockMemPool pool(64, 4096, 1, false);
    PooledBuffer buf(pool);
    buf.assign("original");
    const auto ptr = buf.data();
    const auto cap = buf.capacity();
    std::string large(1024 * 1024, 'x');
    using Allocator = bh_pool::detail::OSPageAllocator;
    Allocator::failMappingAtLeast = 1024 * 1024;
    try {
        buf.assign(large);
        return 1;
    } catch (const std::bad_alloc&) {
        if (Allocator::failMappingAtLeast || buf.data() != ptr || buf.capacity() != cap ||
            buf.view() != "original") return 2;
    }
    buf.assign(large);
    return buf.view() == large ? 0 : 3;
}
