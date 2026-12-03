#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <functional>
#include <memory>
#include <new>
#include <random>
#include <string>
#include <type_traits>

#include "cache/KCachePolicies.h"
#include "cache/LruCache.h"
#include "cache/ShardedCache.h"
#include "cache_test_support.h"

using cppcache::cache::ICachePolicy;
using cppcache::cache::LruCache;
using cache_test::FlakyKey;
using cache_test::ScopedCopyFailure;
using cppcache::cache::LruKCache;
using cppcache::cache::ShardedLruCache;

TEST_CASE("LRU: put/get basic hit-miss", "[lru]") {
  LruCache<int, std::string> cache(2);

  std::string out;
  REQUIRE_FALSE(cache.get(1, out));

  cache.put(1, "a");
  REQUIRE(cache.get(1, out));
  REQUIRE(out == "a");

  cache.put(2, "b");
  REQUIRE(cache.get(2, out));
  REQUIRE(out == "b");
}

TEST_CASE("LRU: eviction removes least recently used (get refreshes recency)",
          "[lru]") {
  LruCache<int, std::string> cache(2);

  cache.put(1, "a");
  cache.put(2, "b");

  // get(1) => 2 becomes LRU
  std::string out;
  REQUIRE(cache.get(1, out));
  REQUIRE(out == "a");

  cache.put(3, "c"); // should evict key=2

  REQUIRE_FALSE(cache.get(2, out));
  REQUIRE(cache.get(1, out));
  REQUIRE(out == "a");
  REQUIRE(cache.get(3, out));
  REQUIRE(out == "c");
}

TEST_CASE("LRU: put existing key updates value and refreshes recency",
          "[lru]") {
  LruCache<int, std::string> cache(2);

  cache.put(1, "a");
  cache.put(2, "b");

  // update key=1 => key=2 becomes LRU
  cache.put(1, "a2");

  cache.put(3, "c"); // should evict key=2

  std::string out;
  REQUIRE_FALSE(cache.get(2, out));
  REQUIRE(cache.get(1, out));
  REQUIRE(out == "a2");
  REQUIRE(cache.get(3, out));
  REQUIRE(out == "c");
}

TEST_CASE("LRU: capacity 1 always keeps most recent", "[lru]") {
  LruCache<int, std::string> cache(1);

  cache.put(1, "a");
  cache.put(2, "b"); // evict 1

  std::string out;
  REQUIRE_FALSE(cache.get(1, out));
  REQUIRE(cache.get(2, out));
  REQUIRE(out == "b");

  // access 2, then insert 3 => evict 2 anyway because cap=1
  REQUIRE(cache.get(2, out));
  cache.put(3, "c");

  REQUIRE_FALSE(cache.get(2, out));
  REQUIRE(cache.get(3, out));
  REQUIRE(out == "c");
}

TEST_CASE("LRU: zero capacity stores nothing", "[lru]") {
  LruCache<int, std::string> cache(0);

  cache.put(1, "a");

  std::string out;
  REQUIRE_FALSE(cache.get(1, out));

  // A miss through get(key) yields a default-constructed value.
  REQUIRE(cache.get(1).empty());
}

TEST_CASE("LRU: accepts any integer capacity type", "[lru][boundary]") {
  LruCache<int, int> fromLong(2L);
  LruCache<int, int> fromSize(std::size_t{2});
  LruCache<int, int> fromNegative(-1);

  fromLong.put(1, 10);
  fromSize.put(1, 10);
  fromNegative.put(1, 10);

  int value = 0;
  REQUIRE(fromLong.get(1, value));
  REQUIRE(fromSize.get(1, value));
  REQUIRE_FALSE(fromNegative.get(1, value));
}

TEST_CASE(
    "LRU: destroying and purging a large cache does not overflow the stack",
    "[lru][regression]") {
  constexpr int entryCount = 1'000'000;
  {
    LruCache<int, int> cache(entryCount);
    for (int key = 0; key < entryCount; ++key)
      cache.put(key, key);

    cache.purge();
    int value = 0;
    REQUIRE_FALSE(cache.get(0, value));

    for (int key = 0; key < entryCount; ++key)
      cache.put(key, key);
  }
  SUCCEED();
}

TEST_CASE("LRU: random workload smoke test", "[lru][smoke]") {
  const int CAP = 50;
  const int OPS = 20000;
  const int KEY_RANGE = 500;

  LruCache<int, std::string> cache(CAP);

  std::mt19937 gen(123);
  int hits = 0, gets = 0;

  for (int i = 0; i < OPS; ++i) {
    const int key = static_cast<int>(gen() % KEY_RANGE);
    const bool isPut = (gen() % 100) < 30;

    if (isPut) {
      cache.put(key, "v" + std::to_string(key));
    } else {
      std::string out;
      ++gets;
      if (cache.get(key, out))
        ++hits;
    }
  }

  REQUIRE(gets > 0);
  REQUIRE(hits > 0);
}

TEST_CASE("LRU-K: get misses until the admission threshold is reached",
          "[lruk]") {
  LruKCache<int, std::string> cache(2, 10, 3);

  cache.put(1, "a");

  // put is the first access, so the second get reaches the threshold.
  REQUIRE(cache.get(1).empty());
  REQUIRE(cache.get(1) == "a");

  // Now served from the main cache.
  REQUIRE(cache.get(1) == "a");
}

TEST_CASE("LRU-K: key never put cannot be promoted (returns default value)",
          "[lruk]") {
  LruKCache<int, std::string> cache(2, 10, 2);

  // get never creates history entries, so there is no value to admit.
  REQUIRE(cache.get(42).empty());
  REQUIRE(cache.get(42).empty());
}

TEST_CASE("LRU-K: promotion triggers main cache eviction by LRU order",
          "[lruk]") {
  LruKCache<int, std::string> cache(2, 10, 2);

  cache.put(1, "a");
  REQUIRE(cache.get(1) == "a");
  cache.put(2, "b");
  REQUIRE(cache.get(2) == "b");

  REQUIRE(cache.get(1) == "a"); // Refresh key 1 after admitting key 2.
  cache.put(3, "c");
  REQUIRE(cache.get(3) == "c");

  REQUIRE(cache.get(2).empty());
  REQUIRE(cache.get(1) == "a");
  REQUIRE(cache.get(3) == "c");
}

TEST_CASE("LRU-K: polymorphic get uses history promotion", "[lruk]") {
  LruKCache<int, std::string> cache(2, 10, 2);
  ICachePolicy<int, std::string> *policy = &cache;

  policy->put(1, "a");
  std::string value;
  REQUIRE(policy->get(1, value));
  REQUIRE(value == "a");
  REQUIRE(policy->get(1, value));
}

TEST_CASE("LRU-K: evicted history does not retain stale values", "[lruk]") {
  LruKCache<int, std::string> cache(2, 1, 2);
  cache.put(1, "a");
  cache.put(2, "b");

  std::string value;
  REQUIRE_FALSE(cache.get(1, value));
}

TEST_CASE("LRU-K: reading absent keys does not evict pending history",
          "[lruk]") {
  LruKCache<int, std::string> cache(4, 2, 2);
  cache.put(1, "one");

  std::string value;
  REQUIRE_FALSE(cache.get(100, value));
  REQUIRE_FALSE(cache.get(200, value));

  REQUIRE(cache.get(1, value));
  REQUIRE(value == "one");
}

TEST_CASE("LRU-K: zero history capacity falls back to direct admission",
          "[lruk][boundary]") {
  LruKCache<int, std::string> cache(2, 0, 3);
  cache.put(1, "a");

  std::string value;
  REQUIRE(cache.get(1, value));
  REQUIRE(value == "a");
}

TEST_CASE("LRU-K: non-positive main capacity disables history",
          "[lruk][boundary]") {
  for (int capacity : {0, -1}) {
    LruKCache<int, int> cache(capacity, 10, 2);
    cache.put(1, 10);

    int value = 0;
    REQUIRE_FALSE(cache.get(1, value));
    REQUIRE(value == 0);
    REQUIRE(cache.get(1) == 0);
  }
}

TEST_CASE("LRU-K: put on a cached key updates the value in place", "[lruk]") {
  LruKCache<int, std::string> cache(2, 10, 2);
  cache.put(1, "a");
  REQUIRE(cache.get(1) == "a");

  cache.put(1, "b");
  REQUIRE(cache.get(1) == "b");
}

TEST_CASE("LRU-K: polymorphic remove and purge clear history", "[lruk]") {
  LruKCache<int, std::string> cache(2, 10, 2);
  LruCache<int, std::string> *base = &cache;

  cache.put(1, "one");
  base->remove(1);
  std::string value;
  REQUIRE_FALSE(cache.get(1, value));

  cache.put(2, "two");
  base->purge();
  REQUIRE_FALSE(cache.get(2, value));
}

TEST_CASE("Sharded LRU: basic put/get works", "[sharded-lru]") {
  ShardedLruCache<int, std::string> cache(/*capacity*/ 4, /*shardCount*/ 2);

  cache.put(1, "a");
  cache.put(2, "b");

  std::string out;
  REQUIRE(cache.get(1, out));
  REQUIRE(out == "a");
  REQUIRE(cache.get(2, out));
  REQUIRE(out == "b");

  // The get(key) overload.
  REQUIRE(cache.get(1) == "a");
  REQUIRE(cache.get(999).empty());
}

TEST_CASE("Sharded LRU: eviction happens within shard (shardCount=1)",
          "[sharded-lru]") {
  // A single shard behaves like a plain LRU.
  ShardedLruCache<int, std::string> cache(/*capacity*/ 2, /*shardCount*/ 1);

  cache.put(1, "a");
  cache.put(2, "b");

  // Touching 1 makes 2 the least recently used.
  std::string out;
  REQUIRE(cache.get(1, out));
  REQUIRE(out == "a");

  cache.put(3, "c"); // evicts 2

  REQUIRE_FALSE(cache.get(2, out));
  REQUIRE(cache.get(1, out));
  REQUIRE(out == "a");
  REQUIRE(cache.get(3, out));
  REQUIRE(out == "c");
}

TEST_CASE("Sharded LRU: non-positive shard count has a safe fallback",
          "[sharded-lru][boundary]") {
  ShardedLruCache<int, std::string> cache(2, 0);
  cache.put(1, "a");

  std::string value;
  REQUIRE(cache.get(1, value));
  REQUIRE(value == "a");
}

namespace {

struct ShardKey {
  std::size_t value;
  bool operator==(const ShardKey &) const = default;
};

} // namespace

template <> struct std::hash<ShardKey> {
  std::size_t operator()(const ShardKey &key) const noexcept { return key.value; }
};

namespace {

template <typename Policy> void checkShardedPolicy(const char *name) {
  CAPTURE(name);
  cppcache::cache::ShardedCache<ShardKey, int, Policy> cache(
      5, 2, [](std::size_t capacity) {
        if constexpr (std::is_constructible_v<Policy, std::size_t>)
          return std::make_unique<Policy>(capacity);
        else
          return std::make_unique<Policy>(capacity, capacity, 2);
      });
  const auto admit = [&](std::size_t key, int value) {
    cache.put({key}, value);
    REQUIRE(cache.get({key}) == value);
  };

  // The even shard gets three slots and the odd shard gets two.
  admit(2, 20);
  admit(4, 40);
  admit(6, 60);
  admit(1, 10);
  admit(3, 30);
  REQUIRE(cache.get({1}) == 10);
  admit(5, 50);
  CHECK(cache.get({3}) == 0);
  CHECK(cache.get({2}) == 20);
  CHECK(cache.get({4}) == 40);
  CHECK(cache.get({6}) == 60);

  cache.remove({1});
  CHECK(cache.get({1}) == 0);
  CHECK(cache.get({5}) == 50);
  cache.put({7}, 70);
  cache.remove({7});
  CHECK(cache.get({7}) == 0);
  cache.put({7}, 70);
  cache.purge();
  for (const std::size_t key : {2, 4, 5, 6, 7})
    CHECK(cache.get({key}) == 0);
}

} // namespace

TEST_CASE("Sharded cache isolates eviction and invalidation",
          "[cache][sharding]") {
  checkShardedPolicy<LruCache<ShardKey, int>>("LRU");
  checkShardedPolicy<cppcache::cache::LfuCache<ShardKey, int>>("LFU");
  checkShardedPolicy<cppcache::cache::ArcCache<ShardKey, int>>("ARC");
  checkShardedPolicy<LruKCache<ShardKey, int>>("LRU-K");
  checkShardedPolicy<cppcache::cache::LfuKCache<ShardKey, int>>("LFU-K");
  checkShardedPolicy<cppcache::cache::ArcKCache<ShardKey, int>>("ARC-K");
}

TEST_CASE("LRU: failed insertion leaves no orphan list node", "[lru]") {
  LruCache<FlakyKey, int> cache(1);

  // The list insert copies the key once, the index insert a second time.
  {
    const ScopedCopyFailure failCopy(2);
    REQUIRE_THROWS_AS(cache.put(FlakyKey(1), 1), std::bad_alloc);
  }

  cache.put(FlakyKey(2), 2);
  cache.put(FlakyKey(3), 3);

  int value = 0;
  REQUIRE_FALSE(cache.get(FlakyKey(2), value));
  REQUIRE(cache.get(FlakyKey(3), value));
  REQUIRE(value == 3);
}

TEST_CASE("LRU-K: get accepts the same variable as key and output",
          "[lruk][boundary]") {
  LruKCache<std::string, std::string> cache(4, 8, 2);
  cache.put("a", "b");

  std::string key = "a";
  REQUIRE(cache.get(key, key)); // second access admits "a"
  REQUIRE(key == "b");

  std::string value;
  REQUIRE(cache.get("a", value));
  REQUIRE(value == "b");
  REQUIRE_FALSE(cache.get("b", value)); // "b" was never put
}
