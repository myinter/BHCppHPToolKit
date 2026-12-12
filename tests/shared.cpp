#include <BHCppHPToolKit.hpp>

std::shared_ptr<PooledString> make_message() {
    return make_segmented_shared<PooledString>("hello");
}
