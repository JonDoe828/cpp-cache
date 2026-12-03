#pragma once

#include "cache/ICachePolicy.h"
#include "cache/ShardedCache.h"
#include "cache/internal/KAdmissionCache.h"

#include <concepts>
#include <cstddef>
#include <list>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace cppcache::cache {

// Least-recently-used cache. get and put are O(1). All operations are guarded
// by a single mutex.
template <typename Key, typename Value>
class LruCache : public ICachePolicy<Key, Value> {
public:
  explicit LruCache(std::size_t capacity) : capacity_(capacity) {}

  // Accepts any integer type without overload ambiguity; a negative capacity
  // stores nothing.
  template <std::integral Integer>
  explicit LruCache(Integer capacity)
      : LruCache(capacity > 0 ? static_cast<std::size_t>(capacity)
                              : std::size_t{0}) {}

  ~LruCache() override = default;

  void put(const Key &key, const Value &value) override {
    if (!hasCapacity())
      return;

    std::lock_guard<std::mutex> lock(mutex_);
    if (updateIfPresentLocked(key, value))
      return;

    if (positions_.size() >= capacity_)
      evictLeastRecent();

    entries_.emplace_front(key, value);
    try {
      positions_.emplace(key, entries_.begin());
    } catch (...) {
      // Drop the node the index never learned about, then rethrow.
      entries_.pop_front();
      throw;
    }
  }

  bool get(const Key &key, Value &value) override {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = positions_.find(key);
    if (it == positions_.end())
      return false;

    moveToMostRecent(it->second);
    value = it->second->second;
    return true;
  }

  Value get(const Key &key) override {
    Value value{};
    (void)get(key, value);
    return value;
  }

  // Removes `key` if present.
  virtual void remove(const Key &key) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = positions_.find(key);
    if (it == positions_.end())
      return;

    entries_.erase(it->second);
    positions_.erase(it);
  }

  // Removes every entry.
  virtual void purge() {
    std::lock_guard<std::mutex> lock(mutex_);
    positions_.clear();
    entries_.clear();
  }

protected:
  bool hasCapacity() const noexcept { return capacity_ != 0; }

  // Updates the value and refreshes recency only if the key is already cached.
  // Lets subclasses probe and update with one lookup and no value copy.
  bool updateIfPresent(const Key &key, const Value &value) {
    std::lock_guard<std::mutex> lock(mutex_);
    return updateIfPresentLocked(key, value);
  }

private:
  // std::list nodes are released iteratively, unlike a shared_ptr chain whose
  // destructor recurses once per node. Front is the most recently used entry.
  using EntryList = std::list<std::pair<Key, Value>>;
  using PositionMap = std::unordered_map<Key, typename EntryList::iterator>;

  bool updateIfPresentLocked(const Key &key, const Value &value) {
    auto it = positions_.find(key);
    if (it == positions_.end())
      return false;

    it->second->second = value;
    moveToMostRecent(it->second);
    return true;
  }

  void moveToMostRecent(typename EntryList::iterator position) {
    entries_.splice(entries_.begin(), entries_, position);
  }

  void evictLeastRecent() {
    if (entries_.empty())
      return;
    positions_.erase(entries_.back().first);
    entries_.pop_back();
  }

  std::size_t capacity_;
  std::mutex mutex_;
  EntryList entries_;
  PositionMap positions_;
};

template <typename Key, typename Value>
class LruKCache : public internal::KAdmissionCache<Key, Value,
                                                  LruCache<Key, Value>,
                                                  LruCache> {
public:
  using internal::KAdmissionCache<Key, Value, LruCache<Key, Value>,
                                  LruCache>::KAdmissionCache;
};

// LRU cache split into independent shards to reduce lock contention.
template <typename Key, typename Value>
class ShardedLruCache : public ShardedCache<Key, Value, LruCache<Key, Value>> {
public:
  ShardedLruCache(std::size_t capacity, int shardCount)
      : ShardedCache<Key, Value, LruCache<Key, Value>>(capacity, shardCount) {}
};

} // namespace cppcache::cache
