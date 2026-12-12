#include <BHCppHPToolKit.hpp>

std::shared_ptr<PooledString> make_message();

int main() {
    auto value = make_message();
    if (value->view() != "hello") return 1;
    std::weak_ptr<PooledString> weak = value;
    std::thread worker([owned = std::move(value)]() mutable { owned.reset(); });
    worker.join();
    if (!weak.expired()) return 2;
    weak.reset();
    SmartLock lock;
    int count = 0;
    auto increment = [&] {
        for (int i = 0; i < 10000; ++i) {
            SmartLock::Guard guard(lock);
            ++count;
        }
    };
    std::thread other(increment);
    increment();
    other.join();
    return count == 20000 ? 0 : 3;
}
