#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <new>
#include <string>
#include <thread>

#include "cache/ArcCache.h"

using cppcache::cache::ArcCache;

TEST_CASE("ARC: reads back inserted and updated values", "[arc]") {
  ArcCache<int, std::string> cache(2);
  cache.put(1, "a");

  std::string value;
  REQUIRE(cache.get(1, value));
  REQUIRE(value == "a");

  cache.put(1, "updated");
  REQUIRE(cache.get(1, value));
  REQUIRE(value == "updated");
}

TEST_CASE("ARC: resident entries never exceed capacity", "[arc]") {
  ArcCache<int, std::string> cache(2);
  std::string value;

  cache.put(1, "one");
  REQUIRE(cache.get(1, value));
  cache.put(2, "two");
  cache.put(3, "three");

  REQUIRE(cache.size() == 2);
  const int hitCount = static_cast<int>(cache.get(1, value)) +
                       static_cast<int>(cache.get(2, value)) +
                       static_cast<int>(cache.get(3, value));
  REQUIRE(hitCount == 2);
}

TEST_CASE("ARC: ghost hits adapt without exceeding capacity", "[arc]") {
  ArcCache<int, std::string> cache(2);
  std::string value;

  cache.put(1, "one");
  REQUIRE(cache.get(1, value));
  cache.put(2, "two");
  cache.put(3, "three");
  REQUIRE_FALSE(cache.get(2, value));

  // A B1 hit replaces the frequent entry and records it in B2.
  cache.put(2, "two-new");
  REQUIRE_FALSE(cache.get(1, value));

  // A B2 hit favors frequent entries and replaces the remaining T1 entry.
  cache.put(1, "one-new");
  REQUIRE_FALSE(cache.get(3, value));
  REQUIRE(cache.get(1, value));
  REQUIRE(value == "one-new");
  REQUIRE(cache.size() == 2);
}

TEST_CASE("ARC: removing a resident leaves room for another value", "[arc]") {
  ArcCache<int, int> cache(2);
  cache.put(1, 10);
  REQUIRE(cache.get(1) == 10);
  cache.put(2, 20);
  cache.put(3, 30); // key 2 moves to B1

  cache.remove(1); // remove from T2
  REQUIRE(cache.get(1) == 0);

  SECTION("An unseen key uses the vacant slot") {
    cache.put(4, 40);
    REQUIRE(cache.get(4) == 40);
  }
  SECTION("A remembered key uses the vacant slot") {
    cache.put(2, 21);
    REQUIRE(cache.get(2) == 21);
  }
  REQUIRE(cache.get(3) == 30);
  REQUIRE(cache.size() == 2);
}

TEST_CASE("ARC: removing a ghost forgets its eviction history", "[arc]") {
  ArcCache<int, int> cache(2);
  cache.put(1, 10);
  REQUIRE(cache.get(1) == 10);
  cache.put(2, 20);
  cache.put(3, 30); // key 2 moves to B1

  SECTION("Removing a B1 key prevents a recent-history hit") {
    cache.remove(2);
    cache.put(2, 21);
    REQUIRE(cache.get(1) == 10);
    REQUIRE(cache.get(3) == 0);
  }
  SECTION("Removing a B2 key prevents a frequent-history hit") {
    cache.put(2, 21); // key 1 moves to B2
    cache.remove(1);
    cache.put(1, 11);
    REQUIRE(cache.get(3) == 30);
    REQUIRE(cache.get(2) == 0);
  }
}

TEST_CASE("ARC: purge resets residents and adaptive behavior", "[arc]") {
  ArcCache<int, int> cache(2);
  cache.put(1, 10);
  REQUIRE(cache.get(1) == 10);
  cache.put(2, 20);
  cache.put(3, 30);
  cache.put(2, 21); // B1 hit raises the T1 target

  cache.purge();
  REQUIRE(cache.size() == 0);
  REQUIRE(cache.get(2) == 0);
  REQUIRE(cache.get(3) == 0);

  cache.put(1, 11);
  REQUIRE(cache.get(1) == 11);
  cache.put(2, 22);
  cache.put(3, 33);
  REQUIRE(cache.get(1) == 11);
  REQUIRE(cache.get(2) == 0);
}

TEST_CASE("ARC: zero capacity stores nothing", "[arc][boundary]") {
  ArcCache<int, int> cache(0);
  cache.put(1, 10);

  int value = 0;
  REQUIRE_FALSE(cache.get(1, value));
  REQUIRE(cache.size() == 0);
}

TEST_CASE("ARC: accepts any integer capacity type", "[arc][boundary]") {
  ArcCache<int, int> fromLong(2L);
  ArcCache<int, int> fromSize(std::size_t{2});
  ArcCache<int, int> fromNegative(-1);

  fromLong.put(1, 10);
  fromSize.put(1, 10);
  fromNegative.put(1, 10);

  int value = 0;
  REQUIRE(fromLong.get(1, value));
  REQUIRE(fromSize.get(1, value));
  REQUIRE_FALSE(fromNegative.get(1, value));
}

TEST_CASE("ARC: concurrent reads and writes preserve capacity",
          "[arc][thread]") {
  ArcCache<int, int> cache(32);
  std::atomic<bool> start{false};

  auto worker = [&](int offset) {
    while (!start.load(std::memory_order_acquire)) {
    }
    for (int i = 0; i < 2000; ++i) {
      const int key = (i + offset) % 64;
      cache.put(key, i);
      int value = 0;
      (void)cache.get(key, value);
    }
  };

  std::thread first(worker, 0);
  std::thread second(worker, 7);
  std::thread third(worker, 13);
  start.store(true, std::memory_order_release);
  first.join();
  second.join();
  third.join();

  REQUIRE(cache.size() <= 32);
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

struct RejectingValue {
  int number{0};

  RejectingValue() = default;
  explicit RejectingValue(int value) : number(value) {}
  RejectingValue(const RejectingValue &) = default;
  RejectingValue &operator=(const RejectingValue &other) {
    if (other.number < 0)
      throw std::bad_alloc();
    number = other.number;
    return *this;
  }
};

} // namespace

template <> struct std::hash<FlakyKey> {
  std::size_t operator()(const FlakyKey &key) const noexcept {
    return std::hash<int>{}(key.id);
  }
};

TEST_CASE("ARC: failed value insertion leaves no resident entry", "[arc]") {
  ArcCache<int, RejectingValue> cache(1);
  REQUIRE_THROWS_AS(cache.put(1, RejectingValue(-1)), std::bad_alloc);

  RejectingValue value;
  REQUIRE_FALSE(cache.get(1, value));
  REQUIRE(cache.size() == 0);

  cache.put(1, RejectingValue(10));
  REQUIRE(cache.get(1, value));
  REQUIRE(value.number == 10);
  REQUIRE(cache.size() == 1);
}

TEST_CASE("ARC: moving a T2 key to the front survives a throwing key copy",
          "[arc]") {
  ArcCache<FlakyKey, int> cache(4);
  cache.put(FlakyKey(1), 1);
  cache.put(FlakyKey(2), 2);

  int value = 0;
  REQUIRE(cache.get(FlakyKey(1), value)); // key 1 moves to T2

  FlakyKey::copiesUntilThrow = 1;
  REQUIRE_NOTHROW(cache.get(FlakyKey(1), value));
  FlakyKey::copiesUntilThrow = 0;

  REQUIRE(cache.get(FlakyKey(1), value));
  REQUIRE(value == 1);
}

TEST_CASE("ARC: promotion to T2 keeps the entry when a key copy throws",
          "[arc]") {
  ArcCache<FlakyKey, int> cache(4);
  cache.put(FlakyKey(1), 1);

  int value = 0;
  FlakyKey::copiesUntilThrow = 1;
  try {
    (void)cache.get(FlakyKey(1), value);
  } catch (const std::bad_alloc &) {
  }
  FlakyKey::copiesUntilThrow = 0;

  REQUIRE(cache.get(FlakyKey(1), value));
  REQUIRE(value == 1);
  REQUIRE(cache.get(FlakyKey(1), value));
}

TEST_CASE("ARC: get accepts the same variable as key and output",
          "[arc][boundary]") {
  ArcCache<std::string, std::string> cache(4);
  cache.put("a", "b");

  std::string key = "a";
  REQUIRE(cache.get(key, key));
  REQUIRE(key == "b");

  std::string value;
  REQUIRE(cache.get("a", value));
  REQUIRE(value == "b");
  REQUIRE_FALSE(cache.get("b", value));
}
