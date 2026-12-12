#include <BHCppHPToolKit.hpp>
#include <atomic>
#include <cstdint>
#include <future>
#include <string>

struct Job : PooledObject<Job> {
    std::string text;
    explicit Job(std::string s) : text(std::move(s)) {}
    void reset() override { text.clear(); }
};

struct Message : RefCountedPooledObject<Message> {
    int id;
    explicit Message(int n) : id(n) {}
};

int main() {
    // Blocks
    BlockMemPool pool(64, 4096, 1, true);
    auto bytes = pool.allocate(1500, true);
    auto ids = pool.allocateAs<std::uint32_t>(16, true);
    ids[0] = 42;
    auto moved = std::move(bytes);
    if (moved.byte_size() != 1500 || ids.size() != 16) return 1;

    // Slots
    auto* job = Job::atomic_create("parse");
    job->text += " JSON";
    job->atomic_recycle();
    SegmentedObjectPool<Job> local;
    Job* another = local.allocate("flush");
    local.deallocate(another);

    // Ownership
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

    // Intrusive
    PooledSharedPtr<Message> msg = Message::atomic_make_shared(42);
    auto alias = msg->shared_from_this();
    msg.reset();
    if (alias->id != 42) return 4;

    // Containers
    PooledHashMap<std::string, int> counts;
    counts["ok"] = 1;
    PooledLinkedHashList<std::string, int> recent;
    recent.insert_or_assign_back("a", 1);
    recent.insert_or_assign_back("b", 2);
    recent.touch("a");
    if (recent.front().first != "a") return 5;

    // Workers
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
    return 0;
}
