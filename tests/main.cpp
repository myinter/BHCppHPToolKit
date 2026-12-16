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
    AtomicSemaphore done;
    if (done.try_acquire() || done.try_acquire(0)) return 4;
    done.release(2);
    if (!done.try_acquire(2) || done.try_acquire()) return 5;
    std::atomic<int> completed{0};
    BHGCD::BHGCDController pool(2);
    for (int i = 0; i < 64; ++i) pool.enqueue([&] { ++completed; });
    pool.enqueueBarrier([&] {
        if (completed == 64) done.release();
    });
    if (!done.try_acquire_for(std::chrono::seconds(5))) return 6;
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
