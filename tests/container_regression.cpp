#define BH_DISABLE_GLOBAL_QUEUES
#include <BHCppHPToolKit.hpp>
#include <array>
#include <iostream>
#include <memory>
#include <string>

namespace {
void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

struct InjectedFailure {};
struct Key {
    int id;
    static inline int copiesUntilFailure = 0;
    static inline int live = 0;

    explicit Key(int i) : id(i) { ++live; }
    Key(Key&& other) noexcept : id(other.id) { ++live; }
    Key(const Key& other) : id(other.id) {
        if (copiesUntilFailure && --copiesUntilFailure == 0) throw InjectedFailure{};
        ++live;
    }
    ~Key() { --live; }
    bool operator==(const Key& other) const noexcept { return id == other.id; }
};

// 所有键从最后一个桶开始探测，覆盖冲突、绕回和删除留下的空位。
struct Collision {
    size_t operator()(const Key&) const noexcept { return size_t(-1); }
};

template<class Value>
void rehashRollback() {
    using Map = PooledHashMap<Key, Value, Collision>;
    Map table;
    table.reserve(12);
    std::array<int*, 11> addresses{};
    for (int i = 0; i < 11; ++i) {
        if constexpr (std::is_copy_constructible_v<Value>) {
            table.try_emplace(Key(i), std::to_string(i));
        } else {
            table.try_emplace(Key(i), std::make_unique<int>(i));
            addresses[i] = table.at(Key(i)).get();
        }
    }
    table.erase(Key(4));
    auto verify = [&] {
        check(table.size() == 10 && !table.contains(Key(4)), "rehash changed membership");
        for (int i = 0; i < 11; ++i) {
            if (i == 4) continue;
            const auto& value = table.at(Key(i));
            if constexpr (std::is_copy_constructible_v<Value>) {
                check(value.view() == std::to_string(i), "rehash changed string");
            } else {
                check(value && value.get() == addresses[i] && *value == i, "rehash lost ownership");
            }
        }
        check(Key::live == 10, "temporary keys leaked");
    };

    const auto buckets = table.bucket_count();
    for (int position = 1; position <= 10; ++position) {
        Key::copiesUntilFailure = position;
        try {
            table.rehash(128);
            throw std::runtime_error("key copy failure not reached");
        } catch (const InjectedFailure&) {}
        check(table.bucket_count() == buckets, "failed rehash committed");
        verify();
    }
    table.rehash(128);
    verify();
    table.rehash(1);
    verify();
}

struct Item {
    static inline int movesUntilFailure = 0;
    static inline int live = 0;
    int id;
    explicit Item(int n) : id(n) { ++live; }
    Item(Item&& other) : id(other.id) {
        if (movesUntilFailure && --movesUntilFailure == 0) throw InjectedFailure{};
        ++live;
    }
    Item& operator=(Item&& other) noexcept(false) {
        id = other.id;
        return *this;
    }
    ~Item() { --live; }
};

// 仅移动且移动可能抛异常时只要求基本保证，不要求已移动的值恢复。
void throwingMoveFallback() {
    PooledHashMap<int, Item> table;
    table.reserve(8);
    for (int i = 0; i < 6; ++i) table.try_emplace(i, i);
    Item::movesUntilFailure = 3;
    try {
        table.rehash(128);
        throw std::runtime_error("throwing move fallback not reached");
    } catch (const InjectedFailure&) {}
    check(table.size() == 6 && Item::live == 6, "fallback leaked items");
    for (int i = 0; i < 6; ++i) check(table.contains(i), "fallback lost key");
    table.clear();
    check(Item::live == 0, "fallback clear failed");
    table.try_emplace(7, 42);
    check(table.at(7).id == 42, "fallback reuse failed");
}

void overwriteRollback(bool push) {
    RWRingQueue<Item> queue(1, true, false);
    const int capacity = static_cast<int>(queue.capacity());
    for (int i = 0; i < capacity + 3; ++i) queue.emplace(i);
    // try_push 先移动到临时对象，随后才移动到原槽位。
    Item::movesUntilFailure = push ? 2 : 1;
    try {
        if (push) queue.try_push(Item(-1));
        else queue.emplace(-1);
        throw std::runtime_error("slot failure not reached");
    } catch (const InjectedFailure&) {}
    check(queue.size() == size_t(capacity - 1) && Item::live == capacity - 1,
          "queue count differs from live objects");
    queue.emplace(-2);
    Item out(0);
    for (int i = 4; i < capacity + 3; ++i) {
        check(queue.try_pop(out) && out.id == i, "queue order changed");
    }
    check(queue.try_pop(out) && out.id == -2 && queue.empty(), "queue reuse failed");
}

void resizeAlias() {
    for (size_t source : {0, 5, 9}) {
        PooledVector<PooledString> values;
        for (int i = 0; i < 10; ++i) values.emplace_back(std::to_string(i));
        const auto count = values.capacity() * 3 + 1;
        values.resize(count, values[source]);
        check(values.size() == count, "resize count");
        for (size_t i = 0; i < count; ++i) {
            check(values[i].view() == std::to_string(i < 10 ? i : source), "resize alias");
        }
    }
}
}

int main() try {
    rehashRollback<PooledString>();
    check(Key::live == 0, "string map key leak");
    rehashRollback<std::unique_ptr<int>>();
    check(Key::live == 0, "move-only map key leak");
    throwingMoveFallback();
    check(Item::live == 0, "fallback destruction failed");
    for (bool push : {false, true}) {
        overwriteRollback(push);
        check(Item::live == 0, "queue item leak");
    }
    resizeAlias();
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
