#pragma once

#include "cache/ICachePolicy.h"
#include <algorithm>
#include <concepts>
#include <cstddef>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <vector>

namespace cppcache::cache {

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

  // 添加缓存
  void put(const Key &key, const Value &value) override {
    if (capacity_ == 0)
      return;

    std::lock_guard<std::mutex> lock(mutex_);
    if (updateIfPresentLocked(key, value))
      return;

    if (positions_.size() >= capacity_)
      evictLeastRecent();

    entries_.emplace_front(key, value);
    positions_.emplace(key, entries_.begin());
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
    // memset(&value, 0, sizeof(value));   // memset
    // 是按字节设置内存的，对于复杂类型（如 string）使用 memset
    // 可能会破坏对象的内部结构
    get(key, value);
    return value;
  }

  // 删除指定元素
  virtual void remove(const Key &key) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = positions_.find(key);
    if (it == positions_.end())
      return;

    entries_.erase(it->second);
    positions_.erase(it);
  }

  virtual void purge() {
    std::lock_guard<std::mutex> lock(mutex_);
    positions_.clear();
    entries_.clear();
  }

protected:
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

// LRU优化：Lru-k版本。 通过继承的方式进行再优化
template <typename Key, typename Value>
class LruKCache : public LruCache<Key, Value> {
public:
  // Without history capacity, access counts cannot accumulate and no key could
  // ever reach k, so a non-positive historyCapacity falls back to k = 1 (plain
  // LRU admission).
  LruKCache(int capacity, int historyCapacity, int k)
      : LruCache<Key, Value>(capacity),
        k_(k > 0 && historyCapacity > 0 ? static_cast<std::size_t>(k)
                                        : std::size_t{1}),
        historyList_(
            std::make_unique<LruCache<Key, HistoryEntry>>(historyCapacity)) {}

  bool get(const Key &key, Value &value) override {
    std::lock_guard<std::mutex> lock(k_mutex_);
    if (LruCache<Key, Value>::get(key, value))
      return true;

    HistoryEntry history;
    (void)historyList_->get(key, history);
    ++history.accessCount;

    if (history.accessCount >= k_ && history.value) {
      value = *history.value;
      historyList_->remove(key);
      LruCache<Key, Value>::put(key, value);
      return true;
    }

    historyList_->put(key, history);
    return false;
  }

  Value get(const Key &key) override {
    Value value{};
    (void)get(key, value);
    return value;
  }

  void put(const Key &key, const Value &value) override {
    std::lock_guard<std::mutex> lock(k_mutex_);
    if (this->updateIfPresent(key, value))
      return;

    HistoryEntry history;
    (void)historyList_->get(key, history);
    ++history.accessCount;
    history.value = value;

    if (history.accessCount >= k_) {
      historyList_->remove(key);
      LruCache<Key, Value>::put(key, value);
      return;
    }

    historyList_->put(key, history);
  }

  void remove(const Key &key) override {
    std::lock_guard<std::mutex> lock(k_mutex_);
    LruCache<Key, Value>::remove(key);
    historyList_->remove(key);
  }

  void purge() override {
    std::lock_guard<std::mutex> lock(k_mutex_);
    LruCache<Key, Value>::purge();
    historyList_->purge();
  }

private:
  struct HistoryEntry {
    std::size_t accessCount{0};
    std::optional<Value> value;
  };

  std::size_t k_;
  std::mutex k_mutex_;
  std::unique_ptr<LruCache<Key, HistoryEntry>> historyList_;
};

// lru优化：对lru进行分片，提高高并发使用的性能
template <typename Key, typename Value>
class ShardedLruCache : public ICachePolicy<Key, Value> {
public:
  ShardedLruCache(std::size_t capacity, int sliceNum)
      : capacity_(capacity), sliceNum_(resolveSliceCount(capacity, sliceNum)) {
    const std::size_t baseSize = capacity_ / sliceNum_;
    const std::size_t remainder = capacity_ % sliceNum_;
    for (std::size_t i = 0; i < sliceNum_; ++i) {
      const std::size_t sliceSize = baseSize + (i < remainder ? 1 : 0);
      slices_.emplace_back(std::make_unique<LruCache<Key, Value>>(sliceSize));
    }
  }

  void put(const Key &key, const Value &value) override {
    // 获取key的hash值，并计算出对应的分片索引
    slices_[sliceIndex(key)]->put(key, value);
  }

  bool get(const Key &key, Value &value) override {
    // 获取key的hash值，并计算出对应的分片索引
    return slices_[sliceIndex(key)]->get(key, value);
  }

  Value get(const Key &key) override {
    Value value{};
    get(key, value);
    return value;
  }

private:
  // 将key转换为对应hash值
  static std::size_t resolveSliceCount(std::size_t capacity, int requested) {
    std::size_t count = requested > 0
                            ? static_cast<std::size_t>(requested)
                            : std::max(1u, std::thread::hardware_concurrency());
    if (capacity > 0)
      count = std::min(count, capacity);
    return std::max<std::size_t>(1, count);
  }

  std::size_t sliceIndex(const Key &key) const {
    return std::hash<Key>{}(key) % sliceNum_;
  }

private:
  std::size_t capacity_;                                      // 总容量
  std::size_t sliceNum_;                                      // 切片数量
  std::vector<std::unique_ptr<LruCache<Key, Value>>> slices_; // 切片LRU缓存
};

} // namespace cppcache::cache
