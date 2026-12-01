#pragma once

#include "cache/ICachePolicy.h"
#include "cache/internal/Sharding.h"

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <iterator>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace cppcache::cache {

// Least-frequently-used cache. Entries are grouped into per-frequency buckets
// in insertion order, so within one frequency the entry that reached it first
// is evicted first. get and put are O(1) on average, except for the call that
// triggers aging: once the average frequency exceeds `maxAverageNum`, every
// frequency is halved, which costs O(n log n) in the worst case. One mutex
// guards each instance.
template <typename Key, typename Value>
class LfuCache : public ICachePolicy<Key, Value> {
public:
  // Default average-frequency threshold that triggers aging.
  static constexpr int kDefaultMaxAverageNum = 1000000;

  explicit LfuCache(std::size_t capacity,
                    int maxAverageNum = kDefaultMaxAverageNum)
      : capacity_(capacity),
        maxAverageNum_(maxAverageNum > 0
                           ? static_cast<std::size_t>(maxAverageNum)
                           : std::size_t{1}) {}

  // Accepts any integer type without overload ambiguity; a negative capacity
  // stores nothing.
  template <std::integral Integer>
  explicit LfuCache(Integer capacity, int maxAverageNum = kDefaultMaxAverageNum)
      : LfuCache(capacity > 0 ? static_cast<std::size_t>(capacity)
                              : std::size_t{0},
                 maxAverageNum) {}

  ~LfuCache() override = default;

  void put(const Key &key, const Value &value) override {
    if (capacity_ == 0)
      return;

    std::lock_guard<std::mutex> lock(mutex_);
    if (updateIfPresentLocked(key, value))
      return;

    FrequencyList pending;
    pending.push_back(key);
    if (nodes_.size() >= capacity_)
      evictLeastFrequent();

    try {
      auto &bucket = frequencyBuckets_[1];
      nodes_.emplace(key, Entry{value, 1, pending.begin()});
      bucket.splice(bucket.end(), pending);
    } catch (...) {
      auto bucket = frequencyBuckets_.find(1);
      if (bucket != frequencyBuckets_.end() && bucket->second.empty())
        frequencyBuckets_.erase(bucket);

      // Eviction may have emptied the old minimum-frequency bucket.
      updateMinFrequency();
      throw;
    }
    minFrequency_ = 1;
    ++totalFrequency_;
    ageIfNeeded();
  }

  bool get(const Key &key, Value &value) override {
    std::lock_guard<std::mutex> lock(mutex_);
    auto nodeIt = nodes_.find(key);
    if (nodeIt == nodes_.end())
      return false;

    value = nodeIt->second.value;
    promote(nodeIt);
    return true;
  }

  Value get(const Key &key) override {
    Value value{};
    (void)get(key, value);
    return value;
  }

  // Removes the key if present. If the lowest bucket becomes empty, find the
  // next non-empty bucket so later evictions still target the minimum.
  virtual void remove(const Key &key) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto nodeIt = nodes_.find(key);
    if (nodeIt == nodes_.end())
      return;

    eraseEntry(nodeIt);
    if (!frequencyBuckets_.contains(minFrequency_))
      updateMinFrequency();
  }

  // Removes every entry and resets the frequency bookkeeping.
  virtual void purge() {
    std::lock_guard<std::mutex> lock(mutex_);
    nodes_.clear();
    frequencyBuckets_.clear();
    minFrequency_ = 0;
    totalFrequency_ = 0;
  }

protected:
  bool hasCapacity() const noexcept { return capacity_ != 0; }

  bool updateIfPresent(const Key &key, const Value &value) {
    std::lock_guard<std::mutex> lock(mutex_);
    return updateIfPresentLocked(key, value);
  }

private:
  bool updateIfPresentLocked(const Key &key, const Value &value) {
    auto nodeIt = nodes_.find(key);
    if (nodeIt == nodes_.end())
      return false;

    nodeIt->second.value = value;
    promote(nodeIt);
    return true;
  }

  using FrequencyList = std::list<Key>;

  struct Entry {
    Value value;
    std::size_t frequency;
    typename FrequencyList::iterator position;
  };

  using NodeMap = std::unordered_map<Key, Entry>;
  using NodeIterator = typename NodeMap::iterator;

  // Moves the entry to the bucket of the next higher frequency.
  void promote(NodeIterator nodeIt) {
    const std::size_t oldFrequency = nodeIt->second.frequency;
    const std::size_t newFrequency = oldFrequency + 1;
    auto &oldBucket = frequencyBuckets_.find(oldFrequency)->second;
    const bool emptiesOldBucket = oldBucket.size() == 1;
    if (emptiesOldBucket && !frequencyBuckets_.contains(newFrequency)) {
      auto bucket = frequencyBuckets_.extract(oldFrequency);
      bucket.key() = newFrequency;
      frequencyBuckets_.insert(std::move(bucket));
    } else {
      auto &newBucket = frequencyBuckets_[newFrequency];
      newBucket.splice(newBucket.end(), oldBucket, nodeIt->second.position);
      if (emptiesOldBucket)
        frequencyBuckets_.erase(oldFrequency);
    }
    if (emptiesOldBucket && minFrequency_ == oldFrequency)
      minFrequency_ = newFrequency;

    nodeIt->second.frequency = newFrequency;
    ++totalFrequency_;
    ageIfNeeded();
  }

  // Evicts the oldest entry of the lowest-frequency bucket.
  void evictLeastFrequent() {
    auto bucketIt = frequencyBuckets_.find(minFrequency_);
    if (bucketIt == frequencyBuckets_.end() || bucketIt->second.empty())
      return;

    auto nodeIt = nodes_.find(bucketIt->second.front());
    if (nodeIt != nodes_.end())
      eraseEntry(nodeIt);
  }

  void eraseEntry(NodeIterator nodeIt) {
    const auto &entry = nodeIt->second;
    auto bucketIt = frequencyBuckets_.find(entry.frequency);
    bucketIt->second.erase(entry.position);
    totalFrequency_ -= entry.frequency;
    nodes_.erase(nodeIt);

    if (bucketIt->second.empty())
      frequencyBuckets_.erase(bucketIt);
  }

  void updateMinFrequency() {
    minFrequency_ = 0;
    for (const auto &[frequency, keys] : frequencyBuckets_) {
      if (minFrequency_ == 0 || frequency < minFrequency_)
        minFrequency_ = frequency;
    }
  }

  // Halves every frequency (minimum 1) when the average frequency exceeds
  // maxAverageNum_, so that stale hot entries can eventually be evicted.
  void ageIfNeeded() {
    if (nodes_.empty() || totalFrequency_ / nodes_.size() <= maxAverageNum_)
      return;

    std::vector<std::size_t> frequencies;
    frequencies.reserve(frequencyBuckets_.size());
    for (const auto &[frequency, keys] : frequencyBuckets_) {
      if (!keys.empty())
        frequencies.push_back(frequency);
    }
    std::sort(frequencies.begin(), frequencies.end());

    struct AgedEntry {
      Entry *entry;
      std::size_t frequency;
      typename FrequencyList::iterator position;
    };
    std::vector<AgedEntry> agedEntries;
    agedEntries.reserve(nodes_.size());
    std::unordered_map<std::size_t, FrequencyList> rebuiltBuckets;
    std::size_t rebuiltTotal = 0;
    std::size_t rebuiltMinimum = 0;

    for (const std::size_t frequency : frequencies) {
      auto bucketIt = frequencyBuckets_.find(frequency);
      for (const Key &key : bucketIt->second) {
        auto nodeIt = nodes_.find(key);
        if (nodeIt == nodes_.end())
          continue;

        const std::size_t agedFrequency =
            std::max<std::size_t>(1, frequency / 2);
        auto &rebuiltBucket = rebuiltBuckets[agedFrequency];
        rebuiltBucket.push_back(key);
        agedEntries.push_back({&nodeIt->second, agedFrequency,
                               std::prev(rebuiltBucket.end())});
        rebuiltTotal += agedFrequency;
        if (rebuiltMinimum == 0 || agedFrequency < rebuiltMinimum)
          rebuiltMinimum = agedFrequency;
      }
    }

    // Publish positions only after every allocation and key copy succeeds.
    for (const auto &aged : agedEntries) {
      aged.entry->frequency = aged.frequency;
      aged.entry->position = aged.position;
    }
    frequencyBuckets_.swap(rebuiltBuckets);
    totalFrequency_ = rebuiltTotal;
    minFrequency_ = rebuiltMinimum;
  }

  std::size_t capacity_;
  std::size_t maxAverageNum_;
  std::size_t minFrequency_{0};
  std::size_t totalFrequency_{0};
  std::mutex mutex_;
  NodeMap nodes_;
  std::unordered_map<std::size_t, FrequencyList> frequencyBuckets_;
};

// LFU cache split into independent shards to reduce lock contention. A key
// always maps to the same shard, and only that shard's mutex is taken. get and
// put have the same cost as LfuCache.
template <typename Key, typename Value>
class ShardedLfuCache : public ICachePolicy<Key, Value> {
public:
  // Capacity is divided as evenly as possible across the shards. A
  // non-positive `shardCount` selects the hardware concurrency.
  ShardedLfuCache(
      std::size_t capacity, int shardCount,
      int maxAverageNum = LfuCache<Key, Value>::kDefaultMaxAverageNum) {
    const auto count = internal::resolveShardCount(capacity, shardCount);
    const std::size_t baseSize = capacity / count;
    const std::size_t remainder = capacity % count;

    for (std::size_t i = 0; i < count; ++i) {
      const std::size_t shardSize = baseSize + (i < remainder ? 1 : 0);
      shards_.emplace_back(
          std::make_unique<LfuCache<Key, Value>>(shardSize, maxAverageNum));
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

  // Removes every entry from every shard.
  void purge() {
    for (auto &shard : shards_)
      shard->purge();
  }

private:
  LfuCache<Key, Value> &shardFor(const Key &key) {
    return *shards_[internal::shardIndex(key, shards_.size())];
  }

  std::vector<std::unique_ptr<LfuCache<Key, Value>>> shards_;
};

} // namespace cppcache::cache
