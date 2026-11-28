#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <new>
#include <string>
#include <thread>

#include "cache/LfuCache.h"

using cppcache::cache::LfuCache;
using cppcache::cache::ShardedLfuCache;

TEST_CASE("LFU: put/get basic works", "[lfu]") {
  LfuCache<int, std::string> cache(3);

  cache.put(1, "a");
  cache.put(2, "b");

  std::string v;
  REQUIRE(cache.get(1, v));
  REQUIRE(v == "a");

  REQUIRE(cache.get(2, v));
  REQUIRE(v == "b");

  REQUIRE_FALSE(cache.get(3, v));
}

TEST_CASE("LFU: put overwrites value and key remains present", "[lfu]") {
  LfuCache<int, std::string> cache(2);

  cache.put(1, "a");
  cache.put(1, "a2");

  std::string v;
  REQUIRE(cache.get(1, v));
  REQUIRE(v == "a2");
}

TEST_CASE("LFU: eviction removes least-frequent key", "[lfu]") {
  LfuCache<int, std::string> cache(2);

  cache.put(1, "a");
  cache.put(2, "b");

  // Raise the frequency of key 1.
  REQUIRE(cache.get(1) == "a"); // key 1 now has frequency 2

  // Inserting a new key evicts the lowest-frequency entry, key 2.
  cache.put(3, "c");

  std::string v;
  REQUIRE(cache.get(1, v));
  REQUIRE(v == "a");

  REQUIRE_FALSE(cache.get(2, v));
  REQUIRE(cache.get(3, v));
  REQUIRE(v == "c");
}

TEST_CASE("LFU: eviction tie-breaker within same frequency evicts "
          "oldest-in-that-freq-list",
          "[lfu]") {
  // Within one frequency, the key that reached that frequency first is
  // evicted first.
  LfuCache<int, std::string> cache(2);

  cache.put(1, "a");
  cache.put(2, "b");

  // Both have frequency 1; 1 got there first, so inserting 3 evicts it.
  cache.put(3, "c");

  std::string v;
  REQUIRE_FALSE(cache.get(1, v));
  REQUIRE(cache.get(2, v));
  REQUIRE(v == "b");
  REQUIRE(cache.get(3, v));
  REQUIRE(v == "c");
}

TEST_CASE("LFU: removing the coldest key preserves subsequent eviction",
          "[lfu]") {
  LfuCache<int, std::string> cache(2);
  cache.put(1, "hot");
  cache.put(2, "cold");
  REQUIRE(cache.get(1) == "hot");

  cache.remove(2);
  cache.remove(2);
  std::string value;
  REQUIRE_FALSE(cache.get(2, value));

  cache.put(3, "next");
  cache.put(4, "newest");
  REQUIRE_FALSE(cache.get(3, value));
  REQUIRE(cache.get(1) == "hot");
  REQUIRE(cache.get(4) == "newest");
}

TEST_CASE("LFU: capacity 0 does nothing", "[lfu]") {
  LfuCache<int, int> cache(0);

  cache.put(1, 10);
  int v = 0;
  REQUIRE_FALSE(cache.get(1, v));
  REQUIRE(cache.get(1) == 0); // a miss returns a default-constructed value
}

TEST_CASE("LFU: purge clears all entries", "[lfu]") {
  LfuCache<int, std::string> cache(3);

  cache.put(1, "a");
  cache.put(2, "b");
  cache.put(3, "c");

  cache.purge();

  std::string v;
  REQUIRE_FALSE(cache.get(1, v));
  REQUIRE_FALSE(cache.get(2, v));
  REQUIRE_FALSE(cache.get(3, v));
}

TEST_CASE("LFU: aging preserves a valid eviction frequency", "[lfu][aging]") {
  LfuCache<int, std::string> cache(1, 300);
  cache.put(1, "hot");

  for (int i = 0; i < 301; ++i)
    REQUIRE(cache.get(1) == "hot");

  cache.put(2, "new");
  std::string value;
  REQUIRE_FALSE(cache.get(1, value));
  REQUIRE(cache.get(2, value));
  REQUIRE(value == "new");
}

TEST_CASE("LFU: negative capacity stores nothing", "[lfu][boundary]") {
  LfuCache<int, int> cache(-1);
  cache.put(1, 10);

  int value = 0;
  REQUIRE_FALSE(cache.get(1, value));
}

TEST_CASE("LFU: accepts long and std::size_t capacities", "[lfu][boundary]") {
  LfuCache<int, int> fromLong(2L);
  LfuCache<int, int> fromSize(std::size_t{2}, 100);

  fromLong.put(1, 10);
  fromSize.put(1, 10);

  int value = 0;
  REQUIRE(fromLong.get(1, value));
  REQUIRE(fromSize.get(1, value));
}

TEST_CASE("Sharded LFU: basic put/get works across shards", "[sharded-lfu]") {
  // Two shards of capacity 5 each.
  ShardedLfuCache<int, std::string> cache(/*capacity*/ 10, /*shardCount*/ 2,
                                          /*maxAverageNum*/ 1000);

  for (int i = 1; i <= 8; ++i) {
    cache.put(i, "v" + std::to_string(i));
  }

  for (int i = 1; i <= 8; ++i) {
    std::string v;
    REQUIRE(cache.get(i, v));
    REQUIRE(v == "v" + std::to_string(i));
  }
}

TEST_CASE("LFU: concurrent smoke test (no crash, values readable)",
          "[lfu][thread]") {
  LfuCache<int, int> cache(50);

  std::atomic<bool> start{false};
  auto writer = [&] {
    while (!start.load(std::memory_order_acquire)) {
    }
    for (int i = 0; i < 2000; ++i) {
      cache.put(i % 100, i);
    }
  };

  auto reader = [&] {
    while (!start.load(std::memory_order_acquire)) {
    }
    int out = 0;
    for (int i = 0; i < 2000; ++i) {
      (void)cache.get(i % 100, out);
    }
  };

  std::thread t1(writer), t2(writer), t3(reader), t4(reader);
  start.store(true, std::memory_order_release);

  t1.join();
  t2.join();
  t3.join();
  t4.join();

  cache.put(1000, 42);
  int value = 0;
  REQUIRE(cache.get(1000, value));
  REQUIRE(value == 42);
}

namespace {

// Key whose copy constructor throws on the Nth copy after being armed.
struct FlakyKey {
  int id{0};
  static inline int copiesUntilThrow = 0; // 0 = never throw

  FlakyKey() = default;
  explicit FlakyKey(int value) : id(value) {}
  FlakyKey(const FlakyKey &other) : id(other.id) {
    if (copiesUntilThrow > 0 && --copiesUntilThrow == 0)
      throw std::bad_alloc();
  }
  FlakyKey &operator=(const FlakyKey &) = default;
  bool operator==(const FlakyKey &other) const { return id == other.id; }
};

} // namespace

template <> struct std::hash<FlakyKey> {
  std::size_t operator()(const FlakyKey &key) const noexcept {
    return std::hash<int>{}(key.id);
  }
};

TEST_CASE("LFU: failed value insertion does not obstruct later eviction",
          "[lfu]") {
  LfuCache<int, FlakyKey> cache(1);
  FlakyKey::copiesUntilThrow = 1;
  REQUIRE_THROWS_AS(cache.put(1, FlakyKey(10)), std::bad_alloc);

  cache.put(2, FlakyKey(20));
  cache.put(3, FlakyKey(30));

  FlakyKey value;
  REQUIRE_FALSE(cache.get(1, value));
  REQUIRE_FALSE(cache.get(2, value));
  REQUIRE(cache.get(3, value));
  REQUIRE(value.id == 30);
}

TEST_CASE("LFU: failed aging leaves every entry usable", "[lfu][aging]") {
  LfuCache<FlakyKey, int> cache(2, 1);
  cache.put(FlakyKey(1), 10);
  cache.put(FlakyKey(2), 20);

  int value = 0;
  REQUIRE(cache.get(FlakyKey(1), value));
  FlakyKey::copiesUntilThrow = 2;
  REQUIRE_THROWS_AS(cache.get(FlakyKey(1), value), std::bad_alloc);

  REQUIRE(cache.get(FlakyKey(2), value));
  REQUIRE(value == 20);
  REQUIRE(cache.get(FlakyKey(1), value));
  REQUIRE(value == 10);
}

TEST_CASE("LFU: promotion does not copy the key and stays consistent",
          "[lfu]") {
  LfuCache<FlakyKey, int> cache(4);
  cache.put(FlakyKey(1), 1);

  int value = 0;
  FlakyKey::copiesUntilThrow = 1;
  REQUIRE_NOTHROW(cache.get(FlakyKey(1), value));
  FlakyKey::copiesUntilThrow = 0;

  REQUIRE(cache.get(FlakyKey(1), value));
  REQUIRE(value == 1);
}
