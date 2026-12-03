#pragma once

#include "cache/ICachePolicy.h"
#include "cache/internal/Sharding.h"

#include <cstddef>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

namespace cppcache::cache {

// Partitions capacity across independent policy instances. Each key always
// uses the same shard, whose policy controls eviction and synchronization.
template <typename Key, typename Value, typename Policy>
class ShardedCache : public ICachePolicy<Key, Value> {
public:
  // A non-positive shard count selects the hardware concurrency.
  ShardedCache(std::size_t capacity, int shardCount)
      : ShardedCache(capacity, shardCount, [](std::size_t localCapacity) {
          return std::make_unique<Policy>(localCapacity);
        }) {}

  // The factory receives the shard's share of the total capacity. It can
  // configure policy-specific options such as an admission history size.
  template <typename MakePolicy>
  ShardedCache(std::size_t capacity, int shardCount, MakePolicy &&makePolicy) {
    const auto count = internal::resolveShardCount(capacity, shardCount);
    shards_.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
      auto shard = makePolicy(internal::shardCapacity(capacity, count, index));
      if (!shard)
        throw std::invalid_argument("shard policy must not be null");
      shards_.push_back(std::move(shard));
    }
  }

  void put(const Key &key, const Value &value) override {
    shardFor(key).put(key, value);
  }

  bool get(const Key &key, Value &value) override {
    return shardFor(key).get(key, value);
  }

  Value get(const Key &key) override {
    Value value{};
    (void)get(key, value);
    return value;
  }

  void remove(const Key &key) { shardFor(key).remove(key); }

  // Clears each shard independently of concurrent operations on other shards.
  void purge() {
    for (auto &shard : shards_)
      shard->purge();
  }

private:
  Policy &shardFor(const Key &key) {
    return *shards_[internal::shardIndex(key, shards_.size())];
  }

  std::vector<std::unique_ptr<Policy>> shards_;
};

} // namespace cppcache::cache
